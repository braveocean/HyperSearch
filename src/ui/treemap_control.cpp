#include "ui/treemap_control.h"
#include "core/utf8.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace hs {

namespace {

constexpr wchar_t kTreemapClass[] = L"HyperSearchTreemapControl";

[[nodiscard]] constexpr u32 colorref_to_dib_rgb(COLORREF c) noexcept {
    return (static_cast<u32>(GetRValue(c)) << 16) |
           (static_cast<u32>(GetGValue(c)) << 8) |
            static_cast<u32>(GetBValue(c));
}

[[nodiscard]] int compute_quadrant(int x, int y, int w, int h) noexcept {
    if (w <= 0 || h <= 0) return 0;
    const int qx = (x >= w / 2) ? 1 : 0;
    const int qy = (y >= h / 2) ? 2 : 0;
    return qx | qy;
}

} // namespace

TreemapControl::~TreemapControl() {
    destroy();
    free_dib();
}

bool TreemapControl::create(HWND parent, HINSTANCE hinst, const ThemePalette* theme, int ctrl_id) {
    if (hwnd_) return true;
    theme_ = theme;

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    if (!GetClassInfoExW(hinst, kTreemapClass, &wc)) {
        wc.style = CS_DBLCLKS | CS_HREDRAW | CS_VREDRAW;
        wc.lpfnWndProc = wnd_proc;
        wc.hInstance = hinst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = nullptr;
        wc.lpszClassName = kTreemapClass;
        RegisterClassExW(&wc);
    }

    hwnd_ = CreateWindowExW(
        0,
        kTreemapClass,
        L"",
        WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS,
        0, 0, 0, 0,
        parent,
        reinterpret_cast<HMENU>(static_cast<INT_PTR>(ctrl_id)),
        hinst,
        this);
    return hwnd_ != nullptr;
}

void TreemapControl::destroy() {
    if (hwnd_) {
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
}

void TreemapControl::set_theme(const ThemePalette* theme) {
    theme_ = theme;
    rebuild_bitmap();
}

void TreemapControl::set_data(const DiskTree* tree, u32 drill_root_id) {
    if (tree != tree_) {
        selected_node_ = kInvalidId;
    }
    tree_ = tree;
    drill_root_ = drill_root_id;
    hovered_rect_idx_ = -1;
    hover_quad_ = -1;
    if (!tree_ || selected_node_ >= tree_->node_count() || !tree_->is_alive(selected_node_)) {
        selected_node_ = kInvalidId;
    }
    rebuild_bitmap();
}

void TreemapControl::set_selected_node(u32 node_id) {
    if (selected_node_ == node_id) return;
    selected_node_ = node_id;
    if (hwnd_) {
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void TreemapControl::set_highlight_ext(u16 ext_id) {
    if (highlight_ext_ == ext_id) return;
    highlight_ext_ = ext_id;
    rebuild_bitmap();
}

void TreemapControl::free_dib() noexcept {
    if (dib_) {
        DeleteObject(dib_);
        dib_ = nullptr;
    }
    dib_bits_ = nullptr;
    dib_w_ = 0;
    dib_h_ = 0;
}

void TreemapControl::ensure_dib(int w, int h) {
    if (dib_ && dib_w_ == w && dib_h_ == h && dib_bits_) {
        return;
    }
    free_dib();
    if (w <= 0 || h <= 0) return;

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = w;
    bmi.bmiHeader.biHeight = -h; // Top-down 32-bit BI_RGB
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HDC screen_dc = GetDC(nullptr);
    HBITMAP bmp = CreateDIBSection(screen_dc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, screen_dc);

    if (bmp && bits) {
        dib_ = bmp;
        dib_bits_ = static_cast<u32*>(bits);
        dib_w_ = w;
        dib_h_ = h;
    } else if (bmp) {
        DeleteObject(bmp);
    }
}

void TreemapControl::render_cushion_rect(const TreemapRect& r, u32 base_rgb, bool dimmed, int w, int h) noexcept {
    if (!dib_bits_ || w <= 0 || h <= 0) return;

    int px0 = static_cast<int>(std::lround(r.x0));
    int py0 = static_cast<int>(std::lround(r.y0));
    int px1 = static_cast<int>(std::lround(r.x1));
    int py1 = static_cast<int>(std::lround(r.y1));

    px0 = std::clamp(px0, 0, w);
    px1 = std::clamp(px1, 0, w);
    py0 = std::clamp(py0, 0, h);
    py1 = std::clamp(py1, 0, h);

    const int rw = px1 - px0;
    const int rh = py1 - py0;
    if (rw <= 0 || rh <= 0) return;

    float br = static_cast<float>((base_rgb >> 16) & 0xFFu);
    float bg = static_cast<float>((base_rgb >> 8) & 0xFFu);
    float bb = static_cast<float>(base_rgb & 0xFFu);

    if (dimmed) {
        const float luma = 0.299f * br + 0.587f * bg + 0.114f * bb;
        br = br * 0.25f + luma * 0.75f;
        bg = bg * 0.25f + luma * 0.75f;
        bb = bb * 0.25f + luma * 0.75f;

        const bool dark = theme_ ? theme_->dark : true;
        const COLORREF bg_ref = theme_ ? theme_->bg : (dark ? RGB(28, 28, 28) : RGB(255, 255, 255));
        const float tr = static_cast<float>(GetRValue(bg_ref));
        const float tg = static_cast<float>(GetGValue(bg_ref));
        const float tb = static_cast<float>(GetBValue(bg_ref));

        // Dim & desaturate non-matching tiles by ~68%
        constexpr float kKeep = 0.32f;
        constexpr float kBlend = 0.68f;
        br = br * kKeep + tr * kBlend;
        bg = bg * kKeep + tg * kBlend;
        bb = bb * kKeep + tb * kBlend;
    }

    // Unit light vector normalized from (-0.4, -0.5, 0.76)
    constexpr float kLx = -0.402503f;
    constexpr float kLy = -0.503129f;
    constexpr float kLz =  0.764756f;
    constexpr float kCurve = 0.88f;

    const float inv_rw = 2.0f / static_cast<float>(rw);
    const float inv_rh = 2.0f / static_cast<float>(rh);
    const bool draw_edge = (rw >= 3 && rh >= 3);

    for (int y = py0; y < py1; ++y) {
        const float v = (static_cast<float>(y - py0) + 0.5f) * inv_rh - 1.0f;
        const float ny = kCurve * v;
        const float ny2_plus_1 = ny * ny + 1.0f;
        const float ny_ly_lz = ny * kLy + kLz;
        const bool bottom_edge = draw_edge && (y == py1 - 1);

        u32* row = dib_bits_ + static_cast<size_t>(y) * static_cast<size_t>(w);
        for (int x = px0; x < px1; ++x) {
            const float u = (static_cast<float>(x - px0) + 0.5f) * inv_rw - 1.0f;
            const float nx = kCurve * u;
            const float inv_norm = 1.0f / std::sqrt(nx * nx + ny2_plus_1);
            const float dot = std::max(0.0f, (nx * kLx + ny_ly_lz) * inv_norm);
            float shade = 0.28f + 0.90f * dot;
            if (bottom_edge || (draw_edge && x == px1 - 1)) {
                shade *= 0.72f;
            }
            const u32 r_ch = static_cast<u32>(std::clamp(static_cast<int>(br * shade + 0.5f), 0, 255));
            const u32 g_ch = static_cast<u32>(std::clamp(static_cast<int>(bg * shade + 0.5f), 0, 255));
            const u32 b_ch = static_cast<u32>(std::clamp(static_cast<int>(bb * shade + 0.5f), 0, 255));
            row[x] = (r_ch << 16) | (g_ch << 8) | b_ch;
        }
    }
}

void TreemapControl::rebuild_bitmap() {
    if (!hwnd_) return;

    RECT rc{};
    GetClientRect(hwnd_, &rc);
    const int w = rc.right - rc.left;
    const int h = rc.bottom - rc.top;

    if (w <= 0 || h <= 0) {
        free_dib();
        rects_.clear();
        leaf_indices_.clear();
        hovered_rect_idx_ = -1;
        hover_quad_ = -1;
        return;
    }

    ensure_dib(w, h);
    if (!dib_bits_) return;

    const bool dark = theme_ ? theme_->dark : true;
    const u32 bg_dib = theme_ ? colorref_to_dib_rgb(theme_->bg) : (dark ? 0x001C1C1Cu : 0x00FFFFFFu);
    std::fill_n(dib_bits_, static_cast<size_t>(w) * static_cast<size_t>(h), bg_dib);

    rects_.clear();
    leaf_indices_.clear();
    hovered_rect_idx_ = -1;
    hover_quad_ = -1;

    if (!tree_ || drill_root_ == kInvalidId || drill_root_ >= tree_->node_count() || !tree_->is_alive(drill_root_)) {
        InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }

    compute_squarified_treemap(*tree_, drill_root_, static_cast<float>(w), static_cast<float>(h), rects_);

    leaf_indices_.reserve(rects_.size());
    for (size_t i = 0; i < rects_.size(); ++i) {
        const TreemapRect& r = rects_[i];
        const bool is_leaf = !r.is_dir || r.is_grouped ||
                             (i + 1 >= rects_.size()) ||
                             (rects_[i + 1].depth <= r.depth);
        if (is_leaf) {
            leaf_indices_.push_back(static_cast<int>(i));
        }
    }

    const bool has_filter = (highlight_ext_ != kNoExtHighlight);
    for (int idx : leaf_indices_) {
        const TreemapRect& r = rects_[static_cast<size_t>(idx)];
        const u32 base_rgb = DiskTree::palette_rgb(r.color_idx, dark);
        bool dimmed = false;
        if (has_filter) {
            if (r.is_grouped || r.is_dir || r.node_id >= tree_->node_count()) {
                dimmed = true;
            } else {
                dimmed = (tree_->node(r.node_id).ext_id != highlight_ext_);
            }
        }
        render_cushion_rect(r, base_rgb, dimmed, w, h);
    }

    if (tracking_mouse_) {
        POINT pt{};
        if (GetCursorPos(&pt) && ScreenToClient(hwnd_, &pt) &&
            pt.x >= 0 && pt.x < w && pt.y >= 0 && pt.y < h) {
            hovered_rect_idx_ = hit_test(pt.x, pt.y);
            hover_quad_ = compute_quadrant(pt.x, pt.y, w, h);
        }
    }

    InvalidateRect(hwnd_, nullptr, FALSE);
}

int TreemapControl::hit_test(int x, int y) const noexcept {
    if (rects_.empty()) return -1;
    const float fx = static_cast<float>(x) + 0.5f;
    const float fy = static_cast<float>(y) + 0.5f;

    for (int idx : leaf_indices_) {
        const TreemapRect& r = rects_[static_cast<size_t>(idx)];
        if (fx >= r.x0 && fx < r.x1 && fy >= r.y0 && fy < r.y1) {
            return idx;
        }
    }

    int best_idx = -1;
    int best_depth = -1;
    for (size_t i = 0; i < rects_.size(); ++i) {
        const TreemapRect& r = rects_[i];
        if (fx >= r.x0 && fx < r.x1 && fy >= r.y0 && fy < r.y1) {
            if (static_cast<int>(r.depth) >= best_depth) {
                best_depth = static_cast<int>(r.depth);
                best_idx = static_cast<int>(i);
            }
        }
    }
    return best_idx;
}

bool TreemapControl::find_node_bounds(u32 target_node_id, RECT& out_rc) const noexcept {
    if (target_node_id == kInvalidId || rects_.empty()) return false;

    bool found = false;
    float min_x = 0.0f;
    float min_y = 0.0f;
    float max_x = 0.0f;
    float max_y = 0.0f;

    auto expand = [&](const TreemapRect& r) noexcept {
        if (!found) {
            min_x = r.x0;
            min_y = r.y0;
            max_x = r.x1;
            max_y = r.y1;
            found = true;
        } else {
            min_x = std::min(min_x, r.x0);
            min_y = std::min(min_y, r.y0);
            max_x = std::max(max_x, r.x1);
            max_y = std::max(max_y, r.y1);
        }
    };

    for (const TreemapRect& r : rects_) {
        if (!r.is_grouped && r.node_id == target_node_id) {
            expand(r);
        }
    }

    if (!found && tree_ && target_node_id < tree_->node_count()) {
        if (target_node_id == drill_root_) {
            for (const TreemapRect& r : rects_) {
                expand(r);
            }
        } else {
            const u32 ncount = tree_->node_count();
            for (const TreemapRect& r : rects_) {
                u32 cur = r.node_id;
                u32 steps = 0;
                while (cur != kInvalidId && cur < ncount && steps < 64u) {
                    if (cur == target_node_id) {
                        expand(r);
                        break;
                    }
                    if (cur == drill_root_) break;
                    cur = tree_->node(cur).parent;
                    ++steps;
                }
            }
            if (!found) {
                // Pass 3: target_node_id was too small/deep to get its own rect (coalesced into an
                // ancestor's grouped tail or un-subdivided directory). Walk up ancestors to highlight
                // its exact enclosing tile so every tree selection produces a visible border!
                u32 anc = tree_->node(target_node_id).parent;
                u32 steps = 0;
                while (anc != kInvalidId && anc < ncount && steps < 64u) {
                    // Prefer the ancestor's grouped tiny-tail tile if present
                    for (const TreemapRect& r : rects_) {
                        if (r.is_grouped && r.node_id == anc) {
                            expand(r);
                        }
                    }
                    if (found) break;
                    // Otherwise highlight the ancestor's own container/leaf tile
                    for (const TreemapRect& r : rects_) {
                        if (!r.is_grouped && r.node_id == anc) {
                            expand(r);
                        }
                    }
                    if (found || anc == drill_root_) break;
                    anc = tree_->node(anc).parent;
                    ++steps;
                }
            }
        }
    }

    if (!found) return false;
    out_rc.left = static_cast<LONG>(std::lround(min_x));
    out_rc.top = static_cast<LONG>(std::lround(min_y));
    out_rc.right = static_cast<LONG>(std::lround(max_x));
    out_rc.bottom = static_cast<LONG>(std::lround(max_y));
    return out_rc.right > out_rc.left && out_rc.bottom > out_rc.top;
}

void TreemapControl::paint(HDC hdc) {
    RECT client{};
    GetClientRect(hwnd_, &client);
    const int cw = client.right - client.left;
    const int ch = client.bottom - client.top;
    if (cw <= 0 || ch <= 0) return;

    const int dpi = theme_ ? theme_->dpi : 96;
    const bool dark = theme_ ? theme_->dark : true;

    HDC out_dc = CreateCompatibleDC(hdc);
    HBITMAP out_bmp = out_dc ? CreateCompatibleBitmap(hdc, cw, ch) : nullptr;
    if (!out_dc || !out_bmp) {
        if (out_bmp) DeleteObject(out_bmp);
        if (out_dc) DeleteDC(out_dc);
        HBRUSH br_fill = (theme_ && theme_->br_bg) ? theme_->br_bg
                       : CreateSolidBrush(dark ? RGB(28, 28, 28) : RGB(255, 255, 255));
        FillRect(hdc, &client, br_fill);
        if (!theme_ || !theme_->br_bg) {
            DeleteObject(br_fill);
        }
        return;
    }
    HGDIOBJ old_out = SelectObject(out_dc, out_bmp);

    if (dib_ && dib_w_ == cw && dib_h_ == ch) {
        HDC dib_dc = CreateCompatibleDC(hdc);
        HGDIOBJ old_dib = SelectObject(dib_dc, dib_);
        BitBlt(out_dc, 0, 0, cw, ch, dib_dc, 0, 0, SRCCOPY);
        SelectObject(dib_dc, old_dib);
        DeleteDC(dib_dc);
    } else {
        HBRUSH br_fill = theme_ && theme_->br_bg ? theme_->br_bg : CreateSolidBrush(dark ? RGB(28, 28, 28) : RGB(255, 255, 255));
        FillRect(out_dc, &client, br_fill);
        if (!theme_ || !theme_->br_bg) {
            DeleteObject(br_fill);
        }
    }

    HFONT font_ui = (theme_ && theme_->font_ui) ? theme_->font_ui : static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));
    HFONT font_bold = (theme_ && theme_->font_ui_bold) ? theme_->font_ui_bold : font_ui;

    if (!tree_ || rects_.empty()) {
        SetBkMode(out_dc, TRANSPARENT);
        SetTextColor(out_dc, theme_ ? theme_->muted : RGB(150, 150, 150));
        HGDIOBJ old_font = SelectObject(out_dc, font_ui);
        const int pad = scale_dpi(16, dpi);
        const wchar_t* hint = L"请选择上方盘符或文件夹并点击\u201c扫描\u201d查看磁盘空间树图";
        const int avail_w = std::max(1, cw - pad * 2);
        RECT calc_rc{ 0, 0, avail_w, 0 };
        const int th = DrawTextW(out_dc, hint, -1, &calc_rc,
                                 DT_CALCRECT | DT_CENTER | DT_WORDBREAK | DT_NOPREFIX);
        RECT hint_rc{ pad, std::max(0, (ch - th) / 2), pad + avail_w, ch };
        DrawTextW(out_dc, hint, -1, &hint_rc, DT_CENTER | DT_WORDBREAK | DT_NOPREFIX);
        SelectObject(out_dc, old_font);
    } else {
        // 1. Selected node overlay (high-contrast WizTree-style neon yellow + dark double-halo frame)
        RECT sel_rc{};
        if (selected_node_ != kInvalidId && find_node_bounds(selected_node_, sel_rc)) {
            // Clamp to viewport and guarantee at least a 6x6 visible highlight box for tiny tiles
            sel_rc.left   = std::clamp(sel_rc.left,   0L, static_cast<LONG>(cw));
            sel_rc.top    = std::clamp(sel_rc.top,    0L, static_cast<LONG>(ch));
            sel_rc.right  = std::clamp(sel_rc.right,  0L, static_cast<LONG>(cw));
            sel_rc.bottom = std::clamp(sel_rc.bottom, 0L, static_cast<LONG>(ch));
            constexpr LONG kMinHighlight = 6;
            if (sel_rc.right - sel_rc.left < kMinHighlight && cw >= kMinHighlight) {
                const LONG cx = (sel_rc.left + sel_rc.right) / 2;
                sel_rc.left  = std::clamp(cx - kMinHighlight / 2, 0L, static_cast<LONG>(cw) - kMinHighlight);
                sel_rc.right = sel_rc.left + kMinHighlight;
            }
            if (sel_rc.bottom - sel_rc.top < kMinHighlight && ch >= kMinHighlight) {
                const LONG cy = (sel_rc.top + sel_rc.bottom) / 2;
                sel_rc.top    = std::clamp(cy - kMinHighlight / 2, 0L, static_cast<LONG>(ch) - kMinHighlight);
                sel_rc.bottom = sel_rc.top + kMinHighlight;
            }

            if (sel_rc.right > sel_rc.left && sel_rc.bottom > sel_rc.top) {
                HBRUSH br_halo = CreateSolidBrush(RGB(16, 16, 16));
                HBRUSH br_sel  = CreateSolidBrush(RGB(255, 238, 0));

                // Outer 1px dark contrast halo
                FrameRect(out_dc, &sel_rc, br_halo);

                // Inner 2px blazing yellow frame
                RECT r1 = sel_rc;
                InflateRect(&r1, -1, -1);
                if (r1.right > r1.left && r1.bottom > r1.top) {
                    FrameRect(out_dc, &r1, br_sel);
                }
                RECT r2 = r1;
                InflateRect(&r2, -1, -1);
                if (r2.right > r2.left && r2.bottom > r2.top) {
                    FrameRect(out_dc, &r2, br_sel);
                }
                // Inner 1px dark contrast hairline when tile has room
                RECT r3 = r2;
                InflateRect(&r3, -1, -1);
                if (r3.right - r3.left >= 4 && r3.bottom - r3.top >= 4) {
                    FrameRect(out_dc, &r3, br_halo);
                }

                DeleteObject(br_sel);
                DeleteObject(br_halo);
            }
        }

        // 2. Hovered tile overlay + opposite-corner tooltip banner
        if (hovered_rect_idx_ >= 0 && static_cast<size_t>(hovered_rect_idx_) < rects_.size()) {
            const TreemapRect& hr = rects_[static_cast<size_t>(hovered_rect_idx_)];
            RECT hrc{
                std::clamp(static_cast<LONG>(std::lround(hr.x0)), 0L, static_cast<LONG>(cw)),
                std::clamp(static_cast<LONG>(std::lround(hr.y0)), 0L, static_cast<LONG>(ch)),
                std::clamp(static_cast<LONG>(std::lround(hr.x1)), 0L, static_cast<LONG>(cw)),
                std::clamp(static_cast<LONG>(std::lround(hr.y1)), 0L, static_cast<LONG>(ch))
            };
            if (hrc.right > hrc.left && hrc.bottom > hrc.top) {
                HBRUSH br_hover = CreateSolidBrush(dark ? RGB(255, 255, 255) : RGB(24, 24, 24));
                FrameRect(out_dc, &hrc, br_hover);
                DeleteObject(br_hover);
            }

            if (hr.node_id < tree_->node_count() && drill_root_ < tree_->node_count()) {
                std::string path_utf8;
                tree_->get_full_path(hr.node_id, path_utf8);
                std::wstring line1 = utf8_to_utf16(path_utf8);
                if (hr.is_grouped) {
                    line1.append(L"  (小文件汇总)");
                }

                const DiskNode& root_n = tree_->node(drill_root_);
                const bool use_logical = (root_n.allocated_size == 0 && root_n.logical_size > 0);
                const u64 root_bytes = use_logical ? root_n.logical_size : root_n.allocated_size;

                u64 item_bytes = 0;
                double pct = 0.0;
                if (hr.is_grouped) {
                    const double total_area = static_cast<double>(cw) * static_cast<double>(ch);
                    const double rect_area = static_cast<double>(hr.x1 - hr.x0) * static_cast<double>(hr.y1 - hr.y0);
                    const double frac = (total_area > 0.0) ? (rect_area / total_area) : 0.0;
                    pct = frac * 100.0;
                    item_bytes = static_cast<u64>(frac * static_cast<double>(root_bytes));
                } else {
                    const DiskNode& hn = tree_->node(hr.node_id);
                    item_bytes = use_logical ? hn.logical_size : hn.allocated_size;
                    pct = (root_bytes > 0)
                        ? (static_cast<double>(item_bytes) * 100.0 / static_cast<double>(root_bytes))
                        : 0.0;
                }

                const std::string sz_utf8 = format_size_bytes(item_bytes);
                char meta_buf[96];
                std::snprintf(meta_buf, sizeof(meta_buf), "%s%s  (%.2f%%)",
                              hr.is_grouped ? "~" : "", sz_utf8.c_str(), pct);
                const std::wstring line2 = utf8_to_utf16(meta_buf);

                const int margin = scale_dpi(10, dpi);
                const int pad_x = scale_dpi(10, dpi);
                const int pad_y = scale_dpi(7, dpi);
                const int line_gap = scale_dpi(3, dpi);
                const int max_tip_w = std::max(scale_dpi(140, dpi), cw - margin * 2);

                HGDIOBJ old_font = SelectObject(out_dc, font_bold);
                RECT rc1{ 0, 0, max_tip_w - pad_x * 2, 0 };
                DrawTextW(out_dc, line1.c_str(), -1, &rc1, DT_CALCRECT | DT_SINGLELINE | DT_NOPREFIX);

                SelectObject(out_dc, font_ui);
                RECT rc2{ 0, 0, max_tip_w - pad_x * 2, 0 };
                DrawTextW(out_dc, line2.c_str(), -1, &rc2, DT_CALCRECT | DT_SINGLELINE | DT_NOPREFIX);

                const int content_w = std::min<int>(max_tip_w - pad_x * 2,
                                                    std::max<int>(rc1.right, rc2.right));
                const int tip_w = std::min<int>(max_tip_w, content_w + pad_x * 2);
                const int tip_h = (rc1.bottom - rc1.top) + line_gap + (rc2.bottom - rc2.top) + pad_y * 2;

                if (tip_w <= cw - 4 && tip_h <= ch - 4) {
                    POINT cur_pt{ 0, 0 };
                    if (GetCursorPos(&cur_pt)) {
                        ScreenToClient(hwnd_, &cur_pt);
                    }
                    const bool cursor_left = (cur_pt.x < cw / 2);
                    const bool cursor_top = (cur_pt.y < ch / 2);

                    const int tx = std::clamp(cursor_left ? (cw - margin - tip_w) : margin,
                                              2, std::max(2, cw - tip_w - 2));
                    const int ty = std::clamp(cursor_top ? (ch - margin - tip_h) : margin,
                                              2, std::max(2, ch - tip_h - 2));

                    HBRUSH tip_bg = CreateSolidBrush(RGB(22, 24, 28));
                    HPEN tip_border = CreatePen(PS_SOLID, 1, RGB(88, 94, 106));
                    HGDIOBJ old_br = SelectObject(out_dc, tip_bg);
                    HGDIOBJ old_pen = SelectObject(out_dc, tip_border);
                    const int rad = scale_dpi(8, dpi);
                    RoundRect(out_dc, tx, ty, tx + tip_w, ty + tip_h, rad, rad);
                    SelectObject(out_dc, old_pen);
                    SelectObject(out_dc, old_br);
                    DeleteObject(tip_border);
                    DeleteObject(tip_bg);

                    SetBkMode(out_dc, TRANSPARENT);
                    SelectObject(out_dc, font_bold);
                    SetTextColor(out_dc, RGB(245, 247, 250));
                    RECT draw_rc1{ tx + pad_x, ty + pad_y, tx + tip_w - pad_x, ty + pad_y + (rc1.bottom - rc1.top) };
                    DrawTextW(out_dc, line1.c_str(), -1, &draw_rc1,
                              DT_LEFT | DT_SINGLELINE | DT_PATH_ELLIPSIS | DT_NOPREFIX);

                    SelectObject(out_dc, font_ui);
                    SetTextColor(out_dc, RGB(125, 211, 252));
                    RECT draw_rc2{
                        tx + pad_x,
                        draw_rc1.bottom + line_gap,
                        tx + tip_w - pad_x,
                        ty + tip_h - pad_y
                    };
                    DrawTextW(out_dc, line2.c_str(), -1, &draw_rc2,
                              DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
                }

                SelectObject(out_dc, old_font);
            }
        }
    }

    BitBlt(hdc, 0, 0, cw, ch, out_dc, 0, 0, SRCCOPY);
    SelectObject(out_dc, old_out);
    DeleteObject(out_bmp);
    DeleteDC(out_dc);
}

LRESULT CALLBACK TreemapControl::wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    TreemapControl* self = reinterpret_cast<TreemapControl*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        self = static_cast<TreemapControl*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        if (self) {
            self->hwnd_ = hwnd;
        }
    }

    if (!self) {
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    switch (msg) {
    case WM_NCDESTROY:
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        self->hwnd_ = nullptr;
        self->tracking_mouse_ = false;
        self->hovered_rect_idx_ = -1;
        self->hover_quad_ = -1;
        return 0;

    case WM_ERASEBKGND:
        return 1;

    case WM_SIZE:
        self->rebuild_bitmap();
        return 0;

    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC hdc = BeginPaint(hwnd, &ps);
        self->paint(hdc);
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_MOUSEMOVE: {
        const int x = static_cast<int>(static_cast<short>(LOWORD(lp)));
        const int y = static_cast<int>(static_cast<short>(HIWORD(lp)));
        if (!self->tracking_mouse_) {
            TRACKMOUSEEVENT tme{};
            tme.cbSize = sizeof(tme);
            tme.dwFlags = TME_LEAVE;
            tme.hwndTrack = hwnd;
            self->tracking_mouse_ = (TrackMouseEvent(&tme) != FALSE);
        }

        const int hit = self->hit_test(x, y);
        RECT rc{};
        GetClientRect(hwnd, &rc);
        const int quad = compute_quadrant(x, y, rc.right - rc.left, rc.bottom - rc.top);
        if (hit != self->hovered_rect_idx_ || (hit >= 0 && quad != self->hover_quad_)) {
            self->hovered_rect_idx_ = hit;
            self->hover_quad_ = quad;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    }

    case WM_MOUSELEAVE:
        self->tracking_mouse_ = false;
        if (self->hovered_rect_idx_ != -1) {
            self->hovered_rect_idx_ = -1;
            self->hover_quad_ = -1;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;

    case WM_LBUTTONDOWN: {
        SetFocus(hwnd);
        const int x = static_cast<int>(static_cast<short>(LOWORD(lp)));
        const int y = static_cast<int>(static_cast<short>(HIWORD(lp)));
        const int hit = self->hit_test(x, y);
        if (hit >= 0 && static_cast<size_t>(hit) < self->rects_.size()) {
            const u32 nid = self->rects_[static_cast<size_t>(hit)].node_id;
            self->set_selected_node(nid);
            if (self->on_select) {
                self->on_select(nid);
            }
        }
        return 0;
    }

    case WM_LBUTTONDBLCLK: {
        const int x = static_cast<int>(static_cast<short>(LOWORD(lp)));
        const int y = static_cast<int>(static_cast<short>(HIWORD(lp)));
        const int hit = self->hit_test(x, y);
        if (hit >= 0 && static_cast<size_t>(hit) < self->rects_.size() && self->tree_) {
            const u32 nid = self->rects_[static_cast<size_t>(hit)].node_id;
            if (nid < self->tree_->node_count()) {
                const DiskNode& dn = self->tree_->node(nid);
                const u32 dir_id = dn.is_dir() ? nid : dn.parent;
                if (dir_id != kInvalidId && dir_id < self->tree_->node_count() &&
                    self->tree_->is_alive(dir_id) && self->tree_->node(dir_id).is_dir()) {
                    if (self->on_drill) {
                        self->on_drill(dir_id);
                    }
                }
            }
        }
        return 0;
    }

    case WM_RBUTTONUP: {
        const int x = static_cast<int>(static_cast<short>(LOWORD(lp)));
        const int y = static_cast<int>(static_cast<short>(HIWORD(lp)));
        const int hit = self->hit_test(x, y);
        if (hit >= 0 && static_cast<size_t>(hit) < self->rects_.size()) {
            const u32 nid = self->rects_[static_cast<size_t>(hit)].node_id;
            self->set_selected_node(nid);
            if (self->on_select) {
                self->on_select(nid);
            }
            if (self->on_context_menu) {
                POINT pt{ x, y };
                ClientToScreen(hwnd, &pt);
                self->on_context_menu(nid, pt);
            }
        }
        return 0;
    }

    default:
        break;
    }

    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace hs

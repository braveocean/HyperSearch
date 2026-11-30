#include "ui/preview_pane.h"
#include "core/utf8.h"

#include <wincodec.h>
#include <algorithm>
#include <cstdio>
#include <vector>

namespace hs {

namespace {

constexpr wchar_t kPreviewClass[] = L"HyperSearchPreviewPane";

bool is_image_ext(std::string_view ext) noexcept {
    return ext == "png" || ext == "jpg" || ext == "jpeg" || ext == "bmp" ||
           ext == "gif" || ext == "webp" || ext == "ico" || ext == "tif" || ext == "tiff";
}

bool is_text_ext(std::string_view ext) noexcept {
    return ext == "txt" || ext == "md" || ext == "c" || ext == "cc" || ext == "cpp" ||
           ext == "cxx" || ext == "h" || ext == "hh" || ext == "hpp" || ext == "hlsl" ||
           ext == "glsl" || ext == "json" || ext == "xml" || ext == "yaml" || ext == "yml" ||
           ext == "ini" || ext == "cfg" || ext == "toml" || ext == "cmake" || ext == "py" ||
           ext == "js" || ext == "ts" || ext == "tsx" || ext == "rs" || ext == "go" ||
           ext == "cs" || ext == "java" || ext == "lua" || ext == "sh" || ext == "bat" ||
           ext == "ps1" || ext == "csv" || ext == "log" || ext == "html" || ext == "css" ||
           ext == "rc" || ext == "manifest";
}

} // namespace

PreviewPane::~PreviewPane() {
    clear_bitmap();
    destroy();
}

void PreviewPane::clear_bitmap() {
    if (thumb_bmp_) {
        DeleteObject(thumb_bmp_);
        thumb_bmp_ = nullptr;
    }
    thumb_w_ = thumb_h_ = img_orig_w_ = img_orig_h_ = 0;
}

bool PreviewPane::create(HWND parent, HINSTANCE hinst, const ThemePalette* theme) {
    theme_ = theme;

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = hinst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kPreviewClass;
    RegisterClassExW(&wc);

    hwnd_ = CreateWindowExW(
        0, kPreviewClass, L"",
        WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN,
        0, 0, 280, 400, parent, nullptr, hinst, this);
    return hwnd_ != nullptr;
}

void PreviewPane::destroy() {
    if (hwnd_) {
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
}

void PreviewPane::set_theme(const ThemePalette* theme) {
    theme_ = theme;
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void PreviewPane::set_bounds(int x, int y, int w, int h) {
    if (hwnd_) MoveWindow(hwnd_, x, y, w, h, TRUE);
}

void PreviewPane::show(bool visible) {
    visible_ = visible;
    if (hwnd_) ShowWindow(hwnd_, visible ? SW_SHOW : SW_HIDE);
}

void PreviewPane::load_image_thumbnail(const std::wstring& path) {
    IWICImagingFactory* factory = nullptr;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&factory))) || !factory) {
        return;
    }

    IWICBitmapDecoder* decoder = nullptr;
    if (SUCCEEDED(factory->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
                                                     WICDecodeMetadataCacheOnDemand, &decoder)) && decoder) {
        IWICBitmapFrameDecode* frame = nullptr;
        if (SUCCEEDED(decoder->GetFrame(0, &frame)) && frame) {
            UINT w = 0, h = 0;
            frame->GetSize(&w, &h);
            img_orig_w_ = static_cast<int>(w);
            img_orig_h_ = static_cast<int>(h);

            if (w > 0 && h > 0) {
                const int max_dim = 260;
                UINT tw = w, th = h;
                if (w > static_cast<UINT>(max_dim) || h > static_cast<UINT>(max_dim)) {
                    const double s = std::min(static_cast<double>(max_dim) / w,
                                              static_cast<double>(max_dim) / h);
                    tw = std::max<UINT>(1, static_cast<UINT>(w * s));
                    th = std::max<UINT>(1, static_cast<UINT>(h * s));
                }

                IWICBitmapScaler* scaler = nullptr;
                IWICFormatConverter* conv = nullptr;
                if (SUCCEEDED(factory->CreateBitmapScaler(&scaler)) &&
                    SUCCEEDED(scaler->Initialize(frame, tw, th, WICBitmapInterpolationModeFant)) &&
                    SUCCEEDED(factory->CreateFormatConverter(&conv)) &&
                    SUCCEEDED(conv->Initialize(scaler, GUID_WICPixelFormat32bppBGRA,
                                               WICBitmapDitherTypeNone, nullptr, 0.0,
                                               WICBitmapPaletteTypeCustom))) {
                    BITMAPINFO bmi{};
                    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                    bmi.bmiHeader.biWidth = static_cast<LONG>(tw);
                    bmi.bmiHeader.biHeight = -static_cast<LONG>(th); // top-down
                    bmi.bmiHeader.biPlanes = 1;
                    bmi.bmiHeader.biBitCount = 32;
                    bmi.bmiHeader.biCompression = BI_RGB;

                    void* bits = nullptr;
                    HDC hdc = GetDC(hwnd_);
                    HBITMAP bmp = CreateDIBSection(hdc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
                    ReleaseDC(hwnd_, hdc);

                    if (bmp && bits) {
                        const UINT stride = tw * 4;
                        if (SUCCEEDED(conv->CopyPixels(nullptr, stride, stride * th,
                                                       static_cast<BYTE*>(bits)))) {
                            thumb_bmp_ = bmp;
                            thumb_w_ = static_cast<int>(tw);
                            thumb_h_ = static_cast<int>(th);
                        } else {
                            DeleteObject(bmp);
                        }
                    }
                }
                if (conv) conv->Release();
                if (scaler) scaler->Release();
            }
            frame->Release();
        }
        decoder->Release();
    }
    factory->Release();
}

void PreviewPane::load_text_snippet(const std::wstring& path) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;

    char buf[4096];
    DWORD got = 0;
    if (ReadFile(h, buf, sizeof(buf), &got, nullptr) && got > 0) {
        // Quick binary check (avoid dumping raw executables)
        int nul_count = 0;
        const DWORD check_len = std::min<DWORD>(got, 512);
        for (DWORD i = 0; i < check_len; ++i) {
            if (buf[i] == '\0') ++nul_count;
        }
        if (nul_count < 8) {
            // Strip UTF-8 BOM if present
            size_t start = 0;
            if (got >= 3 && static_cast<u8>(buf[0]) == 0xEF &&
                static_cast<u8>(buf[1]) == 0xBB && static_cast<u8>(buf[2]) == 0xBF) {
                start = 3;
            }
            text_snippet_ = utf8_to_utf16(std::string_view(buf + start, got - start));
            // Keep first ~22 lines for clean rendering
            int lines = 0;
            for (size_t i = 0; i < text_snippet_.size(); ++i) {
                if (text_snippet_[i] == L'\n' && ++lines >= 22) {
                    text_snippet_.resize(i);
                    break;
                }
            }
        }
    }
    CloseHandle(h);
}

void PreviewPane::update_selection(const FileDatabase& db, const std::vector<EntryRef>& selected, bool force) {
    // Skip redundant reloads & repaints when selection didn't actually change
    if (!force && selected == last_selected_) return;
    last_selected_ = selected;

    clear_bitmap();
    title_.clear();
    full_path_.clear();
    meta_lines_.clear();
    text_snippet_.clear();
    multi_select_ = false;

    if (selected.empty()) {
        if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }

    std::shared_lock<std::shared_mutex> lk(db.mutex());
    if (selected.size() > 1) {
        multi_select_ = true;
        u64 total_sz = 0;
        u32 dirs = 0, files = 0;
        for (EntryRef r : selected) {
            if (!db.is_alive(r)) continue;
            if (r.is_dir()) ++dirs;
            else { ++files; total_sz += db.get_size(r); }
        }
        title_ = L"已选中 " + std::to_wstring(selected.size()) + L" 个项目";
        meta_lines_ = L"文件数: " + std::to_wstring(files) +
                      L"\n文件夹数: " + std::to_wstring(dirs) +
                      L"\n合计大小: " + utf8_to_utf16(format_size_bytes(total_sz)) +
                      L"\n\n提示: 按 F2 可执行多文件正则批量重命名";
        if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }

    const EntryRef ref = selected[0];
    if (!db.is_alive(ref)) {
        if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }

    std::string full_utf8;
    db.get_entry_full_path(ref, full_utf8);
    std::string nm_buf;
    db.get_name(ref, nm_buf);
    const std::string_view nm = nm_buf;
    const std::string_view ext = db.get_ext_name(ref);

    title_ = utf8_to_utf16(nm);
    full_path_ = utf8_to_utf16(full_utf8);

    char frn_hex[32];
    std::snprintf(frn_hex, sizeof(frn_hex), "0x%012llX",
                  static_cast<unsigned long long>(db.get_frn(ref)));

    const u32 attrs = db.get_attrs(ref);
    std::string attr_str;
    if (attrs & FILE_ATTRIBUTE_DIRECTORY) attr_str += "D";
    if (attrs & FILE_ATTRIBUTE_ARCHIVE)   attr_str += "A";
    if (attrs & FILE_ATTRIBUTE_READONLY)  attr_str += "R";
    if (attrs & FILE_ATTRIBUTE_HIDDEN)    attr_str += "H";
    if (attrs & FILE_ATTRIBUTE_SYSTEM)    attr_str += "S";
    if (attr_str.empty()) attr_str = "-";

    std::string meta =
        std::string("类型: ") + (ref.is_dir() ? "文件夹" : (ext.empty() ? "文件" : std::string(ext))) +
        "\n大小: " + (ref.is_dir() ? "<目录>" : format_size_bytes(db.get_size(ref))) +
        "\n修改: " + format_filetime_local(db.get_mtime(ref)) +
        "\n创建: " + format_filetime_local(db.get_ctime(ref)) +
        "\nFRN : " + frn_hex +
        "\n属性: " + attr_str;
    meta_lines_ = utf8_to_utf16(meta);

    lk.unlock();

    if (!ref.is_dir()) {
        if (is_image_ext(ext)) {
            load_image_thumbnail(full_path_);
            if (img_orig_w_ > 0) {
                meta_lines_ += L"\n尺寸: " + std::to_wstring(img_orig_w_) +
                               L" × " + std::to_wstring(img_orig_h_);
            }
        } else if (is_text_ext(ext) || ext.empty()) {
            load_text_snippet(full_path_);
        }
    }

    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void PreviewPane::on_paint(HDC hdc, const RECT& rc) {
    if (!theme_) return;
    FillRect(hdc, &rc, theme_->br_surface);

    // Left divider line
    HPEN pen = CreatePen(PS_SOLID, 1, theme_->border);
    HGDIOBJ old_pen = SelectObject(hdc, pen);
    MoveToEx(hdc, 0, 0, nullptr);
    LineTo(hdc, 0, rc.bottom);
    SelectObject(hdc, old_pen);
    DeleteObject(pen);

    SetBkMode(hdc, TRANSPARENT);
    const int pad = scale_dpi(12, theme_->dpi);
    int y = pad;
    const int w = rc.right - pad * 2;
    if (w <= 20) return;

    if (title_.empty()) {
        SelectObject(hdc, theme_->font_ui);
        SetTextColor(hdc, theme_->muted);
        RECT empty_rc = { pad, rc.bottom / 2 - 24, rc.right - pad, rc.bottom / 2 + 24 };
        DrawTextW(hdc, L"选中任意文件以快速预览\n(Alt+P 开关预览窗格)", -1, &empty_rc,
                  DT_CENTER | DT_WORDBREAK);
        return;
    }

    // Header Title
    SelectObject(hdc, theme_->font_ui_bold);
    SetTextColor(hdc, theme_->fg);
    RECT title_rc = { pad, y, rc.right - pad, y + scale_dpi(38, theme_->dpi) };
    const int th = DrawTextW(hdc, title_.c_str(), -1, &title_rc, DT_LEFT | DT_WORDBREAK | DT_NOPREFIX);
    y += th + scale_dpi(4, theme_->dpi);

    if (!full_path_.empty()) {
        SelectObject(hdc, theme_->font_ui);
        SetTextColor(hdc, theme_->muted);
        RECT path_rc = { pad, y, rc.right - pad, y + scale_dpi(44, theme_->dpi) };
        const int ph = DrawTextW(hdc, full_path_.c_str(), -1, &path_rc,
                                 DT_LEFT | DT_WORDBREAK | DT_NOPREFIX | DT_END_ELLIPSIS);
        y += ph + scale_dpi(10, theme_->dpi);
    }

    // Image Thumbnail
    if (thumb_bmp_ && thumb_w_ > 0 && thumb_h_ > 0) {
        const double scale = std::min(1.0, static_cast<double>(w) / thumb_w_);
        const int dw = std::max(1, static_cast<int>(thumb_w_ * scale));
        const int dh = std::max(1, static_cast<int>(thumb_h_ * scale));
        const int dx = pad + (w - dw) / 2;

        HDC mem_dc = CreateCompatibleDC(hdc);
        HGDIOBJ old_bmp = SelectObject(mem_dc, thumb_bmp_);
        SetStretchBltMode(hdc, HALFTONE);
        StretchBlt(hdc, dx, y, dw, dh, mem_dc, 0, 0, thumb_w_, thumb_h_, SRCCOPY);
        SelectObject(mem_dc, old_bmp);
        DeleteDC(mem_dc);
        y += dh + scale_dpi(10, theme_->dpi);
    }

    // Metadata box
    if (!meta_lines_.empty()) {
        SelectObject(hdc, theme_->font_mono);
        RECT calc_rc = { pad + 8, y + 6, rc.right - pad - 8, y + scale_dpi(180, theme_->dpi) };
        const int mh = DrawTextW(hdc, meta_lines_.c_str(), -1, &calc_rc,
                                 DT_CALCRECT | DT_LEFT | DT_WORDBREAK | DT_NOPREFIX);

        RECT box_rc = { pad, y, rc.right - pad, y + mh + 12 };
        FillRect(hdc, &box_rc, theme_->br_bg);
        HPEN bp = CreatePen(PS_SOLID, 1, theme_->border);
        HGDIOBJ op = SelectObject(hdc, bp);
        HGDIOBJ ob = SelectObject(hdc, GetStockObject(NULL_BRUSH));
        Rectangle(hdc, box_rc.left, box_rc.top, box_rc.right, box_rc.bottom);
        SelectObject(hdc, ob);
        SelectObject(hdc, op);
        DeleteObject(bp);

        SetTextColor(hdc, theme_->fg);
        RECT draw_rc = { box_rc.left + 8, box_rc.top + 6, box_rc.right - 8, box_rc.bottom - 6 };
        DrawTextW(hdc, meta_lines_.c_str(), -1, &draw_rc, DT_LEFT | DT_WORDBREAK | DT_NOPREFIX);
        y = box_rc.bottom + scale_dpi(10, theme_->dpi);
    }

    // Text / Code Preview Box
    if (!text_snippet_.empty() && y + 40 < rc.bottom) {
        RECT code_box = { pad, y, rc.right - pad, rc.bottom - pad };
        FillRect(hdc, &code_box, theme_->br_bg);
        HPEN bp = CreatePen(PS_SOLID, 1, theme_->border);
        HGDIOBJ op = SelectObject(hdc, bp);
        HGDIOBJ ob = SelectObject(hdc, GetStockObject(NULL_BRUSH));
        Rectangle(hdc, code_box.left, code_box.top, code_box.right, code_box.bottom);
        SelectObject(hdc, ob);
        SelectObject(hdc, op);
        DeleteObject(bp);

        SelectObject(hdc, theme_->font_mono);
        SetTextColor(hdc, theme_->fg);
        RECT tr = { code_box.left + 8, code_box.top + 6, code_box.right - 8, code_box.bottom - 6 };
        DrawTextW(hdc, text_snippet_.c_str(), -1, &tr, DT_LEFT | DT_NOPREFIX | DT_EXPANDTABS | DT_WORDBREAK);
    }
}

LRESULT CALLBACK PreviewPane::wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    PreviewPane* self = reinterpret_cast<PreviewPane*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        self = static_cast<PreviewPane*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    }
    if (msg == WM_PAINT && self) {
        PAINTSTRUCT ps{};
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT rc{};
        GetClientRect(hwnd, &rc);
        const int w = rc.right - rc.left;
        const int h = rc.bottom - rc.top;
        if (w > 0 && h > 0) {
            // Double-buffered offscreen paint -> 100% flicker-free!
            HDC mem_dc = CreateCompatibleDC(hdc);
            HBITMAP mem_bmp = CreateCompatibleBitmap(hdc, w, h);
            HGDIOBJ old_bmp = SelectObject(mem_dc, mem_bmp);
            self->on_paint(mem_dc, rc);
            BitBlt(hdc, 0, 0, w, h, mem_dc, 0, 0, SRCCOPY);
            SelectObject(mem_dc, old_bmp);
            DeleteObject(mem_bmp);
            DeleteDC(mem_dc);
        }
        EndPaint(hwnd, &ps);
        return 0;
    }
    if (msg == WM_ERASEBKGND) return 1;
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace hs

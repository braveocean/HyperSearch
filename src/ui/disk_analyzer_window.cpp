#include "ui/disk_analyzer_window.h"
#include "core/utf8.h"
#include "ntfs/volume_utils.h"
#include "ui/shell_integration.h"

#include <commdlg.h>
#include <shellapi.h>
#include <uxtheme.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <unordered_map>

namespace hs {

namespace {

constexpr wchar_t kDiskAnalyzerWndClass[] = L"HyperSearchDiskAnalyzerClass";

// Child control IDs
constexpr int kIdComboTarget         = 101;
constexpr int kIdBtnScan             = 102;
constexpr int kIdBtnRefresh          = 103;
constexpr int kIdBtnExport           = 104;
constexpr int kIdBtnElevate          = 105;

constexpr int kIdTabMode             = 110;
constexpr int kIdLvTree              = 111;

constexpr int kIdEditFileFilter      = 120;
constexpr int kIdEditExtFilter       = 121;
constexpr int kIdComboFileMin        = 122;
constexpr int kIdLblFileCount        = 123;
constexpr int kIdLvFiles             = 124;

constexpr int kIdComboCleanupCat     = 130;
constexpr int kIdBtnCleanupSelAll    = 131;
constexpr int kIdBtnCleanupSelNone   = 132;
constexpr int kIdBtnCleanupRun       = 133;
constexpr int kIdLblCleanupSummary   = 134;
constexpr int kIdLvCleanup           = 135;

constexpr int kIdComboDupMin         = 140;
constexpr int kIdBtnDupScan          = 141;
constexpr int kIdComboDupKeep        = 142;
constexpr int kIdBtnDupAuto          = 143;
constexpr int kIdBtnDupDel           = 144;
constexpr int kIdLblDupStatus        = 145;
constexpr int kIdLvDups              = 146;

constexpr int kIdLvExt               = 150;

constexpr int kIdBtnTmUp             = 160;
constexpr int kIdBtnTmRoot           = 161;
constexpr int kIdBtnTmClearExt       = 162;
constexpr int kIdBtnTmToggle         = 163;
constexpr int kIdTreemap             = 164;

// Context menu command IDs
constexpr UINT kCtxOpen              = 3001;
constexpr UINT kCtxOpenFolder        = 3002;
constexpr UINT kCtxSearchInMain      = 3003;
constexpr UINT kCtxDrillTreemap      = 3004;
constexpr UINT kCtxCopyPath          = 3005;
constexpr UINT kCtxDelRecycle        = 3006;
constexpr UINT kCtxDelPermanent      = 3007;
constexpr UINT kCtxExplorerMenu      = 3008;

constexpr UINT_PTR kTabSubclassId    = 0x48535442u;

void utf8_to_wide_buf(std::string_view s, wchar_t* dst, int dst_cap) noexcept {
    if (dst_cap <= 0) return;
    if (s.empty()) {
        dst[0] = L'\0';
        return;
    }
    bool ascii = true;
    for (unsigned char c : s) {
        if (c >= 0x80u) {
            ascii = false;
            break;
        }
    }
    if (ascii) {
        const size_t n = std::min<size_t>(s.size(), static_cast<size_t>(dst_cap - 1));
        for (size_t i = 0; i < n; ++i) {
            dst[i] = static_cast<wchar_t>(static_cast<unsigned char>(s[i]));
        }
        dst[n] = L'\0';
        return;
    }
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), dst, dst_cap - 1);
    dst[(n > 0) ? n : 0] = L'\0';
}

void format_size_wide(u64 bytes, wchar_t* dst, size_t cap) noexcept {
    if (cap == 0) return;
    if (bytes < 1024ULL) {
        swprintf_s(dst, cap, L"%llu B", static_cast<unsigned long long>(bytes));
    } else if (bytes < 1048576ULL) {
        swprintf_s(dst, cap, L"%.1f KB", static_cast<double>(bytes) / 1024.0);
    } else if (bytes < 1073741824ULL) {
        swprintf_s(dst, cap, L"%.1f MB", static_cast<double>(bytes) / 1048576.0);
    } else if (bytes < 1099511627776ULL) {
        swprintf_s(dst, cap, L"%.2f GB", static_cast<double>(bytes) / 1073741824.0);
    } else {
        swprintf_s(dst, cap, L"%.2f TB", static_cast<double>(bytes) / 1099511627776.0);
    }
}

std::wstring format_size_wstr(u64 bytes) {
    wchar_t buf[64];
    format_size_wide(bytes, buf, _countof(buf));
    return buf;
}

void format_u32_grouped(u32 v, wchar_t* dst, size_t cap) noexcept {
    if (cap == 0) return;
    wchar_t raw[32];
    swprintf_s(raw, L"%u", v);
    const size_t len = wcslen(raw);
    size_t pos = 0;
    for (size_t i = 0; i < len && pos + 1 < cap; ++i) {
        if (i > 0 && ((len - i) % 3) == 0) {
            dst[pos++] = L',';
            if (pos + 1 >= cap) break;
        }
        dst[pos++] = raw[i];
    }
    dst[pos] = L'\0';
}

void format_filetime_wide(u64 filetime_100ns, wchar_t* dst, size_t cap) noexcept {
    if (filetime_100ns == 0 || cap == 0) {
        if (cap > 0) dst[0] = L'\0';
        return;
    }
    FILETIME ft;
    ft.dwLowDateTime  = static_cast<DWORD>(filetime_100ns & 0xFFFFFFFFULL);
    ft.dwHighDateTime = static_cast<DWORD>(filetime_100ns >> 32);
    FILETIME local_ft{};
    SYSTEMTIME st{};
    if (!FileTimeToLocalFileTime(&ft, &local_ft) || !FileTimeToSystemTime(&local_ft, &st)) {
        dst[0] = L'\0';
        return;
    }
    swprintf_s(dst, cap, L"%04u-%02u-%02u %02u:%02u",
               st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute);
}

[[nodiscard]] constexpr COLORREF rgb_from_u32(u32 rgb) noexcept {
    return RGB((rgb >> 16) & 0xFFu, (rgb >> 8) & 0xFFu, rgb & 0xFFu);
}

[[nodiscard]] COLORREF blend_color(COLORREF fg, COLORREF bg, int fg_weight_256) noexcept {
    const int inv = 256 - fg_weight_256;
    const int r = (GetRValue(fg) * fg_weight_256 + GetRValue(bg) * inv) >> 8;
    const int g = (GetGValue(fg) * fg_weight_256 + GetGValue(bg) * inv) >> 8;
    const int b = (GetBValue(fg) * fg_weight_256 + GetBValue(bg) * inv) >> 8;
    return RGB(r, g, b);
}

void fill_solid_rect(HDC hdc, const RECT& rc, COLORREF color) noexcept {
    SetBkColor(hdc, color);
    ExtTextOutW(hdc, 0, 0, ETO_OPAQUE, &rc, nullptr, 0, nullptr);
}

void sync_combo_height(HWND combo, int bar_h, int dpi) noexcept {
    if (!combo) return;
    const int edge_est = GetSystemMetrics(SM_CYEDGE) * 2 + 2;
    int item_h = std::max(14, bar_h - edge_est);
    SendMessageW(combo, CB_SETITEMHEIGHT, static_cast<WPARAM>(-1), item_h);

    RECT crc{};
    GetWindowRect(combo, &crc);
    const int actual_h = crc.bottom - crc.top;
    if (actual_h > 0 && actual_h != bar_h) {
        item_h = std::max(12, item_h + (bar_h - actual_h));
        SendMessageW(combo, CB_SETITEMHEIGHT, static_cast<WPARAM>(-1), item_h);
    }
    SendMessageW(combo, CB_SETITEMHEIGHT, 0, scale_dpi(22, dpi));
}

void theme_listview(HWND lv, const ThemePalette& pal) {
    if (!lv) return;
    SetWindowTheme(lv, pal.dark ? L"DarkMode_Explorer" : L"Explorer", nullptr);
    ListView_SetBkColor(lv, pal.bg);
    ListView_SetTextBkColor(lv, pal.bg);
    ListView_SetTextColor(lv, pal.fg);
    HWND hdr = ListView_GetHeader(lv);
    if (hdr) {
        SetWindowTheme(hdr, pal.dark ? L"DarkMode_ItemsView" : L"Explorer", nullptr);
    }
    SendMessageW(lv, WM_SETFONT, reinterpret_cast<WPARAM>(pal.font_ui), TRUE);
}

std::string get_window_text_utf8(HWND hwnd) {
    if (!hwnd) return {};
    const int len = GetWindowTextLengthW(hwnd);
    if (len <= 0) return {};
    std::wstring w(static_cast<size_t>(len), L'\0');
    GetWindowTextW(hwnd, w.data(), len + 1);
    return utf16_to_utf8(w);
}

bool contains_ascii_nocase(std::string_view hay, std::string_view needle_lower) noexcept {
    if (needle_lower.empty()) return true;
    if (hay.size() < needle_lower.size()) return false;
    const size_t lim = hay.size() - needle_lower.size();
    for (size_t i = 0; i <= lim; ++i) {
        if (ascii_lower(hay[i]) == needle_lower[0]) {
            bool ok = true;
            for (size_t j = 1; j < needle_lower.size(); ++j) {
                if (ascii_lower(hay[i + j]) != needle_lower[j]) {
                    ok = false;
                    break;
                }
            }
            if (ok) return true;
        }
    }
    return false;
}

std::string trim_ascii_lower(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
    return to_lower_ascii(s);
}

std::vector<std::string> parse_ext_tokens(std::string_view raw) {
    std::vector<std::string> out;
    size_t i = 0;
    while (i < raw.size()) {
        while (i < raw.size() && (raw[i] == ';' || raw[i] == ',' || raw[i] == ' ' || raw[i] == '\t')) {
            ++i;
        }
        if (i >= raw.size()) break;
        size_t j = i;
        while (j < raw.size() && raw[j] != ';' && raw[j] != ',' && raw[j] != ' ' && raw[j] != '\t') {
            ++j;
        }
        std::string tok = to_lower_ascii(raw.substr(i, j - i));
        if (!tok.empty() && tok.front() == '.') {
            tok.erase(0, 1);
        }
        if (!tok.empty()) {
            out.push_back(std::move(tok));
        }
        i = j;
    }
    return out;
}

bool try_advance_throttle(std::atomic<i64>& last_ms, i64 min_interval_ms) noexcept {
    const i64 now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    i64 prev = last_ms.load(std::memory_order_relaxed);
    while (now_ms - prev >= min_interval_ms) {
        if (last_ms.compare_exchange_weak(prev, now_ms, std::memory_order_relaxed)) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool is_drive_recycle_bin_root(std::wstring_view wpath, wchar_t& out_drive) noexcept {
    if (wpath.size() == 16 && (wpath[15] == L'\\' || wpath[15] == L'/')) {
        wpath.remove_suffix(1);
    }
    if (wpath.size() != 15) return false;
    const wchar_t drv = wpath[0];
    const bool alpha = (drv >= L'A' && drv <= L'Z') || (drv >= L'a' && drv <= L'z');
    if (!alpha || wpath[1] != L':' || (wpath[2] != L'\\' && wpath[2] != L'/')) {
        return false;
    }
    if (_wcsnicmp(wpath.data() + 3, L"$Recycle.Bin", 12) != 0) {
        return false;
    }
    out_drive = drv;
    return true;
}

} // namespace

struct DiskAnalyzerWindow::ModalScope {
    DiskAnalyzerWindow& win;
    explicit ModalScope(DiskAnalyzerWindow& w) noexcept : win(w) { ++win.modal_depth_; }
    ~ModalScope() {
        if (--win.modal_depth_ == 0) {
            if (win.closing_.load(std::memory_order_relaxed)) {
                win.has_deferred_scan_done_ = false;
                if (!win.in_destructor_ && win.on_closed_) {
                    auto cb = win.on_closed_;
                    cb();
                }
            } else if (win.has_deferred_scan_done_) {
                const u64 g = win.deferred_scan_done_gen_;
                win.has_deferred_scan_done_ = false;
                if (win.hwnd_ && IsWindow(win.hwnd_)) {
                    PostMessageW(win.hwnd_, WM_DA_SCAN_DONE, 0, static_cast<LPARAM>(g));
                }
            }
        }
    }
    ModalScope(const ModalScope&) = delete;
    ModalScope& operator=(const ModalScope&) = delete;
};

DiskAnalyzerWindow::DiskAnalyzerWindow(
    HINSTANCE hinst,
    bool dark_theme,
    std::function<void(const std::string&)> on_search_in_main,
    std::function<void()> on_relaunch_admin,
    std::function<void()> on_closed)
    : hinst_(hinst)
    , initial_dark_(dark_theme)
    , on_search_in_main_(std::move(on_search_in_main))
    , on_relaunch_admin_(std::move(on_relaunch_admin))
    , on_closed_(std::move(on_closed)) {}

DiskAnalyzerWindow::~DiskAnalyzerWindow() {
    in_destructor_ = true;
    closing_.store(true);
    scan_cancel_.store(true);
    dup_cancel_.store(true);
    if (scan_thread_.joinable()) scan_thread_.join();
    if (dup_thread_.joinable()) dup_thread_.join();
    icon_cache_.stop();
    treemap_.destroy();
    if (hwnd_ && IsWindow(hwnd_)) {
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
    free_custom_gdi();
    free_theme_palette(theme_);
}

bool DiskAnalyzerWindow::create_and_show(HWND reference_wnd) {
    if (is_open()) {
        bring_to_front();
        return true;
    }

    closing_.store(false);
    scan_cancel_.store(false);
    dup_cancel_.store(false);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    if (!GetClassInfoExW(hinst_, kDiskAnalyzerWndClass, &wc)) {
        wc.style = CS_HREDRAW | CS_VREDRAW;
        wc.lpfnWndProc = wnd_proc;
        wc.hInstance = hinst_;
        wc.hIcon = LoadIconW(hinst_, MAKEINTRESOURCEW(1));
        wc.hIconSm = wc.hIcon;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = nullptr;
        wc.lpszClassName = kDiskAnalyzerWndClass;
        RegisterClassExW(&wc);
    }

    int dpi = static_cast<int>(GetDpiForSystem());
    if (reference_wnd && IsWindow(reference_wnd)) {
        const UINT ref_dpi = GetDpiForWindow(reference_wnd);
        if (ref_dpi > 0) dpi = static_cast<int>(ref_dpi);
    }
    init_theme_palette(theme_, initial_dark_, dpi);

    const int W = scale_dpi(1240, dpi);
    const int H = scale_dpi(780, dpi);

    RECT work_rc{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work_rc, 0);
    int sx = work_rc.left + ((work_rc.right - work_rc.left) - W) / 2;
    int sy = work_rc.top + ((work_rc.bottom - work_rc.top) - H) / 2;

    if (reference_wnd && IsWindow(reference_wnd)) {
        HMONITOR hmon = MonitorFromWindow(reference_wnd, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(hmon, &mi)) {
            work_rc = mi.rcWork;
        }
        RECT ref_rc{};
        if (GetWindowRect(reference_wnd, &ref_rc)) {
            sx = ref_rc.left + ((ref_rc.right - ref_rc.left) - W) / 2 + scale_dpi(24, dpi);
            sy = ref_rc.top + ((ref_rc.bottom - ref_rc.top) - H) / 2 + scale_dpi(24, dpi);
        }
        sx = std::clamp(sx, static_cast<int>(work_rc.left), std::max<int>(work_rc.left, work_rc.right - W));
        sy = std::clamp(sy, static_cast<int>(work_rc.top), std::max<int>(work_rc.top, work_rc.bottom - H));
    }

    hwnd_ = CreateWindowExW(
        0,
        kDiskAnalyzerWndClass,
        L"HyperSearch 磁盘空间分析 (WizTree 模式)",
        WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
        sx, sy, W, H,
        nullptr,
        nullptr,
        hinst_,
        this);
    if (!hwnd_) {
        free_theme_palette(theme_);
        return false;
    }

    create_controls();

    icon_cache_.start(hwnd_, WM_DA_ICON_READY);
    HIMAGELIST sys_iml = icon_cache_.system_image_list();
    if (sys_iml) {
        ImageList_GetIconSize(sys_iml, &iml_icon_w_, &iml_icon_h_);
        for (HWND lv : { lv_tree_, lv_files_, lv_cleanup_, lv_dups_ }) {
            ListView_SetImageList(lv, sys_iml, LVSIL_SMALL);
        }
    }

    refresh_targets(false);
    apply_theme(theme_.dark);
    switch_tab(0);
    update_breadcrumb_buttons();

    ShowWindow(hwnd_, SW_SHOW);
    UpdateWindow(hwnd_);
    return true;
}

void DiskAnalyzerWindow::bring_to_front() {
    if (!is_open()) return;
    if (IsIconic(hwnd_)) {
        ShowWindow(hwnd_, SW_RESTORE);
    } else {
        ShowWindow(hwnd_, SW_SHOW);
    }
    SetForegroundWindow(hwnd_);
}

void DiskAnalyzerWindow::close_and_destroy() {
    if (hwnd_ && IsWindow(hwnd_)) {
        DestroyWindow(hwnd_);
    }
}

void DiskAnalyzerWindow::init_custom_gdi() {
    free_custom_gdi();
    const int ui_h = -scale_dpi(13, theme_.dpi);
    font_ui_italic_ = CreateFontW(
        ui_h, 0, 0, 0, FW_NORMAL, TRUE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");

    br_muted_   = CreateSolidBrush(theme_.muted);
    br_border_  = CreateSolidBrush(theme_.border);
    pen_check_  = CreatePen(PS_SOLID, std::max(1, scale_dpi(2, theme_.dpi)), theme_.accent_fg);
}

void DiskAnalyzerWindow::free_custom_gdi() noexcept {
    if (font_ui_italic_) { DeleteObject(font_ui_italic_); font_ui_italic_ = nullptr; }
    if (br_muted_)       { DeleteObject(br_muted_);       br_muted_ = nullptr; }
    if (br_border_)      { DeleteObject(br_border_);      br_border_ = nullptr; }
    if (pen_check_)      { DeleteObject(pen_check_);      pen_check_ = nullptr; }
}

void DiskAnalyzerWindow::create_controls() {
    INITCOMMONCONTROLSEX icc{};
    icc.dwSize = sizeof(icc);
    icc.dwICC = ICC_TAB_CLASSES | ICC_LISTVIEW_CLASSES | ICC_BAR_CLASSES | ICC_STANDARD_CLASSES;
    InitCommonControlsEx(&icc);

    const int dpi = theme_.dpi;

    // Top Row 1: Target selector + Action buttons
    combo_target_ = CreateWindowExW(
        0, L"COMBOBOX", L"",
        WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP,
        0, 0, 320, 240, hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdComboTarget)), hinst_, nullptr);

    auto make_btn = [&](int id, const wchar_t* text, bool visible = true) -> HWND {
        DWORD st = WS_CHILD | BS_PUSHBUTTON | WS_TABSTOP | (visible ? WS_VISIBLE : 0u);
        return CreateWindowExW(
            0, L"BUTTON", text, st,
            0, 0, 80, 28, hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), hinst_, nullptr);
    };

    btn_scan_    = make_btn(kIdBtnScan,    L"扫描");
    btn_refresh_ = make_btn(kIdBtnRefresh, L"刷新盘符");
    btn_export_  = make_btn(kIdBtnExport,  L"导出 CSV");
    if (!is_process_elevated()) {
        btn_elevate_ = make_btn(kIdBtnElevate, L"管理员模式 (MFT)");
    }

    // Mode Tabs
    tab_mode_ = CreateWindowExW(
        0, WC_TABCONTROLW, L"",
        WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | TCS_TABS,
        0, 0, 400, 28, hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdTabMode)), hinst_, nullptr);
    if (tab_mode_) {
        TabCtrl_SetPadding(tab_mode_, scale_dpi(14, dpi), scale_dpi(5, dpi));

        const wchar_t* tab_titles[4] = { L"目录树", L"文件视图", L"清理建议", L"重复大文件" };
        for (int i = 0; i < 4; ++i) {
            TCITEMW ti{};
            ti.mask = TCIF_TEXT;
            ti.pszText = const_cast<LPWSTR>(tab_titles[i]);
            TabCtrl_InsertItem(tab_mode_, i, &ti);
        }
        SetWindowSubclass(tab_mode_, tab_subclass_proc, kTabSubclassId, reinterpret_cast<DWORD_PTR>(this));
    }

    auto make_lv = [&](int id, bool visible, DWORD extra_style = 0) -> HWND {
        DWORD st = WS_CHILD | WS_TABSTOP | LVS_REPORT | LVS_OWNERDATA | LVS_SHOWSELALWAYS |
                   extra_style | (visible ? WS_VISIBLE : 0u);
        HWND lv = CreateWindowExW(
            0, WC_LISTVIEWW, L"", st,
            0, 0, 400, 300, hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), hinst_, nullptr);
        ListView_SetExtendedListViewStyle(lv, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
        return lv;
    };

    auto add_col = [](HWND lv, int idx, const wchar_t* title, int width, int fmt) {
        LVCOLUMNW c{};
        c.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_FMT;
        c.pszText = const_cast<LPWSTR>(title);
        c.cx = width;
        c.fmt = fmt;
        ListView_InsertColumn(lv, idx, &c);
    };

    // Tab 0: Tree-List
    lv_tree_ = make_lv(kIdLvTree, true);
    add_col(lv_tree_, 0, L"名称",     scale_dpi(340, dpi), LVCFMT_LEFT);
    add_col(lv_tree_, 1, L"占比",     scale_dpi(110, dpi), LVCFMT_LEFT);
    add_col(lv_tree_, 2, L"实际占用", scale_dpi(96,  dpi), LVCFMT_RIGHT);
    add_col(lv_tree_, 3, L"逻辑大小", scale_dpi(96,  dpi), LVCFMT_RIGHT);
    add_col(lv_tree_, 4, L"文件数",   scale_dpi(76,  dpi), LVCFMT_RIGHT);
    add_col(lv_tree_, 5, L"目录数",   scale_dpi(68,  dpi), LVCFMT_RIGHT);
    add_col(lv_tree_, 6, L"修改时间", scale_dpi(128, dpi), LVCFMT_RIGHT);

    // Tab 1: File View
    edit_file_filter_ = CreateWindowExW(
        WS_EX_CLIENTEDGE, L"EDIT", L"",
        WS_CHILD | ES_AUTOHSCROLL | WS_TABSTOP,
        0, 0, 200, 26, hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdEditFileFilter)), hinst_, nullptr);
    SendMessageW(edit_file_filter_, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(L"筛选文件名/路径..."));

    edit_ext_filter_ = CreateWindowExW(
        WS_EX_CLIENTEDGE, L"EDIT", L"",
        WS_CHILD | ES_AUTOHSCROLL | WS_TABSTOP,
        0, 0, 120, 26, hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdEditExtFilter)), hinst_, nullptr);
    SendMessageW(edit_ext_filter_, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(L"扩展名(如 mp4)"));

    combo_file_min_ = CreateWindowExW(
        0, L"COMBOBOX", L"",
        WS_CHILD | CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP,
        0, 0, 108, 180, hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdComboFileMin)), hinst_, nullptr);
    for (const wchar_t* s : { L"全部大小", L"> 10 MB", L"> 100 MB", L"> 500 MB", L"> 1 GB" }) {
        SendMessageW(combo_file_min_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(s));
    }
    SendMessageW(combo_file_min_, CB_SETCURSEL, 0, 0);

    lbl_file_count_ = CreateWindowExW(
        0, L"STATIC", L"0 个文件",
        WS_CHILD | SS_LEFT | SS_CENTERIMAGE | SS_ENDELLIPSIS | SS_NOPREFIX,
        0, 0, 160, 26, hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdLblFileCount)), hinst_, nullptr);

    lv_files_ = make_lv(kIdLvFiles, false);
    add_col(lv_files_, 0, L"名称",     scale_dpi(240, dpi), LVCFMT_LEFT);
    add_col(lv_files_, 1, L"路径",     scale_dpi(340, dpi), LVCFMT_LEFT);
    add_col(lv_files_, 2, L"实际占用", scale_dpi(96,  dpi), LVCFMT_RIGHT);
    add_col(lv_files_, 3, L"逻辑大小", scale_dpi(96,  dpi), LVCFMT_RIGHT);
    add_col(lv_files_, 4, L"扩展名",   scale_dpi(72,  dpi), LVCFMT_LEFT);
    add_col(lv_files_, 5, L"修改时间", scale_dpi(128, dpi), LVCFMT_RIGHT);
    update_files_sort_arrows();

    // Tab 2: Cleanup Advisor
    combo_cleanup_cat_ = CreateWindowExW(
        0, L"COMBOBOX", L"",
        WS_CHILD | CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP,
        0, 0, 170, 180, hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdComboCleanupCat)), hinst_, nullptr);
    for (const wchar_t* c : {
            L"全部类别",
            L"系统临时与回收站",
            L"浏览器与显卡缓存",
            L"开发与引擎构建缓存",
            L"大体积冗余文件" }) {
        SendMessageW(combo_cleanup_cat_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(c));
    }
    SendMessageW(combo_cleanup_cat_, CB_SETCURSEL, 0, 0);

    btn_cleanup_sel_all_  = make_btn(kIdBtnCleanupSelAll,  L"全选当前", false);
    btn_cleanup_clear_ = make_btn(kIdBtnCleanupSelNone, L"取消全选", false);
    btn_cleanup_run_      = make_btn(kIdBtnCleanupRun,     L"清理已勾选 (回收站)", false);
    lbl_cleanup_summary_  = CreateWindowExW(
        0, L"STATIC", L"",
        WS_CHILD | SS_LEFT | SS_CENTERIMAGE | SS_ENDELLIPSIS | SS_NOPREFIX,
        0, 0, 220, 26, hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdLblCleanupSummary)), hinst_, nullptr);

    lv_cleanup_ = make_lv(kIdLvCleanup, false);
    add_col(lv_cleanup_, 0, L"路径",       scale_dpi(340, dpi), LVCFMT_LEFT);
    add_col(lv_cleanup_, 1, L"类别",       scale_dpi(132, dpi), LVCFMT_LEFT);
    add_col(lv_cleanup_, 2, L"可释放占用", scale_dpi(98,  dpi), LVCFMT_RIGHT);
    add_col(lv_cleanup_, 3, L"文件数",     scale_dpi(72,  dpi), LVCFMT_RIGHT);
    add_col(lv_cleanup_, 4, L"安全级别",   scale_dpi(96,  dpi), LVCFMT_CENTER);
    add_col(lv_cleanup_, 5, L"说明",       scale_dpi(220, dpi), LVCFMT_LEFT);

    // Tab 3: Duplicate Finder
    combo_dup_min_ = CreateWindowExW(
        0, L"COMBOBOX", L"",
        WS_CHILD | CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP,
        0, 0, 96, 180, hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdComboDupMin)), hinst_, nullptr);
    for (const wchar_t* s : { L"10 MB", L"50 MB", L"100 MB", L"500 MB" }) {
        SendMessageW(combo_dup_min_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(s));
    }
    SendMessageW(combo_dup_min_, CB_SETCURSEL, 0, 0);

    btn_dup_scan_ = make_btn(kIdBtnDupScan, L"开始查重", false);

    combo_dup_keep_ = CreateWindowExW(
        0, L"COMBOBOX", L"",
        WS_CHILD | CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP,
        0, 0, 128, 180, hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdComboDupKeep)), hinst_, nullptr);
    for (const wchar_t* s : { L"保留最早修改", L"保留最新修改", L"保留路径最短" }) {
        SendMessageW(combo_dup_keep_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(s));
    }
    SendMessageW(combo_dup_keep_, CB_SETCURSEL, 0, 0);

    btn_dup_auto_ = make_btn(kIdBtnDupAuto, L"应用自动勾选", false);
    btn_dup_del_  = make_btn(kIdBtnDupDel,  L"删除已勾选副本", false);
    lbl_dup_status_ = CreateWindowExW(
        0, L"STATIC", L"点击“开始查重”查找重复大文件",
        WS_CHILD | SS_LEFT | SS_CENTERIMAGE | SS_ENDELLIPSIS | SS_NOPREFIX,
        0, 0, 220, 26, hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdLblDupStatus)), hinst_, nullptr);

    lv_dups_ = make_lv(kIdLvDups, false);
    add_col(lv_dups_, 0, L"文件名",     scale_dpi(220, dpi), LVCFMT_LEFT);
    add_col(lv_dups_, 1, L"完整路径",   scale_dpi(340, dpi), LVCFMT_LEFT);
    add_col(lv_dups_, 2, L"单文件占用", scale_dpi(96,  dpi), LVCFMT_RIGHT);
    add_col(lv_dups_, 3, L"组浪费空间", scale_dpi(98,  dpi), LVCFMT_RIGHT);
    add_col(lv_dups_, 4, L"修改时间",   scale_dpi(128, dpi), LVCFMT_RIGHT);
    add_col(lv_dups_, 5, L"组号",       scale_dpi(60,  dpi), LVCFMT_CENTER);

    // Right panel: Extension summary
    lv_ext_ = make_lv(kIdLvExt, true, LVS_SINGLESEL);
    add_col(lv_ext_, 0, L"扩展名",   scale_dpi(92, dpi), LVCFMT_LEFT);
    add_col(lv_ext_, 1, L"占比",     scale_dpi(54, dpi), LVCFMT_RIGHT);
    add_col(lv_ext_, 2, L"实际占用", scale_dpi(82, dpi), LVCFMT_RIGHT);
    add_col(lv_ext_, 3, L"数量",     scale_dpi(60, dpi), LVCFMT_RIGHT);

    // Bottom Treemap bar + control
    btn_tm_up_        = make_btn(kIdBtnTmUp,       L"↑ 上级");
    btn_tm_root_      = make_btn(kIdBtnTmRoot,     L"根目录");
    btn_tm_clear_ext_ = make_btn(kIdBtnTmClearExt, L"清除高亮");
    btn_tm_toggle_    = make_btn(kIdBtnTmToggle,   L"隐藏树图");

    treemap_.create(hwnd_, hinst_, &theme_, kIdTreemap);
    treemap_.on_select = [this](u32 node_id) {
        reveal_and_select_node(node_id);
    };
    treemap_.on_drill = [this](u32 dir_id) {
        drill_treemap_to(dir_id);
    };
    treemap_.on_context_menu = [this](u32 node_id, POINT pt) {
        show_nodes_context_menu({ node_id }, pt);
    };
}

void DiskAnalyzerWindow::apply_theme(bool dark) {
    init_theme_palette(theme_, dark, theme_.dpi);
    init_custom_gdi();

    if (!hwnd_) return;
    apply_dark_titlebar(hwnd_, dark);

    for (HWND lv : { lv_tree_, lv_files_, lv_cleanup_, lv_dups_, lv_ext_ }) {
        theme_listview(lv, theme_);
    }

    const wchar_t* btn_theme   = dark ? L"DarkMode_Explorer" : L"Explorer";
    const wchar_t* cfd_theme   = dark ? L"DarkMode_CFD" : L"Explorer";

    for (HWND b : { btn_scan_, btn_refresh_, btn_export_, btn_elevate_,
                    btn_cleanup_sel_all_, btn_cleanup_clear_, btn_cleanup_run_,
                    btn_dup_scan_, btn_dup_auto_, btn_dup_del_,
                    btn_tm_up_, btn_tm_root_, btn_tm_clear_ext_, btn_tm_toggle_ }) {
        if (!b) continue;
        SetWindowTheme(b, btn_theme, nullptr);
        SendMessageW(b, WM_SETFONT, reinterpret_cast<WPARAM>(theme_.font_ui), TRUE);
    }

    for (HWND cb : { combo_target_, combo_file_min_, combo_cleanup_cat_, combo_dup_min_, combo_dup_keep_ }) {
        if (!cb) continue;
        SetWindowTheme(cb, cfd_theme, nullptr);
        SendMessageW(cb, WM_SETFONT, reinterpret_cast<WPARAM>(theme_.font_ui), TRUE);
    }

    for (HWND ed : { edit_file_filter_, edit_ext_filter_ }) {
        if (!ed) continue;
        SetWindowTheme(ed, cfd_theme, nullptr);
        SendMessageW(ed, WM_SETFONT, reinterpret_cast<WPARAM>(theme_.font_ui), TRUE);
    }

    for (HWND lbl : { lbl_file_count_, lbl_cleanup_summary_, lbl_dup_status_ }) {
        if (!lbl) continue;
        SendMessageW(lbl, WM_SETFONT, reinterpret_cast<WPARAM>(theme_.font_ui), TRUE);
    }

    if (tab_mode_) {
        SendMessageW(tab_mode_, WM_SETFONT, reinterpret_cast<WPARAM>(theme_.font_ui), TRUE);
        TabCtrl_SetPadding(tab_mode_, scale_dpi(14, theme_.dpi), scale_dpi(5, theme_.dpi));
    }

    treemap_.set_theme(&theme_);
    layout();
    InvalidateRect(hwnd_, nullptr, TRUE);
    for (HWND lv : { lv_tree_, lv_files_, lv_cleanup_, lv_dups_, lv_ext_ }) {
        if (lv) InvalidateRect(lv, nullptr, TRUE);
    }
    if (tab_mode_) InvalidateRect(tab_mode_, nullptr, TRUE);
}

void DiskAnalyzerWindow::rescale_columns(int old_dpi, int new_dpi) {
    if (old_dpi <= 0 || new_dpi <= 0 || old_dpi == new_dpi) return;
    auto scale_lv = [&](HWND lv, int col_count) {
        if (!lv) return;
        for (int c = 0; c < col_count; ++c) {
            const int w = ListView_GetColumnWidth(lv, c);
            if (w > 0) {
                ListView_SetColumnWidth(lv, c, std::max(24, MulDiv(w, new_dpi, old_dpi)));
            }
        }
    };
    scale_lv(lv_tree_, 7);
    scale_lv(lv_files_, 6);
    scale_lv(lv_cleanup_, 6);
    scale_lv(lv_dups_, 6);
    scale_lv(lv_ext_, 4);
}

void DiskAnalyzerWindow::layout() {
    if (!hwnd_ || !lv_tree_) return;

    RECT client{};
    GetClientRect(hwnd_, &client);
    const int W = client.right - client.left;
    const int H = client.bottom - client.top;
    if (W <= 0 || H <= 0) return;

    const int dpi     = theme_.dpi;
    const int pad     = scale_dpi(8, dpi);
    const int gap     = scale_dpi(6, dpi);
    const int bar_h   = scale_dpi(30, dpi);
    const int cap_h   = scale_dpi(24, dpi);
    const int status_h = scale_dpi(24, dpi);
    const int split_sz = scale_dpi(6, dpi);
    const int sub_h   = scale_dpi(28, dpi);
    const int tm_bar_h = scale_dpi(28, dpi);

    // Row 1: Top toolbar (right-to-left)
    int rx = W - pad;
    if (btn_elevate_) {
        const int ew = scale_dpi(134, dpi);
        rx -= ew;
        MoveWindow(btn_elevate_, rx, pad, ew, bar_h, TRUE);
        rx -= gap;
    }
    {
        const int w_exp = scale_dpi(84, dpi);
        rx -= w_exp;
        MoveWindow(btn_export_, rx, pad, w_exp, bar_h, TRUE);
        rx -= gap;

        const int w_ref = scale_dpi(84, dpi);
        rx -= w_ref;
        MoveWindow(btn_refresh_, rx, pad, w_ref, bar_h, TRUE);
        rx -= gap;

        const int w_scan = scale_dpi(76, dpi);
        rx -= w_scan;
        MoveWindow(btn_scan_, rx, pad, w_scan, bar_h, TRUE);
        rx -= gap;
    }
    const int combo_w = std::max(scale_dpi(160, dpi), rx - pad);
    MoveWindow(combo_target_, pad, pad, combo_w, scale_dpi(260, dpi), TRUE);
    sync_combo_height(combo_target_, bar_h, dpi);

    // Row 2: Capacity bar
    const int cap_y = pad + bar_h + scale_dpi(6, dpi);
    cap_bar_rc_ = { pad, cap_y, std::max(pad + 1, W - pad), cap_y + cap_h };

    // Bottom status bar
    status_rc_ = { 0, std::max(0, H - status_h), W, H };

    // Workspace vertical split
    const int work_top    = cap_bar_rc_.bottom + scale_dpi(6, dpi);
    const int work_bottom = std::max<int>(work_top + scale_dpi(120, dpi), status_rc_.top - scale_dpi(2, dpi));
    const int work_h      = work_bottom - work_top;

    int upper_bottom = work_bottom;
    int tm_top       = work_bottom;

    if (treemap_visible_) {
        const int min_bottom = tm_bar_h + scale_dpi(70, dpi);
        const int min_upper  = scale_dpi(140, dpi);
        int bottom_h = static_cast<int>(std::lround(static_cast<double>(work_h) * treemap_split_ratio_));
        bottom_h = std::clamp(bottom_h, min_bottom, std::max(min_bottom, work_h - min_upper - split_sz));
        tm_top       = work_bottom - bottom_h;
        upper_bottom = tm_top - split_sz;
        h_splitter_rc_ = { pad, upper_bottom, std::max(pad + 1, W - pad), tm_top };
    } else {
        tm_top       = work_bottom - tm_bar_h - scale_dpi(4, dpi);
        upper_bottom = tm_top - scale_dpi(4, dpi);
        h_splitter_rc_ = { 0, 0, 0, 0 };
    }

    // Horizontal split inside upper area (Left tab views vs Right Extension panel)
    const int inner_w = std::max(200, W - pad * 2);
    const int min_ext = scale_dpi(190, dpi);
    const int min_left = scale_dpi(340, dpi);
    int right_w = static_cast<int>(std::lround(static_cast<double>(W) * ext_split_ratio_));
    right_w = std::clamp(right_w, min_ext, std::max(min_ext, inner_w - min_left - split_sz));
    const int left_w = std::max(120, inner_w - right_w - split_sz);

    const int left_x  = pad;
    const int right_x = left_x + left_w + split_sz;
    const int upper_h = std::max(60, upper_bottom - work_top);
    v_splitter_rc_ = { left_x + left_w, work_top, right_x, upper_bottom };

    // Right extension panel
    const int hdr_h = scale_dpi(26, dpi);
    ext_hdr_rc_ = { right_x, work_top, right_x + right_w, work_top + hdr_h };
    MoveWindow(lv_ext_, right_x, work_top + hdr_h, right_w, std::max(20, upper_h - hdr_h), TRUE);

    // Left mode tab strip + tab pages
    int tab_h = scale_dpi(28, dpi);
    if (tab_mode_) {
        MoveWindow(tab_mode_, left_x, work_top, left_w, tab_h, TRUE);
        RECT item_rc{};
        if (TabCtrl_GetItemRect(tab_mode_, 0, &item_rc)) {
            tab_h = std::max(scale_dpi(26, dpi), static_cast<int>(item_rc.bottom - item_rc.top) + scale_dpi(4, dpi));
            MoveWindow(tab_mode_, left_x, work_top, left_w, tab_h, TRUE);
        }
    }

    const int body_y = work_top + tab_h + scale_dpi(4, dpi);
    const int body_h = std::max(40, upper_bottom - body_y);

    // Tab 0: Tree-List
    MoveWindow(lv_tree_, left_x, body_y, left_w, body_h, TRUE);

    // Tab 1: File View
    {
        const int sub_y = body_y;
        int fx = left_x;
        const int w_name = std::min(scale_dpi(220, dpi), std::max(scale_dpi(100, dpi), left_w / 3));
        const int w_ext  = scale_dpi(110, dpi);
        const int w_min  = scale_dpi(104, dpi);
        MoveWindow(edit_file_filter_, fx, sub_y, w_name, sub_h, TRUE);
        fx += w_name + gap;
        MoveWindow(edit_ext_filter_, fx, sub_y, w_ext, sub_h, TRUE);
        fx += w_ext + gap;
        MoveWindow(combo_file_min_, fx, sub_y, w_min, scale_dpi(180, dpi), TRUE);
        sync_combo_height(combo_file_min_, sub_h, dpi);
        fx += w_min + gap;
        const int w_lbl = std::max(40, left_x + left_w - fx);
        MoveWindow(lbl_file_count_, fx, sub_y, w_lbl, sub_h, TRUE);

        const int lv_y = sub_y + sub_h + scale_dpi(4, dpi);
        MoveWindow(lv_files_, left_x, lv_y, left_w, std::max(20, upper_bottom - lv_y), TRUE);
    }

    // Tab 2: Cleanup Advisor
    {
        const int sub_y = body_y;
        int cx = left_x;
        const int w_cat  = scale_dpi(172, dpi);
        const int w_all  = scale_dpi(74, dpi);
        const int w_none = scale_dpi(74, dpi);
        const int w_run  = scale_dpi(134, dpi);
        MoveWindow(combo_cleanup_cat_, cx, sub_y, w_cat, scale_dpi(180, dpi), TRUE);
        sync_combo_height(combo_cleanup_cat_, sub_h, dpi);
        cx += w_cat + gap;
        MoveWindow(btn_cleanup_sel_all_, cx, sub_y, w_all, sub_h, TRUE);
        cx += w_all + gap;
        MoveWindow(btn_cleanup_clear_, cx, sub_y, w_none, sub_h, TRUE);
        cx += w_none + gap;
        MoveWindow(btn_cleanup_run_, cx, sub_y, w_run, sub_h, TRUE);
        cx += w_run + gap;
        const int w_lbl = std::max(40, left_x + left_w - cx);
        MoveWindow(lbl_cleanup_summary_, cx, sub_y, w_lbl, sub_h, TRUE);

        const int lv_y = sub_y + sub_h + scale_dpi(4, dpi);
        MoveWindow(lv_cleanup_, left_x, lv_y, left_w, std::max(20, upper_bottom - lv_y), TRUE);
    }

    // Tab 3: Duplicate Finder
    {
        const int sub_y = body_y;
        int dx = left_x;
        const int w_min  = scale_dpi(88, dpi);
        const int w_scan = scale_dpi(80, dpi);
        const int w_keep = scale_dpi(124, dpi);
        const int w_auto = scale_dpi(98, dpi);
        const int w_del  = scale_dpi(112, dpi);
        MoveWindow(combo_dup_min_, dx, sub_y, w_min, scale_dpi(180, dpi), TRUE);
        sync_combo_height(combo_dup_min_, sub_h, dpi);
        dx += w_min + gap;
        MoveWindow(btn_dup_scan_, dx, sub_y, w_scan, sub_h, TRUE);
        dx += w_scan + gap;
        MoveWindow(combo_dup_keep_, dx, sub_y, w_keep, scale_dpi(180, dpi), TRUE);
        sync_combo_height(combo_dup_keep_, sub_h, dpi);
        dx += w_keep + gap;
        MoveWindow(btn_dup_auto_, dx, sub_y, w_auto, sub_h, TRUE);
        dx += w_auto + gap;
        MoveWindow(btn_dup_del_, dx, sub_y, w_del, sub_h, TRUE);
        dx += w_del + gap;
        const int w_lbl = std::max(40, left_x + left_w - dx);
        MoveWindow(lbl_dup_status_, dx, sub_y, w_lbl, sub_h, TRUE);

        const int lv_y = sub_y + sub_h + scale_dpi(4, dpi);
        MoveWindow(lv_dups_, left_x, lv_y, left_w, std::max(20, upper_bottom - lv_y), TRUE);
    }

    // Bottom Treemap toolbar & TreemapControl
    {
        const int by = tm_top + scale_dpi(2, dpi);
        int bx = pad;
        const int w_up    = scale_dpi(70, dpi);
        const int w_root  = scale_dpi(66, dpi);
        const int w_clr   = scale_dpi(76, dpi);
        const int w_tog   = scale_dpi(82, dpi);

        MoveWindow(btn_tm_up_, bx, by, w_up, tm_bar_h, TRUE);
        bx += w_up + gap;
        MoveWindow(btn_tm_root_, bx, by, w_root, tm_bar_h, TRUE);
        bx += w_root + gap;
        MoveWindow(btn_tm_clear_ext_, bx, by, w_clr, tm_bar_h, TRUE);
        bx += w_clr + gap;

        const int tog_x = W - pad - w_tog;
        MoveWindow(btn_tm_toggle_, tog_x, by, w_tog, tm_bar_h, TRUE);

        tm_breadcrumb_rc_ = { bx, by, std::max(bx + 1, tog_x - gap), by + tm_bar_h };

        if (treemap_.hwnd()) {
            if (treemap_visible_) {
                const int map_y = by + tm_bar_h + scale_dpi(4, dpi);
                const int map_h = std::max(20, work_bottom - map_y);
                MoveWindow(treemap_.hwnd(), pad, map_y, std::max(40, W - pad * 2), map_h, TRUE);
                ShowWindow(treemap_.hwnd(), SW_SHOW);
            } else {
                ShowWindow(treemap_.hwnd(), SW_HIDE);
            }
        }
    }
}

void DiskAnalyzerWindow::switch_tab(int tab_idx) {
    active_tab_ = std::clamp(tab_idx, 0, 3);
    if (tab_mode_ && TabCtrl_GetCurSel(tab_mode_) != active_tab_) {
        TabCtrl_SetCurSel(tab_mode_, active_tab_);
    }

    auto set_vis = [](HWND w, bool show) {
        if (w) ShowWindow(w, show ? SW_SHOW : SW_HIDE);
    };

    set_vis(lv_tree_, active_tab_ == 0);

    for (HWND w : { edit_file_filter_, edit_ext_filter_, combo_file_min_, lbl_file_count_, lv_files_ }) {
        set_vis(w, active_tab_ == 1);
    }

    for (HWND w : { combo_cleanup_cat_, btn_cleanup_sel_all_, btn_cleanup_clear_,
                    btn_cleanup_run_, lbl_cleanup_summary_, lv_cleanup_ }) {
        set_vis(w, active_tab_ == 2);
    }

    for (HWND w : { combo_dup_min_, btn_dup_scan_, combo_dup_keep_,
                    btn_dup_auto_, btn_dup_del_, lbl_dup_status_, lv_dups_ }) {
        set_vis(w, active_tab_ == 3);
    }

    layout();
    if (tab_mode_) InvalidateRect(tab_mode_, nullptr, FALSE);
}

void DiskAnalyzerWindow::paint(HDC hdc) {
    RECT rc{};
    GetClientRect(hwnd_, &rc);
    const int cw = rc.right - rc.left;
    const int ch = rc.bottom - rc.top;
    if (cw <= 0 || ch <= 0) return;

    HDC mem_dc = CreateCompatibleDC(hdc);
    HBITMAP mem_bmp = CreateCompatibleBitmap(hdc, cw, ch);
    HGDIOBJ old_bmp = SelectObject(mem_dc, mem_bmp);

    FillRect(mem_dc, &rc, theme_.br_surface);
    paint_capacity_bar(mem_dc);
    paint_ext_header(mem_dc);
    paint_splitters(mem_dc);
    paint_breadcrumb(mem_dc);
    paint_status_bar(mem_dc);

    BitBlt(hdc, 0, 0, cw, ch, mem_dc, 0, 0, SRCCOPY);
    SelectObject(mem_dc, old_bmp);
    DeleteObject(mem_bmp);
    DeleteDC(mem_dc);
}

void DiskAnalyzerWindow::paint_capacity_bar(HDC hdc) {
    const RECT& rc = cap_bar_rc_;
    if (rc.right <= rc.left || rc.bottom <= rc.top) return;

    const int dpi = theme_.dpi;
    fill_solid_rect(hdc, rc, theme_.bg);

    double fill_ratio = 0.0;
    COLORREF accent_col = theme_.accent;
    std::wstring text;

    if (scanning_.load()) {
        const u64 scanned = scan_progress_scanned_.load(std::memory_order_relaxed);
        const u64 est     = scan_progress_estimated_.load(std::memory_order_relaxed);
        const wchar_t drv = scan_progress_drive_.load(std::memory_order_relaxed);

        wchar_t cnt_buf[32];
        format_u32_grouped(static_cast<u32>(std::min<u64>(scanned, 0xFFFFFFFFULL)), cnt_buf, _countof(cnt_buf));

        if (drv != 0) {
            text = L"正在扫描 " + std::wstring(1, drv) + L":\\ ... 已发现 " + cnt_buf + L" 项";
        } else {
            text = L"正在扫描目录 ... 已发现 " + std::wstring(cnt_buf) + L" 项";
        }
        if (is_process_elevated() && selected_target_idx_ >= 0 &&
            static_cast<size_t>(selected_target_idx_) < targets_.size() &&
            targets_[static_cast<size_t>(selected_target_idx_)].is_whole_volume &&
            targets_[static_cast<size_t>(selected_target_idx_)].is_ntfs) {
            text += L" · Raw $MFT 极速解析中";
        }

        if (est > 0) {
            fill_ratio = std::clamp(static_cast<double>(scanned) / static_cast<double>(est), 0.03, 0.96);
        } else {
            // Smooth oscillating marquee band
            const int bw = rc.right - rc.left;
            const int pulse_w = std::max(scale_dpi(60, dpi), bw / 4);
            const int travel  = std::max(1, bw - pulse_w);
            const int pos     = (scan_anim_step_ * scale_dpi(14, dpi)) % (travel * 2);
            const int px      = (pos <= travel) ? pos : (travel * 2 - pos);
            RECT pulse_rc{ rc.left + px, rc.top + 1, rc.left + px + pulse_w, rc.bottom - 1 };
            fill_solid_rect(hdc, pulse_rc, blend_color(theme_.accent, theme_.bg, 85));
            RECT strip_rc{ pulse_rc.left, std::max(rc.top + 1, rc.bottom - scale_dpi(3, dpi) - 1),
                           pulse_rc.right, rc.bottom - 1 };
            fill_solid_rect(hdc, strip_rc, theme_.accent);
        }
    } else if (tree_) {
        const VolumeSpaceInfo& sp = tree_->space();
        const DiskNode& root_n = tree_->node(tree_->root_id());
        std::string root_path;
        tree_->get_full_path(tree_->root_id(), root_path);
        const std::wstring wroot = utf8_to_utf16(root_path);

        if (sp.is_whole_volume && sp.total_bytes > 0) {
            fill_ratio = std::clamp(static_cast<double>(sp.used_bytes) / static_cast<double>(sp.total_bytes), 0.0, 1.0);
            if (fill_ratio > 0.90) {
                accent_col = theme_.dark ? RGB(235, 87, 87) : RGB(214, 52, 52);
            } else if (fill_ratio > 0.75) {
                accent_col = theme_.dark ? RGB(235, 168, 52) : RGB(214, 122, 16);
            }
            wchar_t line[512];
            swprintf_s(line, L"%s  已用 %s / 总计 %s (%.1f%%) · 剩余 %s",
                       wroot.c_str(),
                       format_size_wstr(sp.used_bytes).c_str(),
                       format_size_wstr(sp.total_bytes).c_str(),
                       fill_ratio * 100.0,
                       format_size_wstr(sp.free_bytes).c_str());
            text = line;
        } else {
            fill_ratio = (sp.total_bytes > 0)
                ? std::clamp(static_cast<double>(root_n.allocated_size) / static_cast<double>(sp.total_bytes), 0.0, 1.0)
                : 0.0;
            wchar_t line[512];
            swprintf_s(line, L"%s  目录占用 %s (逻辑 %s)",
                       wroot.c_str(),
                       format_size_wstr(root_n.allocated_size).c_str(),
                       format_size_wstr(root_n.logical_size).c_str());
            text = line;
        }

        wchar_t time_buf[64];
        const double sec = tree_->scan_ms() / 1000.0;
        if (tree_->used_raw_mft()) {
            swprintf_s(time_buf, L" · Raw $MFT %.2fs", sec);
            text += time_buf;
        } else {
            swprintf_s(time_buf, L" · 多线程目录扫描 %.2fs", sec);
            text += time_buf;
            if (tree_->access_denied_dirs() > 0) {
                text += L" · 已跳过 " + std::to_wstring(tree_->access_denied_dirs()) + L" 个无权限目录";
            }
            if (!is_process_elevated() && tree_->volume().is_ntfs && sp.is_whole_volume) {
                text += L" · 提示: 管理员模式可开启 Raw $MFT 极速扫描";
            }
        }
    } else if (selected_target_idx_ >= 0 && static_cast<size_t>(selected_target_idx_) < targets_.size()) {
        const DiskScanTarget& t = targets_[static_cast<size_t>(selected_target_idx_)];
        if (t.is_whole_volume && t.space.total_bytes > 0) {
            fill_ratio = std::clamp(static_cast<double>(t.space.used_bytes) / static_cast<double>(t.space.total_bytes), 0.0, 1.0);
            if (fill_ratio > 0.90) {
                accent_col = theme_.dark ? RGB(235, 87, 87) : RGB(214, 52, 52);
            } else if (fill_ratio > 0.75) {
                accent_col = theme_.dark ? RGB(235, 168, 52) : RGB(214, 122, 16);
            }
            wchar_t line[384];
            swprintf_s(line, L"%s  已用 %s / 总计 %s (%.1f%%) · 剩余 %s",
                       utf8_to_utf16(t.root_path).c_str(),
                       format_size_wstr(t.space.used_bytes).c_str(),
                       format_size_wstr(t.space.total_bytes).c_str(),
                       fill_ratio * 100.0,
                       format_size_wstr(t.space.free_bytes).c_str());
            text = line;
            if (!is_process_elevated() && t.is_ntfs) {
                text += L" · 提示: 管理员模式可开启 Raw $MFT 极速扫描";
            }
        } else {
            text = utf8_to_utf16(t.display_label) + L" · 点击“扫描”开始分析磁盘空间";
        }
    } else {
        text = L"请选择目标盘符或文件夹并点击“扫描”";
    }

    if (fill_ratio > 0.0) {
        const int avail_w = std::max<int>(0, static_cast<int>(rc.right - rc.left) - 2);
        const int fill_w  = std::max<int>(2, static_cast<int>(std::lround(static_cast<double>(avail_w) * fill_ratio)));
        RECT fill_rc{ rc.left + 1, rc.top + 1, std::min<LONG>(rc.right - 1, rc.left + 1 + fill_w), rc.bottom - 1 };
        fill_solid_rect(hdc, fill_rc, blend_color(accent_col, theme_.bg, 76));

        const int strip_h = scale_dpi(3, dpi);
        RECT strip_rc{ fill_rc.left, std::max<LONG>(fill_rc.top, fill_rc.bottom - strip_h), fill_rc.right, fill_rc.bottom };
        fill_solid_rect(hdc, strip_rc, accent_col);
    }

    FrameRect(hdc, &rc, br_border_);

    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, theme_.fg);
    HGDIOBJ old_font = SelectObject(hdc, theme_.font_ui);
    RECT text_rc{ rc.left + scale_dpi(10, dpi), rc.top, rc.right - scale_dpi(10, dpi), rc.bottom };
    DrawTextW(hdc, text.c_str(), -1, &text_rc,
              DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
    SelectObject(hdc, old_font);
}

void DiskAnalyzerWindow::paint_ext_header(HDC hdc) {
    const RECT& rc = ext_hdr_rc_;
    if (rc.right <= rc.left || rc.bottom <= rc.top) return;

    fill_solid_rect(hdc, rc, theme_.chrome);
    RECT bot_line{ rc.left, rc.bottom - 1, rc.right, rc.bottom };
    fill_solid_rect(hdc, bot_line, theme_.border);

    std::wstring title = L"扩展名统计";
    if (tree_) {
        title += L" (" + std::to_wstring(tree_->ext_stats().size()) + L")";
        if (active_ext_filter_ != TreemapControl::kNoExtHighlight) {
            const std::string_view ext = tree_->ext_name(active_ext_filter_);
            title += L" · 高亮: ";
            title += ext.empty() ? L"(无扩展名)" : (L"." + utf8_to_utf16(ext));
        }
    }

    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, (active_ext_filter_ != TreemapControl::kNoExtHighlight) ? theme_.accent : theme_.fg);
    HGDIOBJ old_font = SelectObject(hdc, theme_.font_ui_bold);
    RECT trc{ rc.left + scale_dpi(8, theme_.dpi), rc.top, rc.right - scale_dpi(8, theme_.dpi), rc.bottom };
    DrawTextW(hdc, title.c_str(), -1, &trc,
              DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
    SelectObject(hdc, old_font);
}

void DiskAnalyzerWindow::paint_splitters(HDC hdc) {
    const int dpi = theme_.dpi;
    const COLORREF dot_col = theme_.muted;

    if (v_splitter_rc_.right > v_splitter_rc_.left && v_splitter_rc_.bottom > v_splitter_rc_.top) {
        fill_solid_rect(hdc, v_splitter_rc_, dragging_v_ ? blend_color(theme_.accent, theme_.surface, 80) : theme_.surface);
        const int cx = (v_splitter_rc_.left + v_splitter_rc_.right) / 2;
        const int cy = (v_splitter_rc_.top + v_splitter_rc_.bottom) / 2;
        const int r  = std::max(1, scale_dpi(1, dpi));
        const int sp = scale_dpi(5, dpi);
        for (int k = -2; k <= 2; ++k) {
            RECT d{ cx - r, cy + k * sp - r, cx + r + 1, cy + k * sp + r + 1 };
            fill_solid_rect(hdc, d, dot_col);
        }
    }

    if (treemap_visible_ && h_splitter_rc_.right > h_splitter_rc_.left && h_splitter_rc_.bottom > h_splitter_rc_.top) {
        fill_solid_rect(hdc, h_splitter_rc_, dragging_h_ ? blend_color(theme_.accent, theme_.surface, 80) : theme_.surface);
        const int cx = (h_splitter_rc_.left + h_splitter_rc_.right) / 2;
        const int cy = (h_splitter_rc_.top + h_splitter_rc_.bottom) / 2;
        const int r  = std::max(1, scale_dpi(1, dpi));
        const int sp = scale_dpi(5, dpi);
        for (int k = -2; k <= 2; ++k) {
            RECT d{ cx + k * sp - r, cy - r, cx + k * sp + r + 1, cy + r + 1 };
            fill_solid_rect(hdc, d, dot_col);
        }
    }
}

void DiskAnalyzerWindow::paint_breadcrumb(HDC hdc) {
    const RECT& rc = tm_breadcrumb_rc_;
    if (rc.right <= rc.left || rc.bottom <= rc.top) return;

    std::wstring crumb;
    if (tree_ && drill_root_ < tree_->node_count() && tree_->is_alive(drill_root_)) {
        std::vector<u32> chain;
        u32 cur = drill_root_;
        u32 guard = 0;
        while (cur != kInvalidId && cur < tree_->node_count() && guard < 256u) {
            chain.push_back(cur);
            if (cur == tree_->root_id()) break;
            cur = tree_->node(cur).parent;
            ++guard;
        }
        for (size_t i = chain.size(); i-- > 0;) {
            if (!crumb.empty()) crumb += L" > ";
            std::wstring seg = utf8_to_utf16(tree_->name(chain[i]));
            if (i == chain.size() - 1 && seg.size() == 2 && seg[1] == L':') {
                seg.push_back(L'\\');
            }
            crumb += seg;
        }
        const DiskNode& dn = tree_->node(drill_root_);
        const u64 sz = (dn.allocated_size > 0) ? dn.allocated_size : dn.logical_size;
        crumb += L"   (" + format_size_wstr(sz) + L")";
    } else {
        crumb = L"树图路径: 未扫描";
    }

    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, tree_ ? theme_.fg : theme_.muted);
    HGDIOBJ old_font = SelectObject(hdc, theme_.font_ui);
    RECT trc{ rc.left + scale_dpi(4, theme_.dpi), rc.top, rc.right - scale_dpi(4, theme_.dpi), rc.bottom };
    DrawTextW(hdc, crumb.c_str(), -1, &trc,
              DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_PATH_ELLIPSIS | DT_NOPREFIX);
    SelectObject(hdc, old_font);
}

void DiskAnalyzerWindow::paint_status_bar(HDC hdc) {
    const RECT& rc = status_rc_;
    if (rc.right <= rc.left || rc.bottom <= rc.top) return;

    const int dpi = theme_.dpi;
    fill_solid_rect(hdc, rc, theme_.chrome);
    RECT top_line{ rc.left, rc.top, rc.right, rc.top + 1 };
    fill_solid_rect(hdc, top_line, theme_.border);

    std::wstring right_info;
    if (tree_) {
        wchar_t cnt_buf[32];
        format_u32_grouped(tree_->node_count(), cnt_buf, _countof(cnt_buf));
        right_info = L"对象: " + std::wstring(cnt_buf) + L" · ";
    }
    right_info += L"RAM: " + utf8_to_utf16(format_size_bytes(get_process_memory_bytes()));

    SetBkMode(hdc, TRANSPARENT);
    HGDIOBJ old_font = SelectObject(hdc, theme_.font_ui);

    const int pad_x = scale_dpi(10, dpi);
    RECT right_measure{ 0, 0, 1000, 30 };
    DrawTextW(hdc, right_info.c_str(), -1, &right_measure, DT_CALCRECT | DT_SINGLELINE | DT_NOPREFIX);
    const int right_w = static_cast<int>(right_measure.right - right_measure.left) + scale_dpi(12, dpi);

    RECT left_rc{ rc.left + pad_x, rc.top + 1, std::max(rc.left + pad_x + 1, rc.right - right_w - pad_x), rc.bottom };
    SetTextColor(hdc, theme_.fg);
    DrawTextW(hdc, status_text_.c_str(), -1, &left_rc,
              DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);

    RECT right_rc{ std::max(rc.left, rc.right - right_w - pad_x), rc.top + 1, rc.right - pad_x, rc.bottom };
    SetTextColor(hdc, theme_.muted);
    DrawTextW(hdc, right_info.c_str(), -1, &right_rc,
              DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

    SelectObject(hdc, old_font);
}

void DiskAnalyzerWindow::refresh_targets(bool preserve_selection) {
    std::string prev_root;
    bool was_custom = false;
    DiskScanTarget custom_copy;
    if (preserve_selection && selected_target_idx_ >= 0 &&
        static_cast<size_t>(selected_target_idx_) < targets_.size()) {
        prev_root = targets_[static_cast<size_t>(selected_target_idx_)].root_path;
    }
    if (targets_.size() > base_volume_count_) {
        was_custom = true;
        custom_copy = targets_.back();
    }

    targets_ = DiskScanner::enumerate_targets();
    base_volume_count_ = targets_.size();
    if (was_custom && !custom_copy.root_path.empty()) {
        targets_.push_back(std::move(custom_copy));
    }

    int next_sel = 0;
    if (!prev_root.empty()) {
        for (size_t i = 0; i < targets_.size(); ++i) {
            if (_stricmp(targets_[i].root_path.c_str(), prev_root.c_str()) == 0) {
                next_sel = static_cast<int>(i);
                break;
            }
        }
    }
    selected_target_idx_ = targets_.empty() ? -1 : next_sel;
    populate_target_combo();
    InvalidateRect(hwnd_, &cap_bar_rc_, FALSE);
}

void DiskAnalyzerWindow::populate_target_combo() {
    if (!combo_target_) return;
    SendMessageW(combo_target_, CB_RESETCONTENT, 0, 0);

    for (const auto& t : targets_) {
        std::wstring label = utf8_to_utf16(t.display_label);
        if (t.space.total_bytes > 0) {
            label += L" — " + format_size_wstr(t.space.used_bytes) + L" / " + format_size_wstr(t.space.total_bytes);
        }
        SendMessageW(combo_target_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str()));
    }
    SendMessageW(combo_target_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"浏览选择任意文件夹..."));

    if (selected_target_idx_ >= 0 && static_cast<size_t>(selected_target_idx_) < targets_.size()) {
        SendMessageW(combo_target_, CB_SETCURSEL, static_cast<WPARAM>(selected_target_idx_), 0);
    } else if (!targets_.empty()) {
        selected_target_idx_ = 0;
        SendMessageW(combo_target_, CB_SETCURSEL, 0, 0);
    }
}

void DiskAnalyzerWindow::on_target_combo_changed() {
    if (!combo_target_) return;
    const int sel = static_cast<int>(SendMessageW(combo_target_, CB_GETCURSEL, 0, 0));
    if (sel == static_cast<int>(targets_.size())) {
        std::wstring folder;
        bool picked = false;
        {
            ModalScope modal(*this);
            picked = shell::pick_folder_dialog(hwnd_, folder);
        }
        if (closing_.load(std::memory_order_relaxed) || !hwnd_) return;

        if (picked) {
            DiskScanTarget custom = DiskScanner::make_folder_target(utf16_to_utf8(folder));
            if (!custom.root_path.empty()) {
                int matched = -1;
                if (custom.is_whole_volume) {
                    for (size_t i = 0; i < base_volume_count_; ++i) {
                        if (_stricmp(targets_[i].root_path.c_str(), custom.root_path.c_str()) == 0) {
                            matched = static_cast<int>(i);
                            break;
                        }
                    }
                }
                if (matched >= 0) {
                    selected_target_idx_ = matched;
                } else {
                    if (targets_.size() > base_volume_count_) {
                        targets_.back() = std::move(custom);
                    } else {
                        targets_.push_back(std::move(custom));
                    }
                    selected_target_idx_ = static_cast<int>(targets_.size() - 1);
                }
                populate_target_combo();
                InvalidateRect(hwnd_, &cap_bar_rc_, FALSE);
                start_scan();
                return;
            }
        }
        // User cancelled or invalid folder: restore previous selection
        if (selected_target_idx_ >= 0 && static_cast<size_t>(selected_target_idx_) < targets_.size()) {
            SendMessageW(combo_target_, CB_SETCURSEL, static_cast<WPARAM>(selected_target_idx_), 0);
        }
        return;
    }

    if (sel >= 0 && static_cast<size_t>(sel) < targets_.size()) {
        selected_target_idx_ = sel;
        InvalidateRect(hwnd_, &cap_bar_rc_, FALSE);
    }
}

void DiskAnalyzerWindow::start_scan() {
    if (scanning_.load()) {
        cancel_scan();
        return;
    }
    if (modal_depth_ > 0) {
        return;
    }
    if (selected_target_idx_ < 0 || static_cast<size_t>(selected_target_idx_) >= targets_.size()) {
        return;
    }

    if (dup_running_.load(std::memory_order_acquire) || dup_thread_.joinable()) {
        cancel_and_join_dup_worker();
    }

    if (scan_thread_.joinable()) scan_thread_.join();

    const DiskScanTarget target = targets_[static_cast<size_t>(selected_target_idx_)];
    const u64 gen = scan_gen_.fetch_add(1, std::memory_order_acq_rel) + 1;
    has_deferred_scan_done_ = false;
    const HWND notify_hwnd = hwnd_;

    scan_cancel_.store(false);
    scanning_.store(true);
    scan_progress_scanned_.store(0, std::memory_order_relaxed);
    scan_progress_estimated_.store(0, std::memory_order_relaxed);
    scan_progress_drive_.store(target.drive_letter, std::memory_order_relaxed);
    scan_anim_step_ = 0;

    SetWindowTextW(btn_scan_, L"停止");
    EnableWindow(combo_target_, FALSE);
    EnableWindow(btn_refresh_, FALSE);
    set_status_message(L"正在扫描 " + utf8_to_utf16(target.display_label) + L" ...");
    SetTimer(hwnd_, kTimerScanAnim, 50, nullptr);
    InvalidateRect(hwnd_, &cap_bar_rc_, FALSE);

    scan_thread_ = std::thread([this, target, gen, notify_hwnd]() {
        const i64 init_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        std::atomic<i64> last_post_ms{ init_ms };

        auto prog_cb = [this, notify_hwnd, &last_post_ms](const ScanProgress& sp) {
            scan_progress_scanned_.store(sp.records_scanned, std::memory_order_relaxed);
            scan_progress_estimated_.store(sp.records_estimated, std::memory_order_relaxed);
            scan_progress_drive_.store(sp.drive_letter, std::memory_order_relaxed);
            if (closing_.load(std::memory_order_relaxed)) return;

            if (try_advance_throttle(last_post_ms, 50)) {
                if (notify_hwnd && IsWindow(notify_hwnd)) {
                    PostMessageW(notify_hwnd, WM_DA_SCAN_PROGRESS, 0, 0);
                }
            }
        };

        DiskScanResult res = DiskScanner::scan(target, prog_cb, &scan_cancel_);
        {
            std::lock_guard<std::mutex> lk(scan_res_mtx_);
            pending_scan_result_ = std::move(res);
            pending_scan_gen_ = gen;
        }
        if (!closing_.load(std::memory_order_relaxed) && notify_hwnd && IsWindow(notify_hwnd)) {
            PostMessageW(notify_hwnd, WM_DA_SCAN_DONE, 0, static_cast<LPARAM>(gen));
        }
    });
}

void DiskAnalyzerWindow::cancel_scan() {
    if (!scanning_.load()) return;
    scan_cancel_.store(true);
    set_status_message(L"正在停止扫描...");
}

void DiskAnalyzerWindow::on_scan_done(u64 gen) {
    if (gen != scan_gen_.load(std::memory_order_acquire)) {
        return;
    }
    if (modal_depth_ > 0) {
        deferred_scan_done_gen_ = gen;
        has_deferred_scan_done_ = true;
        return;
    }

    if (scan_thread_.joinable()) scan_thread_.join();
    KillTimer(hwnd_, kTimerScanAnim);
    scanning_.store(false);

    SetWindowTextW(btn_scan_, L"扫描");
    EnableWindow(combo_target_, TRUE);
    EnableWindow(btn_refresh_, TRUE);

    DiskScanResult res;
    u64 res_gen = 0;
    {
        std::lock_guard<std::mutex> lk(scan_res_mtx_);
        res_gen = pending_scan_gen_;
        if (res_gen == gen) {
            res = std::move(pending_scan_result_);
        }
    }

    if (res_gen != gen) {
        InvalidateRect(hwnd_, &cap_bar_rc_, FALSE);
        return;
    }

    if (res.cancelled) {
        set_status_message(L"扫描已取消");
        InvalidateRect(hwnd_, &cap_bar_rc_, FALSE);
        return;
    }

    if (!res.success || !res.tree) {
        const std::wstring err = res.error_msg.empty() ? L"扫描失败" : utf8_to_utf16(res.error_msg);
        set_status_message(L"扫描失败: " + err);
        InvalidateRect(hwnd_, &cap_bar_rc_, FALSE);
        {
            ModalScope modal(*this);
            MessageBoxW(hwnd_, err.c_str(), L"磁盘空间分析", MB_ICONWARNING | MB_OK);
        }
        return;
    }

    // Clear Treemap pointers/selection BEFORE replacing tree_ so no old node index ever carries over!
    treemap_.set_selected_node(kInvalidId);
    treemap_.set_data(nullptr, kInvalidId);
    active_ext_filter_ = TreemapControl::kNoExtHighlight;
    treemap_.set_highlight_ext(TreemapControl::kNoExtHighlight);

    tree_rows_.clear();
    expanded_dirs_.clear();
    filtered_files_.clear();
    filtered_files_bytes_ = 0;
    cleanup_report_ = CleanupReport{};
    cleanup_filtered_.clear();
    cleanup_checked_.clear();
    dup_groups_.clear();
    dup_rows_.clear();

    ListView_SetItemCountEx(lv_tree_, 0, 0);
    ListView_SetItemCountEx(lv_files_, 0, 0);
    ListView_SetItemCountEx(lv_cleanup_, 0, 0);
    ListView_SetItemCountEx(lv_dups_, 0, 0);
    ListView_SetItemCountEx(lv_ext_, 0, 0);

    tree_ = std::move(res.tree);
    ++tree_gen_;
    drill_root_ = tree_->root_id();
    expanded_dirs_.insert(drill_root_);

    rebuild_tree_rows();
    apply_file_filters();
    cleanup_report_ = CleanupAdvisor::analyze(*tree_);
    apply_cleanup_filter();
    update_dup_status();

    ListView_SetItemCountEx(lv_ext_, static_cast<int>(tree_->ext_stats().size()), 0);
    InvalidateRect(lv_ext_, nullptr, FALSE);

    treemap_.set_selected_node(kInvalidId);
    treemap_.set_data(tree_.get(), drill_root_);
    update_breadcrumb_buttons();

    wchar_t done_msg[256];
    const DiskNode& rn = tree_->node(tree_->root_id());
    swprintf_s(done_msg, L"扫描完成 (%s) · 共 %u 个对象 · 实际占用 %s · 清理建议 %zu 项",
               tree_->used_raw_mft() ? L"Raw $MFT" : L"多线程目录扫描",
               tree_->node_count(),
               format_size_wstr(rn.allocated_size).c_str(),
               cleanup_report_.items.size());
    set_status_message(done_msg);
    InvalidateRect(hwnd_, nullptr, FALSE);
}

bool DiskAnalyzerWindow::has_alive_children(u32 dir_id) const noexcept {
    if (!tree_ || dir_id >= tree_->node_count()) return false;
    const DiskNode& dn = tree_->node(dir_id);
    if (!dn.is_dir() || dn.child_count == 0) return false;
    for (u32 cid : tree_->children_of(dir_id)) {
        if (tree_->is_alive(cid)) return true;
    }
    return false;
}

void DiskAnalyzerWindow::rebuild_tree_rows() {
    tree_rows_.clear();
    if (!tree_ || !tree_->is_alive(tree_->root_id())) {
        ListView_SetItemCountEx(lv_tree_, 0, LVSICF_NOSCROLL);
        return;
    }

    // Prune any dead/non-dir IDs from expanded_dirs_
    std::erase_if(expanded_dirs_, [this](u32 id) {
        return !tree_->is_alive(id) || !tree_->node(id).is_dir();
    });

    struct Frame {
        u32 node_id;
        u16 depth;
    };
    std::vector<Frame> stack;
    stack.reserve(128);
    stack.push_back(Frame{ tree_->root_id(), 0 });

    while (!stack.empty()) {
        const Frame f = stack.back();
        stack.pop_back();
        if (!tree_->is_alive(f.node_id)) continue;

        const DiskNode& dn = tree_->node(f.node_id);
        const bool is_exp = dn.is_dir() && expanded_dirs_.contains(f.node_id) && has_alive_children(f.node_id);
        tree_rows_.push_back(VisibleRow{ f.node_id, f.depth, is_exp });

        if (is_exp && f.depth < 255) {
            const auto kids = tree_->children_of(f.node_id);
            for (size_t i = kids.size(); i-- > 0;) {
                const u32 cid = kids[i];
                if (tree_->is_alive(cid)) {
                    stack.push_back(Frame{ cid, static_cast<u16>(f.depth + 1) });
                }
            }
        }
    }

    const int cnt = static_cast<int>(std::min<size_t>(tree_rows_.size(), 50000000u));
    ListView_SetItemCountEx(lv_tree_, cnt, LVSICF_NOSCROLL | LVSICF_NOINVALIDATEALL);
    InvalidateRect(lv_tree_, nullptr, FALSE);
}

void DiskAnalyzerWindow::toggle_tree_expand(int row_idx, bool recursive_expand_only) {
    if (!tree_ || row_idx < 0 || static_cast<size_t>(row_idx) >= tree_rows_.size()) return;
    const VisibleRow vr = tree_rows_[static_cast<size_t>(row_idx)];
    if (!tree_->is_alive(vr.node_id) || !has_alive_children(vr.node_id)) return;

    if (vr.expanded && recursive_expand_only) return;
    if (vr.expanded) {
        expanded_dirs_.erase(vr.node_id);
    } else {
        expanded_dirs_.insert(vr.node_id);
    }
    rebuild_tree_rows();

    // Keep the toggled directory row selected & focused cleanly
    for (size_t i = 0; i < tree_rows_.size(); ++i) {
        if (tree_rows_[i].node_id == vr.node_id) {
            suppress_tree_sync_ = true;
            ListView_SetItemState(lv_tree_, -1, 0, LVIS_SELECTED);
            ListView_SetItemState(lv_tree_, static_cast<int>(i),
                                  LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
            suppress_tree_sync_ = false;
            ListView_EnsureVisible(lv_tree_, static_cast<int>(i), FALSE);
            break;
        }
    }
}

void DiskAnalyzerWindow::reveal_and_select_node(u32 node_id) {
    if (!tree_ || !tree_->is_alive(node_id)) return;
    if (active_tab_ != 0) {
        switch_tab(0);
    }

    u32 cur = tree_->node(node_id).parent;
    u32 guard = 0;
    while (cur != kInvalidId && cur < tree_->node_count() && guard < tree_->node_count()) {
        if (tree_->is_alive(cur) && tree_->node(cur).is_dir()) {
            expanded_dirs_.insert(cur);
        }
        if (cur == tree_->root_id()) break;
        cur = tree_->node(cur).parent;
        ++guard;
    }
    expanded_dirs_.insert(tree_->root_id());
    rebuild_tree_rows();

    for (size_t i = 0; i < tree_rows_.size(); ++i) {
        if (tree_rows_[i].node_id == node_id) {
            const int target_row = static_cast<int>(i);
            suppress_tree_sync_ = true;
            ListView_SetItemState(lv_tree_, -1, 0, LVIS_SELECTED);
            ListView_SetItemState(lv_tree_, target_row,
                                  LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
            suppress_tree_sync_ = false;
            ListView_EnsureVisible(lv_tree_, target_row, FALSE);

            tree_->get_full_path(node_id, path_scratch_);
            const DiskNode& dn = tree_->node(node_id);
            const u64 sz = (dn.allocated_size > 0) ? dn.allocated_size : dn.logical_size;
            set_status_message(L"已选中: " + utf8_to_utf16(path_scratch_) + L" (" + format_size_wstr(sz) + L")");
            break;
        }
    }
}

void DiskAnalyzerWindow::drill_treemap_to(u32 dir_id) {
    if (!tree_ || !tree_->is_alive(dir_id) || !tree_->node(dir_id).is_dir()) return;
    drill_root_ = dir_id;
    treemap_.set_data(tree_.get(), drill_root_);
    update_breadcrumb_buttons();
    InvalidateRect(hwnd_, &tm_breadcrumb_rc_, FALSE);
}

void DiskAnalyzerWindow::apply_file_filters() {
    filtered_files_.clear();
    filtered_files_bytes_ = 0;

    if (!tree_) {
        ListView_SetItemCountEx(lv_files_, 0, 0);
        SetWindowTextW(lbl_file_count_, L"0 个文件");
        return;
    }

    const std::string name_q = trim_ascii_lower(get_window_text_utf8(edit_file_filter_));
    const std::string ext_raw = trim_ascii_lower(get_window_text_utf8(edit_ext_filter_));
    const bool filter_no_ext = (ext_raw == "(无扩展名)");
    const std::vector<std::string> ext_tokens = filter_no_ext ? std::vector<std::string>{} : parse_ext_tokens(ext_raw);

    u64 min_bytes = 0;
    const int min_sel = static_cast<int>(SendMessageW(combo_file_min_, CB_GETCURSEL, 0, 0));
    switch (min_sel) {
        case 1: min_bytes = 10ULL * 1048576ULL; break;
        case 2: min_bytes = 100ULL * 1048576ULL; break;
        case 3: min_bytes = 500ULL * 1048576ULL; break;
        case 4: min_bytes = 1024ULL * 1048576ULL; break;
        default: min_bytes = 0; break;
    }

    const auto& all_files = tree_->files_by_size();
    filtered_files_.reserve(std::min<size_t>(all_files.size(), 65536));

    std::string path_tmp;
    for (u32 id : all_files) {
        if (!tree_->is_alive(id)) continue;
        const DiskNode& dn = tree_->node(id);
        if (min_bytes > 0 && dn.allocated_size < min_bytes) {
            break; // files_by_size() is monotonically descending by allocated_size
        }

        if (filter_no_ext) {
            if (!tree_->ext_name(dn.ext_id).empty()) continue;
        } else if (!ext_tokens.empty()) {
            const std::string_view fext = tree_->ext_name(dn.ext_id);
            bool ext_ok = false;
            for (const auto& t : ext_tokens) {
                if (fext == t) {
                    ext_ok = true;
                    break;
                }
            }
            if (!ext_ok) continue;
        }

        if (!name_q.empty()) {
            const std::string_view nm = tree_->name(id);
            if (!contains_ascii_nocase(nm, name_q)) {
                tree_->get_full_path(id, path_tmp);
                if (!contains_ascii_nocase(path_tmp, name_q)) {
                    continue;
                }
            }
        }

        filtered_files_.push_back(id);
        filtered_files_bytes_ += dn.allocated_size;
    }

    if (file_sort_col_ != 2 || file_sort_asc_) {
        sort_filtered_files();
    }

    const int cnt = static_cast<int>(std::min<size_t>(filtered_files_.size(), 50000000u));
    ListView_SetItemCountEx(lv_files_, cnt, LVSICF_NOSCROLL);
    InvalidateRect(lv_files_, nullptr, FALSE);

    wchar_t cnt_buf[32];
    format_u32_grouped(static_cast<u32>(std::min<size_t>(filtered_files_.size(), 0xFFFFFFFFu)), cnt_buf, _countof(cnt_buf));
    const std::wstring summary = L"共 " + std::wstring(cnt_buf) + L" 个文件 · " + format_size_wstr(filtered_files_bytes_);
    SetWindowTextW(lbl_file_count_, summary.c_str());
}

void DiskAnalyzerWindow::sort_filtered_files() {
    if (!tree_ || filtered_files_.size() <= 1) return;
    const bool asc = file_sort_asc_;
    const int  col = file_sort_col_;

    if (col == 1) {
        // Precompute O(#unique_parents) rank map so sorting by Path never allocates inside std::sort
        std::unordered_map<u32, u32> parent_rank;
        std::vector<std::pair<std::string, u32>> uniq_parents;
        for (u32 id : filtered_files_) {
            const u32 p = tree_->node(id).parent;
            if (parent_rank.emplace(p, 0u).second) {
                uniq_parents.emplace_back(tree_->get_full_path_str(p), p);
            }
        }
        std::sort(uniq_parents.begin(), uniq_parents.end(),
                  [](const auto& a, const auto& b) {
                      const int c = compare_nocase_ascii(a.first, b.first);
                      return (c != 0) ? (c < 0) : (a.second < b.second);
                  });
        for (size_t i = 0; i < uniq_parents.size(); ++i) {
            parent_rank[uniq_parents[i].second] = static_cast<u32>(i);
        }
        std::sort(filtered_files_.begin(), filtered_files_.end(),
                  [&](u32 a, u32 b) {
                      const u32 ra = parent_rank[tree_->node(a).parent];
                      const u32 rb = parent_rank[tree_->node(b).parent];
                      if (ra != rb) return asc ? (ra < rb) : (ra > rb);
                      const int nc = compare_nocase_ascii(tree_->name(a), tree_->name(b));
                      if (nc != 0) return asc ? (nc < 0) : (nc > 0);
                      return a < b;
                  });
        return;
    }

    std::sort(filtered_files_.begin(), filtered_files_.end(),
              [this, col, asc](u32 a, u32 b) {
                  const DiskNode& na = tree_->node(a);
                  const DiskNode& nb = tree_->node(b);
                  switch (col) {
                      case 0: {
                          const int c = compare_nocase_ascii(tree_->name(a), tree_->name(b));
                          if (c != 0) return asc ? (c < 0) : (c > 0);
                          break;
                      }
                      case 2:
                          if (na.allocated_size != nb.allocated_size) {
                              return asc ? (na.allocated_size < nb.allocated_size)
                                         : (na.allocated_size > nb.allocated_size);
                          }
                          if (na.logical_size != nb.logical_size) {
                              return asc ? (na.logical_size < nb.logical_size)
                                         : (na.logical_size > nb.logical_size);
                          }
                          break;
                      case 3:
                          if (na.logical_size != nb.logical_size) {
                              return asc ? (na.logical_size < nb.logical_size)
                                         : (na.logical_size > nb.logical_size);
                          }
                          break;
                      case 4: {
                          const int c = compare_nocase_ascii(tree_->ext_name(na.ext_id), tree_->ext_name(nb.ext_id));
                          if (c != 0) return asc ? (c < 0) : (c > 0);
                          break;
                      }
                      case 5:
                          if (na.mtime != nb.mtime) {
                              return asc ? (na.mtime < nb.mtime) : (na.mtime > nb.mtime);
                          }
                          break;
                      default:
                          break;
                  }
                  return a < b;
              });
}

void DiskAnalyzerWindow::update_files_sort_arrows() {
    HWND hdr = ListView_GetHeader(lv_files_);
    if (!hdr) return;
    for (int i = 0; i < 6; ++i) {
        HDITEMW hi{};
        hi.mask = HDI_FORMAT;
        Header_GetItem(hdr, i, &hi);
        hi.fmt &= ~(HDF_SORTUP | HDF_SORTDOWN);
        if (i == file_sort_col_) {
            hi.fmt |= file_sort_asc_ ? HDF_SORTUP : HDF_SORTDOWN;
        }
        Header_SetItem(hdr, i, &hi);
    }
}

void DiskAnalyzerWindow::apply_cleanup_filter() {
    cleanup_filtered_.clear();
    const int cat_sel = static_cast<int>(SendMessageW(combo_cleanup_cat_, CB_GETCURSEL, 0, 0));

    for (size_t i = 0; i < cleanup_report_.items.size(); ++i) {
        const CleanupItem& item = cleanup_report_.items[i];
        if (!tree_ || !tree_->is_alive(item.node_id)) continue;
        if (cat_sel > 0 && static_cast<int>(item.category) != (cat_sel - 1)) continue;
        cleanup_filtered_.push_back(static_cast<u32>(i));
    }

    ListView_SetItemCountEx(lv_cleanup_, static_cast<int>(cleanup_filtered_.size()), LVSICF_NOSCROLL);
    InvalidateRect(lv_cleanup_, nullptr, FALSE);
    update_cleanup_summary();
}

void DiskAnalyzerWindow::update_cleanup_summary() {
    u64 vis_bytes = 0;
    u32 chk_cnt = 0;
    u64 chk_bytes = 0;
    for (u32 idx : cleanup_filtered_) {
        const CleanupItem& it = cleanup_report_.items[idx];
        vis_bytes += it.allocated_size;
        if (cleanup_checked_.contains(it.node_id)) {
            ++chk_cnt;
            chk_bytes += it.allocated_size;
        }
    }
    wchar_t buf[192];
    swprintf_s(buf, L"建议 %zu 项 (%s) · 已勾选 %u 项 (%s)",
               cleanup_filtered_.size(),
               format_size_wstr(vis_bytes).c_str(),
               chk_cnt,
               format_size_wstr(chk_bytes).c_str());
    SetWindowTextW(lbl_cleanup_summary_, buf);
}

void DiskAnalyzerWindow::rebuild_dup_rows(const std::unordered_set<u32>* checked_ids) {
    dup_rows_.clear();
    for (u32 gi = 0; gi < static_cast<u32>(dup_groups_.size()); ++gi) {
        const DuplicateGroup& g = dup_groups_[gi];
        for (u32 nid : g.node_ids) {
            const bool chk = checked_ids ? checked_ids->contains(nid) : false;
            dup_rows_.push_back(DupRow{ gi, nid, chk });
        }
    }
    ListView_SetItemCountEx(lv_dups_, static_cast<int>(dup_rows_.size()), LVSICF_NOSCROLL);
    InvalidateRect(lv_dups_, nullptr, FALSE);
    update_dup_status();
}

void DiskAnalyzerWindow::start_dup_search() {
    if (dup_running_.load()) {
        dup_cancel_.store(true);
        SetWindowTextW(lbl_dup_status_, L"正在停止查重...");
        return;
    }
    if (modal_depth_ > 0) {
        return;
    }
    if (!tree_) {
        SetWindowTextW(lbl_dup_status_, L"请先扫描一个磁盘或目录");
        return;
    }
    if (scanning_.load()) {
        SetWindowTextW(lbl_dup_status_, L"请等待当前扫描完成");
        return;
    }

    if (dup_thread_.joinable()) dup_thread_.join();

    u64 min_size = 10ULL * 1048576ULL;
    const int sel = static_cast<int>(SendMessageW(combo_dup_min_, CB_GETCURSEL, 0, 0));
    switch (sel) {
        case 0: min_size = 10ULL * 1048576ULL; break;
        case 1: min_size = 50ULL * 1048576ULL; break;
        case 2: min_size = 100ULL * 1048576ULL; break;
        case 3: min_size = 500ULL * 1048576ULL; break;
        default: break;
    }

    // Collect immutable candidate snapshot on UI thread so worker never touches DiskTree
    std::vector<DuplicateCandidate> cands = DuplicateFinder::collect_candidates(*tree_, min_size);
    if (cands.size() < 2) {
        dup_groups_.clear();
        rebuild_dup_rows();
        SetWindowTextW(lbl_dup_status_, L"未发现满足阈值且大小相同的候选文件");
        return;
    }

    const u64 gen = dup_gen_.fetch_add(1, std::memory_order_acq_rel) + 1;
    const HWND notify_hwnd = hwnd_;
    dup_cancel_.store(false);
    dup_running_.store(true);
    dup_prog_stage_.store(1, std::memory_order_relaxed);
    dup_prog_done_.store(0, std::memory_order_relaxed);
    dup_prog_total_.store(cands.size(), std::memory_order_relaxed);

    SetWindowTextW(btn_dup_scan_, L"停止查重");
    EnableWindow(btn_dup_auto_, FALSE);
    EnableWindow(btn_dup_del_, FALSE);
    SetWindowTextW(lbl_dup_status_, L"阶段 1/3: 大小分桶中...");

    dup_thread_ = std::thread([this, gen, notify_hwnd, candidates = std::move(cands)]() mutable {
        DuplicateSearchOptions opts{};
        const i64 init_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        std::atomic<i64> last_post_ms{ init_ms };

        auto prog_cb = [this, notify_hwnd, &last_post_ms](const DuplicateProgress& dp) {
            dup_prog_stage_.store(dp.stage, std::memory_order_relaxed);
            dup_prog_done_.store(dp.processed, std::memory_order_relaxed);
            dup_prog_total_.store(dp.total, std::memory_order_relaxed);
            if (closing_.load(std::memory_order_relaxed)) return;

            if (try_advance_throttle(last_post_ms, 60)) {
                if (notify_hwnd && IsWindow(notify_hwnd)) {
                    PostMessageW(notify_hwnd, WM_DA_DUP_PROGRESS, 0, 0);
                }
            }
        };

        std::vector<DuplicateGroup> groups = DuplicateFinder::find_duplicates(
            candidates, opts, prog_cb, &dup_cancel_);

        {
            std::lock_guard<std::mutex> lk(dup_res_mtx_);
            pending_dup_groups_ = std::move(groups);
            pending_dup_gen_ = gen;
        }
        if (!closing_.load(std::memory_order_relaxed) && notify_hwnd && IsWindow(notify_hwnd)) {
            PostMessageW(notify_hwnd, WM_DA_DUP_DONE, 0, static_cast<LPARAM>(gen));
        }
    });
}

void DiskAnalyzerWindow::cancel_and_join_dup_worker() {
    dup_gen_.fetch_add(1, std::memory_order_acq_rel);
    dup_cancel_.store(true, std::memory_order_release);
    if (dup_thread_.joinable()) {
        dup_thread_.join();
    }
    dup_running_.store(false, std::memory_order_release);
    dup_cancel_.store(false, std::memory_order_release);
    if (btn_dup_scan_) SetWindowTextW(btn_dup_scan_, L"开始查重");
    if (btn_dup_auto_) EnableWindow(btn_dup_auto_, TRUE);
    if (btn_dup_del_)  EnableWindow(btn_dup_del_, TRUE);
}

void DiskAnalyzerWindow::on_dup_done(u64 gen) {
    if (gen != dup_gen_.load(std::memory_order_acquire)) {
        return;
    }

    if (dup_thread_.joinable()) dup_thread_.join();
    dup_running_.store(false);

    SetWindowTextW(btn_dup_scan_, L"开始查重");
    EnableWindow(btn_dup_auto_, TRUE);
    EnableWindow(btn_dup_del_, TRUE);

    std::vector<DuplicateGroup> groups;
    u64 res_gen = 0;
    {
        std::lock_guard<std::mutex> lk(dup_res_mtx_);
        res_gen = pending_dup_gen_;
        if (res_gen == gen) {
            groups = std::move(pending_dup_groups_);
        }
    }

    if (res_gen != gen) {
        return;
    }

    if (dup_cancel_.load()) {
        SetWindowTextW(lbl_dup_status_, L"查重已取消");
        return;
    }

    // Filter to currently alive nodes (in case user deleted something while hashing)
    if (tree_) {
        for (auto& g : groups) {
            std::erase_if(g.node_ids, [this](u32 id) { return !tree_->is_alive(id); });
            if (g.node_ids.size() >= 2) {
                g.wasted_bytes = (static_cast<u64>(g.node_ids.size()) - 1ULL) * g.allocated_size;
            }
        }
        std::erase_if(groups, [](const DuplicateGroup& g) { return g.node_ids.size() < 2; });
    } else {
        groups.clear();
    }

    dup_groups_ = std::move(groups);
    rebuild_dup_rows();
}

void DiskAnalyzerWindow::apply_dup_keep_strategy() {
    if (!tree_ || dup_rows_.empty() || dup_groups_.empty()) return;
    const int strat = static_cast<int>(SendMessageW(combo_dup_keep_, CB_GETCURSEL, 0, 0));

    // Group row indices by group_idx
    std::vector<std::vector<size_t>> group_row_indices(dup_groups_.size());
    for (size_t ri = 0; ri < dup_rows_.size(); ++ri) {
        const u32 gi = dup_rows_[ri].group_idx;
        if (gi < group_row_indices.size()) {
            group_row_indices[gi].push_back(ri);
        }
    }

    std::string best_path, cand_path;
    for (size_t gi = 0; gi < group_row_indices.size(); ++gi) {
        const auto& rows = group_row_indices[gi];
        if (rows.empty()) continue;

        size_t keep_ri = rows[0];
        const u32 keep_init_id = dup_rows_[keep_ri].node_id;
        tree_->get_full_path(keep_init_id, best_path);

        for (size_t k = 1; k < rows.size(); ++k) {
            const size_t cand_ri = rows[k];
            const u32 cand_id = dup_rows_[cand_ri].node_id;
            const u32 best_id = dup_rows_[keep_ri].node_id;
            const DiskNode& nc = tree_->node(cand_id);
            const DiskNode& nb = tree_->node(best_id);
            tree_->get_full_path(cand_id, cand_path);

            bool better = false;
            if (strat == 0) { // 保留最早修改
                if (nc.mtime != nb.mtime) better = (nc.mtime < nb.mtime);
                else if (cand_path.size() != best_path.size()) better = (cand_path.size() < best_path.size());
                else better = (cand_id < best_id);
            } else if (strat == 1) { // 保留最新修改
                if (nc.mtime != nb.mtime) better = (nc.mtime > nb.mtime);
                else if (cand_path.size() != best_path.size()) better = (cand_path.size() < best_path.size());
                else better = (cand_id < best_id);
            } else { // 保留路径最短
                if (cand_path.size() != best_path.size()) better = (cand_path.size() < best_path.size());
                else better = (cand_id < best_id);
            }

            if (better) {
                keep_ri = cand_ri;
                best_path = cand_path;
            }
        }

        for (size_t ri : rows) {
            dup_rows_[ri].checked = (ri != keep_ri);
        }
    }

    InvalidateRect(lv_dups_, nullptr, FALSE);
    update_dup_status();
}

void DiskAnalyzerWindow::update_dup_status() {
    if (dup_running_.load()) {
        const u32 st = dup_prog_stage_.load(std::memory_order_relaxed);
        const u64 done = dup_prog_done_.load(std::memory_order_relaxed);
        const u64 tot  = dup_prog_total_.load(std::memory_order_relaxed);
        const wchar_t* st_lbl = (st == 1) ? L"阶段 1/3 大小分桶"
                              : (st == 2) ? L"阶段 2/3 首中尾抽样哈希"
                                          : L"阶段 3/3 全量 SHA-256 校验";
        wchar_t buf[160];
        swprintf_s(buf, L"%s: %llu / %llu", st_lbl,
                   static_cast<unsigned long long>(done),
                   static_cast<unsigned long long>(tot));
        SetWindowTextW(lbl_dup_status_, buf);
        return;
    }

    if (dup_groups_.empty()) {
        SetWindowTextW(lbl_dup_status_, tree_ ? L"无重复大文件 (或尚未开始查重)" : L"点击“开始查重”查找重复大文件");
        return;
    }

    u64 wasted_total = 0;
    for (const auto& g : dup_groups_) wasted_total += g.wasted_bytes;

    u32 chk_cnt = 0;
    u64 chk_bytes = 0;
    if (tree_) {
        for (const auto& r : dup_rows_) {
            if (r.checked && tree_->is_alive(r.node_id)) {
                ++chk_cnt;
                chk_bytes += tree_->node(r.node_id).allocated_size;
            }
        }
    }

    wchar_t buf[224];
    swprintf_s(buf, L"%zu 组 (%zu 文件) · 浪费 %s · 已勾选 %u (%s)",
               dup_groups_.size(), dup_rows_.size(),
               format_size_wstr(wasted_total).c_str(),
               chk_cnt,
               format_size_wstr(chk_bytes).c_str());
    SetWindowTextW(lbl_dup_status_, buf);
}

void DiskAnalyzerWindow::update_breadcrumb_buttons() {
    const bool has_tree = (tree_ != nullptr && tree_->is_alive(tree_->root_id()));
    const bool at_root  = (!has_tree || drill_root_ == tree_->root_id());
    if (btn_tm_up_)        EnableWindow(btn_tm_up_, !at_root);
    if (btn_tm_root_)      EnableWindow(btn_tm_root_, !at_root);
    if (btn_tm_clear_ext_) EnableWindow(btn_tm_clear_ext_, has_tree && active_ext_filter_ != TreemapControl::kNoExtHighlight);
    if (btn_export_)       EnableWindow(btn_export_, has_tree);
}

void DiskAnalyzerWindow::refresh_views_after_tree_mutation() {
    if (!tree_) return;

    // Ensure drill_root_ points to a live directory
    if (drill_root_ >= tree_->node_count() || !tree_->is_alive(drill_root_) || !tree_->node(drill_root_).is_dir()) {
        u32 cur = (drill_root_ < tree_->node_count()) ? tree_->node(drill_root_).parent : tree_->root_id();
        u32 guard = 0;
        while (cur != kInvalidId && cur < tree_->node_count() && guard < tree_->node_count()) {
            if (tree_->is_alive(cur) && tree_->node(cur).is_dir()) break;
            if (cur == tree_->root_id()) break;
            cur = tree_->node(cur).parent;
            ++guard;
        }
        drill_root_ = (cur < tree_->node_count() && tree_->is_alive(cur)) ? cur : tree_->root_id();
    }

    // 1. Rebuild Tree-List rows preserving expanded dirs
    rebuild_tree_rows();

    // 2. Refresh File View
    apply_file_filters();

    // 3. Re-run CleanupAdvisor per pre-flight controller ruling (pure memory <5ms)
    cleanup_report_ = CleanupAdvisor::analyze(*tree_);
    std::erase_if(cleanup_checked_, [this](u32 id) { return !tree_->is_alive(id); });
    apply_cleanup_filter();

    // 4. Prune Duplicate groups & rows
    if (!dup_groups_.empty()) {
        std::unordered_set<u32> was_checked;
        for (const auto& r : dup_rows_) {
            if (r.checked && tree_->is_alive(r.node_id)) {
                was_checked.insert(r.node_id);
            }
        }
        for (auto& g : dup_groups_) {
            std::erase_if(g.node_ids, [this](u32 id) { return !tree_->is_alive(id); });
            if (g.node_ids.size() >= 2) {
                g.wasted_bytes = (static_cast<u64>(g.node_ids.size()) - 1ULL) * g.allocated_size;
            }
        }
        std::erase_if(dup_groups_, [](const DuplicateGroup& g) { return g.node_ids.size() < 2; });
        rebuild_dup_rows(&was_checked);
    }

    // Clear stale selection indices across mutated ListViews
    suppress_tree_sync_ = true;
    for (HWND lv : { lv_tree_, lv_files_, lv_cleanup_, lv_dups_, lv_ext_ }) {
        if (lv) ListView_SetItemState(lv, -1, 0, LVIS_SELECTED);
    }
    suppress_tree_sync_ = false;

    // 5. Refresh Extension Summary & validate active_ext_filter_
    if (active_ext_filter_ != TreemapControl::kNoExtHighlight) {
        bool still_exists = false;
        for (const auto& st : tree_->ext_stats()) {
            if (st.ext_id == active_ext_filter_) {
                still_exists = true;
                break;
            }
        }
        if (!still_exists) {
            active_ext_filter_ = TreemapControl::kNoExtHighlight;
            treemap_.set_highlight_ext(TreemapControl::kNoExtHighlight);
        }
    }
    ListView_SetItemCountEx(lv_ext_, static_cast<int>(tree_->ext_stats().size()), LVSICF_NOSCROLL);
    InvalidateRect(lv_ext_, nullptr, FALSE);

    // 6. Refresh Treemap, breadcrumb, capacity bar
    treemap_.set_selected_node(kInvalidId);
    treemap_.set_data(tree_.get(), drill_root_);
    update_breadcrumb_buttons();
    InvalidateRect(hwnd_, &cap_bar_rc_, FALSE);
    InvalidateRect(hwnd_, &ext_hdr_rc_, FALSE);
    InvalidateRect(hwnd_, &tm_breadcrumb_rc_, FALSE);
}

void DiskAnalyzerWindow::set_status_message(const std::wstring& msg) {
    status_text_ = msg;
    if (hwnd_ && IsWindow(hwnd_)) {
        InvalidateRect(hwnd_, &status_rc_, FALSE);
    }
}

int DiskAnalyzerWindow::resolve_node_icon_index(u32 node_id) {
    if (!tree_ || !tree_->is_alive(node_id)) {
        return icon_cache_.get_icon_index(false, "");
    }
    const DiskNode& dn = tree_->node(node_id);
    if (dn.is_virtual()) {
        return icon_cache_.get_icon_index(false, "");
    }
    if (dn.is_dir()) {
        return icon_cache_.get_icon_index(true, "");
    }
    const std::string_view ext = tree_->ext_name(dn.ext_id);
    if (IconCache::needs_full_path(ext)) {
        tree_->get_full_path(node_id, path_scratch_);
        return icon_cache_.get_icon_index(false, ext, path_scratch_);
    }
    return icon_cache_.get_icon_index(false, ext);
}

void DiskAnalyzerWindow::draw_checkbox_cell(
    HDC hdc, HWND lv, int row, COLORREF bg_col, bool checked, u32 node_id, const std::wstring& text) {
    const int dpi = theme_.dpi;
    RECT rc{};
    ListView_GetSubItemRect(lv, row, 0, LVIR_BOUNDS, &rc);
    rc.right = std::min<LONG>(rc.right, rc.left + ListView_GetColumnWidth(lv, 0));
    if (rc.right <= rc.left) return;

    fill_solid_rect(hdc, rc, bg_col);

    const int chk_sz = scale_dpi(13, dpi);
    const int chk_x  = rc.left + scale_dpi(6, dpi);
    const int chk_y  = rc.top + std::max<int>(0, static_cast<int>((rc.bottom - rc.top) - chk_sz) / 2);
    RECT chk_rc{ chk_x, chk_y, chk_x + chk_sz, chk_y + chk_sz };

    if (checked) {
        fill_solid_rect(hdc, chk_rc, theme_.accent);
        HGDIOBJ old_pen = SelectObject(hdc, pen_check_);
        POINT pts[3] = {
            { chk_rc.left + scale_dpi(2, dpi), chk_rc.top + chk_sz / 2 },
            { chk_rc.left + chk_sz / 2 - 1,    chk_rc.bottom - scale_dpi(3, dpi) },
            { chk_rc.right - scale_dpi(2, dpi), chk_rc.top + scale_dpi(3, dpi) }
        };
        Polyline(hdc, pts, 3);
        SelectObject(hdc, old_pen);
    } else {
        fill_solid_rect(hdc, chk_rc, theme_.bg);
        FrameRect(hdc, &chk_rc, br_muted_);
    }

    const int icon_x = chk_rc.right + scale_dpi(6, dpi);
    const int icon_y = rc.top + std::max<int>(0, static_cast<int>((rc.bottom - rc.top) - iml_icon_h_) / 2);
    if (icon_x + iml_icon_w_ <= rc.right && icon_cache_.system_image_list() && tree_ && tree_->is_alive(node_id)) {
        ImageList_Draw(icon_cache_.system_image_list(), resolve_node_icon_index(node_id),
                       hdc, icon_x, icon_y, ILD_TRANSPARENT);
    }

    const int text_x = icon_x + iml_icon_w_ + scale_dpi(5, dpi);
    if (text_x < rc.right - scale_dpi(2, dpi)) {
        HGDIOBJ old_font = SelectObject(hdc, theme_.font_ui);
        SetBkMode(hdc, TRANSPARENT);
        SetTextColor(hdc, theme_.fg);
        RECT trc{ text_x, rc.top, rc.right - scale_dpi(4, dpi), rc.bottom };
        DrawTextW(hdc, text.c_str(), -1, &trc,
                  DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
        SelectObject(hdc, old_font);
    }
}

void DiskAnalyzerWindow::handle_list_common_keydown(int tab_idx, HWND lv, const NMLVKEYDOWN* kd) {
    if (!kd) return;
    const auto ids = get_list_selected_node_ids(lv, tab_idx);
    if (ids.empty()) return;
    if (kd->wVKey == VK_RETURN) {
        if (GetKeyState(VK_CONTROL) & 0x8000) open_nodes_folders(ids);
        else open_nodes(ids);
    } else if (kd->wVKey == VK_DELETE) {
        delete_nodes(ids, (GetKeyState(VK_SHIFT) & 0x8000) != 0);
    }
}

void DiskAnalyzerWindow::on_tree_getdispinfo(NMLVDISPINFOW* di) {
    const int row = di->item.iItem;
    if (!tree_ || row < 0 || static_cast<size_t>(row) >= tree_rows_.size()) return;
    const u32 nid = tree_rows_[static_cast<size_t>(row)].node_id;
    if (!tree_->is_alive(nid)) {
        if (di->item.mask & LVIF_TEXT) di->item.pszText[0] = L'\0';
        return;
    }

    const DiskNode& dn = tree_->node(nid);

    if (di->item.mask & LVIF_IMAGE) {
        di->item.iImage = resolve_node_icon_index(nid);
    }

    if ((di->item.mask & LVIF_TEXT) && di->item.cchTextMax > 0) {
        switch (di->item.iSubItem) {
            case 0:
                utf8_to_wide_buf(tree_->name(nid), di->item.pszText, di->item.cchTextMax);
                break;
            case 1: {
                const DiskNode& root_n = tree_->node(tree_->root_id());
                const bool use_logical = (root_n.allocated_size == 0 && root_n.logical_size > 0);
                const u32 denom_id = (nid == tree_->root_id() || dn.parent == kInvalidId || !tree_->is_alive(dn.parent))
                    ? tree_->root_id() : dn.parent;
                const DiskNode& denom_n = tree_->node(denom_id);
                const u64 denom = use_logical ? denom_n.logical_size : denom_n.allocated_size;
                const u64 num   = use_logical ? dn.logical_size : dn.allocated_size;
                const double pct = (nid == tree_->root_id())
                    ? 100.0
                    : ((denom > 0) ? std::clamp(static_cast<double>(num) * 100.0 / static_cast<double>(denom), 0.0, 100.0) : 0.0);
                swprintf_s(di->item.pszText, static_cast<size_t>(di->item.cchTextMax), L"%.1f%%", pct);
                break;
            }
            case 2:
                format_size_wide(dn.allocated_size, di->item.pszText, static_cast<size_t>(di->item.cchTextMax));
                break;
            case 3:
                format_size_wide(dn.logical_size, di->item.pszText, static_cast<size_t>(di->item.cchTextMax));
                break;
            case 4:
                if (dn.is_dir()) {
                    format_u32_grouped(dn.file_count, di->item.pszText, static_cast<size_t>(di->item.cchTextMax));
                } else {
                    di->item.pszText[0] = L'\0';
                }
                break;
            case 5:
                if (dn.is_dir()) {
                    format_u32_grouped(dn.folder_count, di->item.pszText, static_cast<size_t>(di->item.cchTextMax));
                } else {
                    di->item.pszText[0] = L'\0';
                }
                break;
            case 6:
                format_filetime_wide(dn.mtime, di->item.pszText, static_cast<size_t>(di->item.cchTextMax));
                break;
            default:
                di->item.pszText[0] = L'\0';
                break;
        }
    }
}

LRESULT DiskAnalyzerWindow::on_tree_customdraw(NMLVCUSTOMDRAW* cd) {
    switch (cd->nmcd.dwDrawStage) {
        case CDDS_PREPAINT:
            return CDRF_NOTIFYITEMDRAW;
        case CDDS_ITEMPREPAINT:
            return CDRF_NOTIFYSUBITEMDRAW;
        case CDDS_ITEMPREPAINT | CDDS_SUBITEM: {
            const int row = static_cast<int>(cd->nmcd.dwItemSpec);
            const int col = cd->iSubItem;
            if (!tree_ || row < 0 || static_cast<size_t>(row) >= tree_rows_.size()) {
                return CDRF_DODEFAULT;
            }
            const VisibleRow& vr = tree_rows_[static_cast<size_t>(row)];
            if (!tree_->is_alive(vr.node_id)) return CDRF_DODEFAULT;

            const DiskNode& dn = tree_->node(vr.node_id);
            const bool selected = (ListView_GetItemState(lv_tree_, row, LVIS_SELECTED) & LVIS_SELECTED) != 0;
            const COLORREF bg_col = selected ? theme_.sel_bg : ((row & 1) ? theme_.row_alt : theme_.bg);

            const COLORREF amber_col = theme_.dark ? RGB(230, 178, 86) : RGB(180, 105, 14);
            COLORREF fg_col = theme_.fg;
            if (dn.is_system_meta() || dn.is_virtual()) {
                fg_col = amber_col;
            } else if (dn.is_hardlink()) {
                fg_col = theme_.muted;
            } else if (col >= 3) {
                fg_col = theme_.muted;
            }

            cd->clrTextBk = bg_col;
            cd->clrText   = fg_col;

            const int dpi = theme_.dpi;
            HDC hdc = cd->nmcd.hdc;

            if (col == 0) {
                RECT rc{};
                ListView_GetSubItemRect(lv_tree_, row, 0, LVIR_BOUNDS, &rc);
                const int col0_w = ListView_GetColumnWidth(lv_tree_, 0);
                rc.right = std::min<LONG>(rc.right, rc.left + col0_w);
                if (rc.right <= rc.left) return CDRF_SKIPDEFAULT;

                fill_solid_rect(hdc, rc, bg_col);

                const int indent = static_cast<int>(vr.depth) * scale_dpi(16, dpi) + scale_dpi(4, dpi);
                const int chev_w = scale_dpi(14, dpi);
                const int chev_x = rc.left + indent;
                const int mid_y  = (rc.top + rc.bottom) / 2;

                if (dn.is_dir() && has_alive_children(vr.node_id) && chev_x + chev_w <= rc.right) {
                    const int cx = chev_x + chev_w / 2;
                    const int r  = std::max(2, scale_dpi(3, dpi));
                    POINT pts[3]{};
                    if (vr.expanded) {
                        pts[0] = { cx - r, mid_y - r / 2 };
                        pts[1] = { cx + r, mid_y - r / 2 };
                        pts[2] = { cx,     mid_y + r / 2 + 1 };
                    } else {
                        pts[0] = { cx - r / 2, mid_y - r };
                        pts[1] = { cx + r / 2 + 1, mid_y };
                        pts[2] = { cx - r / 2, mid_y + r };
                    }
                    HGDIOBJ old_br  = SelectObject(hdc, GetStockObject(DC_BRUSH));
                    HGDIOBJ old_pen = SelectObject(hdc, GetStockObject(DC_PEN));
                    SetDCBrushColor(hdc, theme_.muted);
                    SetDCPenColor(hdc, theme_.muted);
                    Polygon(hdc, pts, 3);
                    SelectObject(hdc, old_pen);
                    SelectObject(hdc, old_br);
                }

                const int icon_x = chev_x + chev_w + scale_dpi(2, dpi);
                const int icon_y = rc.top + std::max<int>(0, static_cast<int>((rc.bottom - rc.top) - iml_icon_h_) / 2);
                if (icon_x + iml_icon_w_ <= rc.right && icon_cache_.system_image_list()) {
                    ImageList_Draw(icon_cache_.system_image_list(), resolve_node_icon_index(vr.node_id),
                                   hdc, icon_x, icon_y, ILD_TRANSPARENT);
                }

                const int text_x = icon_x + iml_icon_w_ + scale_dpi(5, dpi);
                if (text_x < rc.right - scale_dpi(2, dpi)) {
                    disp_scratch_ = utf8_to_utf16(tree_->name(vr.node_id));
                    if (vr.node_id == tree_->root_id() && disp_scratch_.size() == 2 && disp_scratch_[1] == L':') {
                        disp_scratch_.push_back(L'\\');
                    }
                    HFONT use_font = (dn.is_hardlink() && font_ui_italic_) ? font_ui_italic_
                                   : (vr.node_id == tree_->root_id() ? theme_.font_ui_bold : theme_.font_ui);
                    HGDIOBJ old_font = SelectObject(hdc, use_font);
                    SetBkMode(hdc, TRANSPARENT);
                    SetTextColor(hdc, fg_col);
                    RECT trc{ text_x, rc.top, rc.right - scale_dpi(4, dpi), rc.bottom };
                    DrawTextW(hdc, disp_scratch_.c_str(), -1, &trc,
                              DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
                    SelectObject(hdc, old_font);
                }
                return CDRF_SKIPDEFAULT;
            }

            if (col == 1) {
                RECT rc{};
                ListView_GetSubItemRect(lv_tree_, row, 1, LVIR_BOUNDS, &rc);
                if (rc.right <= rc.left) return CDRF_SKIPDEFAULT;
                fill_solid_rect(hdc, rc, bg_col);

                const DiskNode& root_n = tree_->node(tree_->root_id());
                const bool use_logical = (root_n.allocated_size == 0 && root_n.logical_size > 0);
                const u32 denom_id = (vr.node_id == tree_->root_id() || dn.parent == kInvalidId || !tree_->is_alive(dn.parent))
                    ? tree_->root_id() : dn.parent;
                const DiskNode& denom_n = tree_->node(denom_id);
                const u64 denom = use_logical ? denom_n.logical_size : denom_n.allocated_size;
                const u64 num   = use_logical ? dn.logical_size : dn.allocated_size;
                const double frac = (vr.node_id == tree_->root_id())
                    ? 1.0
                    : ((denom > 0) ? std::clamp(static_cast<double>(num) / static_cast<double>(denom), 0.0, 1.0) : 0.0);

                const int pad_x = scale_dpi(6, dpi);
                const int pad_y = scale_dpi(3, dpi);
                RECT bar_rc{ rc.left + pad_x, rc.top + pad_y, rc.right - pad_x, rc.bottom - pad_y };
                if (bar_rc.right > bar_rc.left + 4 && bar_rc.bottom > bar_rc.top + 4) {
                    fill_solid_rect(hdc, bar_rc, theme_.dark ? RGB(44, 46, 52) : RGB(234, 237, 241));

                    COLORREF bar_col = theme_.accent;
                    if (frac > 0.60) {
                        bar_col = theme_.dark ? RGB(232, 92, 74) : RGB(217, 68, 48);
                    } else if (frac > 0.35) {
                        bar_col = theme_.dark ? RGB(232, 165, 56) : RGB(217, 119, 6);
                    }

                    const int avail_w = bar_rc.right - bar_rc.left;
                    const int fill_w  = (frac > 0.0)
                        ? std::max(2, static_cast<int>(std::lround(static_cast<double>(avail_w) * frac)))
                        : 0;
                    if (fill_w > 0) {
                        RECT fill_rc{ bar_rc.left, bar_rc.top, std::min(bar_rc.right, bar_rc.left + fill_w), bar_rc.bottom };
                        fill_solid_rect(hdc, fill_rc, blend_color(bar_col, theme_.bg, 96));
                        const int strip_h = std::max(1, scale_dpi(2, dpi));
                        RECT strip_rc{ fill_rc.left, std::max(fill_rc.top, fill_rc.bottom - strip_h),
                                       fill_rc.right, fill_rc.bottom };
                        fill_solid_rect(hdc, strip_rc, bar_col);
                    }

                    wchar_t pct_buf[24];
                    swprintf_s(pct_buf, L"%.1f%%", frac * 100.0);
                    HGDIOBJ old_font = SelectObject(hdc, theme_.font_ui);
                    SetBkMode(hdc, TRANSPARENT);
                    SetTextColor(hdc, theme_.fg);
                    RECT txt_rc{ bar_rc.left + scale_dpi(4, dpi), bar_rc.top,
                                 bar_rc.right - scale_dpi(4, dpi), bar_rc.bottom };
                    DrawTextW(hdc, pct_buf, -1, &txt_rc,
                              DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                    SelectObject(hdc, old_font);
                }
                return CDRF_SKIPDEFAULT;
            }

            SelectObject(hdc, (dn.is_hardlink() && font_ui_italic_) ? font_ui_italic_ : theme_.font_ui);
            return CDRF_NEWFONT;
        }
    }
    return CDRF_DODEFAULT;
}

void DiskAnalyzerWindow::on_tree_click(const NMITEMACTIVATE* nmia) {
    if (!tree_ || !nmia) return;
    LVHITTESTINFO ht{};
    ht.pt = nmia->ptAction;
    ListView_SubItemHitTest(lv_tree_, &ht);
    if (ht.iItem < 0 || static_cast<size_t>(ht.iItem) >= tree_rows_.size()) return;

    const VisibleRow& vr = tree_rows_[static_cast<size_t>(ht.iItem)];
    treemap_.set_selected_node(vr.node_id);
    if (tree_->is_alive(vr.node_id)) {
        tree_->get_full_path(vr.node_id, path_scratch_);
        const DiskNode& dn = tree_->node(vr.node_id);
        const u64 sz = (dn.allocated_size > 0) ? dn.allocated_size : dn.logical_size;
        set_status_message(L"已选中: " + utf8_to_utf16(path_scratch_) + L" (" + format_size_wstr(sz) + L")");
    }
    if (ht.iSubItem == 0 && has_alive_children(vr.node_id)) {
        RECT rc{};
        ListView_GetItemRect(lv_tree_, ht.iItem, &rc, LVIR_BOUNDS);
        const int dpi = theme_.dpi;
        const int indent = static_cast<int>(vr.depth) * scale_dpi(16, dpi) + scale_dpi(4, dpi);
        const int chev_left  = rc.left + indent - scale_dpi(4, dpi);
        const int chev_right = rc.left + indent + scale_dpi(18, dpi);
        if (ht.pt.x >= chev_left && ht.pt.x <= chev_right) {
            toggle_tree_expand(ht.iItem);
        }
    }
}

void DiskAnalyzerWindow::on_tree_dblclick(const NMITEMACTIVATE* nmia) {
    if (!tree_ || !nmia) return;
    const int row = nmia->iItem;
    if (row < 0 || static_cast<size_t>(row) >= tree_rows_.size()) return;
    const u32 nid = tree_rows_[static_cast<size_t>(row)].node_id;
    if (!tree_->is_alive(nid)) return;

    const DiskNode& dn = tree_->node(nid);
    if (dn.is_dir()) {
        if (has_alive_children(nid)) {
            toggle_tree_expand(row);
        } else {
            drill_treemap_to(nid);
        }
    } else if (!dn.is_virtual()) {
        tree_->get_full_path(nid, path_scratch_);
        shell::open_item(hwnd_, utf8_to_utf16(path_scratch_));
    }
}

void DiskAnalyzerWindow::on_tree_keydown(const NMLVKEYDOWN* kd) {
    if (!tree_ || !kd) return;
    const int row = ListView_GetNextItem(lv_tree_, -1, LVNI_FOCUSED);

    if (kd->wVKey == VK_RIGHT && row >= 0 && static_cast<size_t>(row) < tree_rows_.size()) {
        const VisibleRow& vr = tree_rows_[static_cast<size_t>(row)];
        if (tree_->node(vr.node_id).is_dir() && has_alive_children(vr.node_id)) {
            if (!vr.expanded) {
                toggle_tree_expand(row, true);
            } else if (static_cast<size_t>(row + 1) < tree_rows_.size() &&
                       tree_rows_[static_cast<size_t>(row + 1)].depth > vr.depth) {
                ListView_SetItemState(lv_tree_, -1, 0, LVIS_SELECTED);
                ListView_SetItemState(lv_tree_, row + 1,
                                      LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
                ListView_EnsureVisible(lv_tree_, row + 1, FALSE);
            }
        }
        return;
    }

    if (kd->wVKey == VK_LEFT && row >= 0 && static_cast<size_t>(row) < tree_rows_.size()) {
        const VisibleRow& vr = tree_rows_[static_cast<size_t>(row)];
        if (vr.expanded) {
            toggle_tree_expand(row);
        } else if (vr.depth > 0) {
            for (int p = row - 1; p >= 0; --p) {
                if (tree_rows_[static_cast<size_t>(p)].depth < vr.depth) {
                    ListView_SetItemState(lv_tree_, -1, 0, LVIS_SELECTED);
                    ListView_SetItemState(lv_tree_, p,
                                          LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
                    ListView_EnsureVisible(lv_tree_, p, FALSE);
                    break;
                }
            }
        }
        return;
    }

    if (kd->wVKey == VK_RETURN) {
        const auto ids = get_list_selected_node_ids(lv_tree_, 0);
        if (ids.empty()) return;
        if (GetKeyState(VK_CONTROL) & 0x8000) {
            open_nodes_folders(ids);
        } else if (ids.size() == 1 && tree_->is_alive(ids[0]) && tree_->node(ids[0]).is_dir() &&
                   has_alive_children(ids[0])) {
            int sel_row = ListView_GetNextItem(lv_tree_, -1, LVNI_SELECTED);
            if (sel_row < 0 || static_cast<size_t>(sel_row) >= tree_rows_.size() ||
                tree_rows_[static_cast<size_t>(sel_row)].node_id != ids[0]) {
                sel_row = -1;
                for (size_t i = 0; i < tree_rows_.size(); ++i) {
                    if (tree_rows_[i].node_id == ids[0]) {
                        sel_row = static_cast<int>(i);
                        break;
                    }
                }
            }
            if (sel_row >= 0) {
                toggle_tree_expand(sel_row);
            }
        } else {
            open_nodes(ids);
        }
        return;
    }

    if (kd->wVKey == VK_DELETE) {
        const bool perm = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        delete_nodes(get_list_selected_node_ids(lv_tree_, 0), perm);
    }
}

void DiskAnalyzerWindow::on_files_getdispinfo(NMLVDISPINFOW* di) {
    const int row = di->item.iItem;
    if (!tree_ || row < 0 || static_cast<size_t>(row) >= filtered_files_.size()) return;
    const u32 nid = filtered_files_[static_cast<size_t>(row)];
    if (!tree_->is_alive(nid)) {
        if (di->item.mask & LVIF_TEXT) di->item.pszText[0] = L'\0';
        return;
    }
    const DiskNode& dn = tree_->node(nid);

    if (di->item.mask & LVIF_IMAGE) {
        di->item.iImage = resolve_node_icon_index(nid);
    }

    if ((di->item.mask & LVIF_TEXT) && di->item.cchTextMax > 0) {
        switch (di->item.iSubItem) {
            case 0:
                utf8_to_wide_buf(tree_->name(nid), di->item.pszText, di->item.cchTextMax);
                break;
            case 1:
                if (dn.parent != kInvalidId && dn.parent < tree_->node_count()) {
                    tree_->get_full_path(dn.parent, path_scratch_);
                } else {
                    path_scratch_.clear();
                }
                utf8_to_wide_buf(path_scratch_, di->item.pszText, di->item.cchTextMax);
                break;
            case 2:
                format_size_wide(dn.allocated_size, di->item.pszText, static_cast<size_t>(di->item.cchTextMax));
                break;
            case 3:
                format_size_wide(dn.logical_size, di->item.pszText, static_cast<size_t>(di->item.cchTextMax));
                break;
            case 4:
                utf8_to_wide_buf(tree_->ext_name(dn.ext_id), di->item.pszText, di->item.cchTextMax);
                break;
            case 5:
                format_filetime_wide(dn.mtime, di->item.pszText, static_cast<size_t>(di->item.cchTextMax));
                break;
            default:
                di->item.pszText[0] = L'\0';
                break;
        }
    }
}

LRESULT DiskAnalyzerWindow::on_files_customdraw(NMLVCUSTOMDRAW* cd) {
    switch (cd->nmcd.dwDrawStage) {
        case CDDS_PREPAINT:
            return CDRF_NOTIFYITEMDRAW;
        case CDDS_ITEMPREPAINT:
            return CDRF_NOTIFYSUBITEMDRAW;
        case CDDS_ITEMPREPAINT | CDDS_SUBITEM: {
            const int row = static_cast<int>(cd->nmcd.dwItemSpec);
            const int col = cd->iSubItem;
            const bool selected = (ListView_GetItemState(lv_files_, row, LVIS_SELECTED) & LVIS_SELECTED) != 0;
            cd->clrTextBk = selected ? theme_.sel_bg : ((row & 1) ? theme_.row_alt : theme_.bg);
            cd->clrText   = (col == 0 || col == 2) ? theme_.fg : theme_.muted;
            return CDRF_NEWFONT;
        }
    }
    return CDRF_DODEFAULT;
}

void DiskAnalyzerWindow::on_files_column_click(int col) {
    if (col < 0 || col > 5) return;
    if (file_sort_col_ == col) {
        file_sort_asc_ = !file_sort_asc_;
    } else {
        file_sort_col_ = col;
        file_sort_asc_ = (col == 0 || col == 1 || col == 4);
    }
    update_files_sort_arrows();
    if (file_sort_col_ == 2 && !file_sort_asc_) {
        apply_file_filters();
    } else {
        sort_filtered_files();
        InvalidateRect(lv_files_, nullptr, FALSE);
    }
}

void DiskAnalyzerWindow::on_cleanup_getdispinfo(NMLVDISPINFOW* di) {
    const int row = di->item.iItem;
    if (!tree_ || row < 0 || static_cast<size_t>(row) >= cleanup_filtered_.size()) return;
    const CleanupItem& item = cleanup_report_.items[cleanup_filtered_[static_cast<size_t>(row)]];

    if (di->item.mask & LVIF_IMAGE) {
        di->item.iImage = resolve_node_icon_index(item.node_id);
    }

    if ((di->item.mask & LVIF_TEXT) && di->item.cchTextMax > 0) {
        switch (di->item.iSubItem) {
            case 0:
                tree_->get_full_path(item.node_id, path_scratch_);
                utf8_to_wide_buf(path_scratch_, di->item.pszText, di->item.cchTextMax);
                break;
            case 1:
                utf8_to_wide_buf(cleanup_category_label(item.category), di->item.pszText, di->item.cchTextMax);
                break;
            case 2:
                format_size_wide(item.allocated_size, di->item.pszText, static_cast<size_t>(di->item.cchTextMax));
                break;
            case 3:
                format_u32_grouped(item.file_count, di->item.pszText, static_cast<size_t>(di->item.cchTextMax));
                break;
            case 4:
                utf8_to_wide_buf(deletion_safety_label(item.safety), di->item.pszText, di->item.cchTextMax);
                break;
            case 5:
                utf8_to_wide_buf(item.reason, di->item.pszText, di->item.cchTextMax);
                break;
            default:
                di->item.pszText[0] = L'\0';
                break;
        }
    }
}

LRESULT DiskAnalyzerWindow::on_cleanup_customdraw(NMLVCUSTOMDRAW* cd) {
    switch (cd->nmcd.dwDrawStage) {
        case CDDS_PREPAINT:
            return CDRF_NOTIFYITEMDRAW;
        case CDDS_ITEMPREPAINT:
            return CDRF_NOTIFYSUBITEMDRAW;
        case CDDS_ITEMPREPAINT | CDDS_SUBITEM: {
            const int row = static_cast<int>(cd->nmcd.dwItemSpec);
            const int col = cd->iSubItem;
            if (!tree_ || row < 0 || static_cast<size_t>(row) >= cleanup_filtered_.size()) {
                return CDRF_DODEFAULT;
            }
            const CleanupItem& item = cleanup_report_.items[cleanup_filtered_[static_cast<size_t>(row)]];
            const bool selected = (ListView_GetItemState(lv_cleanup_, row, LVIS_SELECTED) & LVIS_SELECTED) != 0;
            const COLORREF bg_col = selected ? theme_.sel_bg : ((row & 1) ? theme_.row_alt : theme_.bg);

            cd->clrTextBk = bg_col;
            if (col == 4) {
                switch (item.safety) {
                    case DeletionSafety::Safe:
                        cd->clrText = theme_.dark ? RGB(74, 222, 128) : RGB(22, 163, 74);
                        break;
                    case DeletionSafety::Caution:
                        cd->clrText = theme_.dark ? RGB(251, 191, 36) : RGB(217, 119, 6);
                        break;
                    case DeletionSafety::CriticalProtected:
                    case DeletionSafety::ReadOnlyBlocked:
                        cd->clrText = theme_.dark ? RGB(248, 113, 113) : RGB(220, 38, 38);
                        break;
                }
                return CDRF_NEWFONT;
            }
            cd->clrText = (col == 0 || col == 2) ? theme_.fg : theme_.muted;

            if (col == 0) {
                tree_->get_full_path(item.node_id, path_scratch_);
                disp_scratch_ = utf8_to_utf16(path_scratch_);
                draw_checkbox_cell(cd->nmcd.hdc, lv_cleanup_, row, bg_col,
                                   cleanup_checked_.contains(item.node_id), item.node_id, disp_scratch_);
                return CDRF_SKIPDEFAULT;
            }
            return CDRF_NEWFONT;
        }
    }
    return CDRF_DODEFAULT;
}

void DiskAnalyzerWindow::on_cleanup_click(const NMITEMACTIVATE* nmia) {
    if (!nmia) return;
    LVHITTESTINFO ht{};
    ht.pt = nmia->ptAction;
    ListView_SubItemHitTest(lv_cleanup_, &ht);
    if (ht.iItem < 0 || static_cast<size_t>(ht.iItem) >= cleanup_filtered_.size()) return;

    if (ht.iSubItem == 0) {
        RECT rc{};
        ListView_GetItemRect(lv_cleanup_, ht.iItem, &rc, LVIR_BOUNDS);
        if (ht.pt.x >= rc.left && ht.pt.x <= rc.left + scale_dpi(26, theme_.dpi)) {
            const u32 nid = cleanup_report_.items[cleanup_filtered_[static_cast<size_t>(ht.iItem)]].node_id;
            if (cleanup_checked_.contains(nid)) {
                cleanup_checked_.erase(nid);
            } else {
                cleanup_checked_.insert(nid);
            }
            ListView_RedrawItems(lv_cleanup_, ht.iItem, ht.iItem);
            update_cleanup_summary();
        }
    }
}

void DiskAnalyzerWindow::on_dups_getdispinfo(NMLVDISPINFOW* di) {
    const int row = di->item.iItem;
    if (!tree_ || row < 0 || static_cast<size_t>(row) >= dup_rows_.size()) return;
    const DupRow& dr = dup_rows_[static_cast<size_t>(row)];
    if (!tree_->is_alive(dr.node_id) || dr.group_idx >= dup_groups_.size()) {
        if (di->item.mask & LVIF_TEXT) di->item.pszText[0] = L'\0';
        return;
    }

    const DiskNode& dn = tree_->node(dr.node_id);
    const DuplicateGroup& grp = dup_groups_[dr.group_idx];

    if (di->item.mask & LVIF_IMAGE) {
        di->item.iImage = resolve_node_icon_index(dr.node_id);
    }

    if ((di->item.mask & LVIF_TEXT) && di->item.cchTextMax > 0) {
        switch (di->item.iSubItem) {
            case 0:
                utf8_to_wide_buf(tree_->name(dr.node_id), di->item.pszText, di->item.cchTextMax);
                break;
            case 1:
                tree_->get_full_path(dr.node_id, path_scratch_);
                utf8_to_wide_buf(path_scratch_, di->item.pszText, di->item.cchTextMax);
                break;
            case 2:
                format_size_wide(dn.allocated_size, di->item.pszText, static_cast<size_t>(di->item.cchTextMax));
                break;
            case 3:
                format_size_wide(grp.wasted_bytes, di->item.pszText, static_cast<size_t>(di->item.cchTextMax));
                break;
            case 4:
                format_filetime_wide(dn.mtime, di->item.pszText, static_cast<size_t>(di->item.cchTextMax));
                break;
            case 5:
                swprintf_s(di->item.pszText, static_cast<size_t>(di->item.cchTextMax),
                           L"#%u", dr.group_idx + 1);
                break;
            default:
                di->item.pszText[0] = L'\0';
                break;
        }
    }
}

LRESULT DiskAnalyzerWindow::on_dups_customdraw(NMLVCUSTOMDRAW* cd) {
    switch (cd->nmcd.dwDrawStage) {
        case CDDS_PREPAINT:
            return CDRF_NOTIFYITEMDRAW;
        case CDDS_ITEMPREPAINT:
            return CDRF_NOTIFYSUBITEMDRAW;
        case CDDS_ITEMPREPAINT | CDDS_SUBITEM: {
            const int row = static_cast<int>(cd->nmcd.dwItemSpec);
            const int col = cd->iSubItem;
            if (!tree_ || row < 0 || static_cast<size_t>(row) >= dup_rows_.size()) {
                return CDRF_DODEFAULT;
            }
            const DupRow& dr = dup_rows_[static_cast<size_t>(row)];
            const bool selected = (ListView_GetItemState(lv_dups_, row, LVIS_SELECTED) & LVIS_SELECTED) != 0;
            const COLORREF grp_alt_col = theme_.dark ? RGB(38, 42, 49) : RGB(240, 244, 250);
            const COLORREF bg_col = selected ? theme_.sel_bg : ((dr.group_idx & 1u) ? grp_alt_col : theme_.bg);

            cd->clrTextBk = bg_col;
            cd->clrText   = (col == 0 || col == 2) ? theme_.fg : theme_.muted;

            if (col == 0) {
                disp_scratch_ = utf8_to_utf16(tree_->name(dr.node_id));
                draw_checkbox_cell(cd->nmcd.hdc, lv_dups_, row, bg_col,
                                   dr.checked, dr.node_id, disp_scratch_);
                return CDRF_SKIPDEFAULT;
            }
            return CDRF_NEWFONT;
        }
    }
    return CDRF_DODEFAULT;
}

void DiskAnalyzerWindow::on_dups_click(const NMITEMACTIVATE* nmia) {
    if (!nmia) return;
    LVHITTESTINFO ht{};
    ht.pt = nmia->ptAction;
    ListView_SubItemHitTest(lv_dups_, &ht);
    if (ht.iItem < 0 || static_cast<size_t>(ht.iItem) >= dup_rows_.size()) return;

    if (ht.iSubItem == 0) {
        RECT rc{};
        ListView_GetItemRect(lv_dups_, ht.iItem, &rc, LVIR_BOUNDS);
        if (ht.pt.x >= rc.left && ht.pt.x <= rc.left + scale_dpi(26, theme_.dpi)) {
            dup_rows_[static_cast<size_t>(ht.iItem)].checked = !dup_rows_[static_cast<size_t>(ht.iItem)].checked;
            ListView_RedrawItems(lv_dups_, ht.iItem, ht.iItem);
            update_dup_status();
        }
    }
}

void DiskAnalyzerWindow::on_ext_getdispinfo(NMLVDISPINFOW* di) {
    const int row = di->item.iItem;
    if (!tree_ || row < 0 || static_cast<size_t>(row) >= tree_->ext_stats().size()) return;
    const ExtStat& st = tree_->ext_stats()[static_cast<size_t>(row)];

    if ((di->item.mask & LVIF_TEXT) && di->item.cchTextMax > 0) {
        switch (di->item.iSubItem) {
            case 0: {
                const std::string_view ext = tree_->ext_name(st.ext_id);
                if (ext.empty()) {
                    wcsncpy_s(di->item.pszText, static_cast<size_t>(di->item.cchTextMax), L"(无扩展名)", _TRUNCATE);
                } else {
                    const std::wstring wext = L"." + utf8_to_utf16(ext);
                    wcsncpy_s(di->item.pszText, static_cast<size_t>(di->item.cchTextMax), wext.c_str(), _TRUNCATE);
                }
                break;
            }
            case 1: {
                const DiskNode& rn = tree_->node(tree_->root_id());
                const bool use_logical = (rn.allocated_size == 0 && rn.logical_size > 0);
                const u64 denom = use_logical ? rn.logical_size : rn.allocated_size;
                const u64 num   = use_logical ? st.logical_size : st.allocated_size;
                const double pct = (denom > 0)
                    ? std::clamp(static_cast<double>(num) * 100.0 / static_cast<double>(denom), 0.0, 100.0)
                    : 0.0;
                swprintf_s(di->item.pszText, static_cast<size_t>(di->item.cchTextMax), L"%.1f%%", pct);
                break;
            }
            case 2:
                format_size_wide(st.allocated_size, di->item.pszText, static_cast<size_t>(di->item.cchTextMax));
                break;
            case 3:
                format_u32_grouped(st.file_count, di->item.pszText, static_cast<size_t>(di->item.cchTextMax));
                break;
            default:
                di->item.pszText[0] = L'\0';
                break;
        }
    }
}

LRESULT DiskAnalyzerWindow::on_ext_customdraw(NMLVCUSTOMDRAW* cd) {
    switch (cd->nmcd.dwDrawStage) {
        case CDDS_PREPAINT:
            return CDRF_NOTIFYITEMDRAW;
        case CDDS_ITEMPREPAINT:
            return CDRF_NOTIFYSUBITEMDRAW;
        case CDDS_ITEMPREPAINT | CDDS_SUBITEM: {
            const int row = static_cast<int>(cd->nmcd.dwItemSpec);
            const int col = cd->iSubItem;
            if (!tree_ || row < 0 || static_cast<size_t>(row) >= tree_->ext_stats().size()) {
                return CDRF_DODEFAULT;
            }
            const ExtStat& st = tree_->ext_stats()[static_cast<size_t>(row)];
            const bool is_active = (st.ext_id == active_ext_filter_);
            const bool selected  = (ListView_GetItemState(lv_ext_, row, LVIS_SELECTED) & LVIS_SELECTED) != 0;
            const COLORREF bg_col = is_active ? theme_.sel_bg
                                  : (selected ? blend_color(theme_.sel_bg, theme_.bg, 140)
                                              : ((row & 1) ? theme_.row_alt : theme_.bg));

            cd->clrTextBk = bg_col;
            cd->clrText   = (col == 0 || is_active) ? theme_.fg : theme_.muted;

            if (col == 0) {
                HDC hdc = cd->nmcd.hdc;
                const int dpi = theme_.dpi;
                RECT rc{};
                ListView_GetSubItemRect(lv_ext_, row, 0, LVIR_BOUNDS, &rc);
                rc.right = std::min<LONG>(rc.right, rc.left + ListView_GetColumnWidth(lv_ext_, 0));
                if (rc.right <= rc.left) return CDRF_SKIPDEFAULT;

                fill_solid_rect(hdc, rc, bg_col);

                const int sw_sz = scale_dpi(10, dpi);
                const int sw_x  = rc.left + scale_dpi(6, dpi);
                const int sw_y  = rc.top + std::max<int>(0, static_cast<int>((rc.bottom - rc.top) - sw_sz) / 2);
                RECT sw_rc{ sw_x, sw_y, sw_x + sw_sz, sw_y + sw_sz };
                const COLORREF swatch_col = rgb_from_u32(DiskTree::palette_rgb(st.color_idx, theme_.dark));
                fill_solid_rect(hdc, sw_rc, swatch_col);
                FrameRect(hdc, &sw_rc, br_border_);

                const int text_x = sw_rc.right + scale_dpi(6, dpi);
                if (text_x < rc.right - scale_dpi(2, dpi)) {
                    const std::string_view ext = tree_->ext_name(st.ext_id);
                    disp_scratch_ = ext.empty() ? L"(无扩展名)" : (L"." + utf8_to_utf16(ext));
                    HGDIOBJ old_font = SelectObject(hdc, is_active ? theme_.font_ui_bold : theme_.font_ui);
                    SetBkMode(hdc, TRANSPARENT);
                    SetTextColor(hdc, is_active ? theme_.accent : theme_.fg);
                    RECT trc{ text_x, rc.top, rc.right - scale_dpi(4, dpi), rc.bottom };
                    DrawTextW(hdc, disp_scratch_.c_str(), -1, &trc,
                              DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
                    SelectObject(hdc, old_font);
                }
                return CDRF_SKIPDEFAULT;
            }
            return CDRF_NEWFONT;
        }
    }
    return CDRF_DODEFAULT;
}

void DiskAnalyzerWindow::on_ext_click(const NMITEMACTIVATE* nmia) {
    if (!tree_ || !nmia) return;
    const int row = nmia->iItem;
    if (row < 0 || static_cast<size_t>(row) >= tree_->ext_stats().size()) return;

    const u16 ext_id = tree_->ext_stats()[static_cast<size_t>(row)].ext_id;
    if (active_ext_filter_ == ext_id) {
        active_ext_filter_ = TreemapControl::kNoExtHighlight;
        ListView_SetItemState(lv_ext_, row, 0, LVIS_SELECTED);
    } else {
        active_ext_filter_ = ext_id;
    }

    treemap_.set_highlight_ext(active_ext_filter_);
    update_breadcrumb_buttons();
    InvalidateRect(lv_ext_, nullptr, FALSE);
    InvalidateRect(hwnd_, &ext_hdr_rc_, FALSE);
}

void DiskAnalyzerWindow::on_ext_dblclick(const NMITEMACTIVATE* nmia) {
    if (!tree_ || !nmia) return;
    const int row = nmia->iItem;
    if (row < 0 || static_cast<size_t>(row) >= tree_->ext_stats().size()) return;

    const u16 ext_id = tree_->ext_stats()[static_cast<size_t>(row)].ext_id;
    const std::string_view ext = tree_->ext_name(ext_id);

    active_ext_filter_ = ext_id;
    treemap_.set_highlight_ext(active_ext_filter_);
    update_breadcrumb_buttons();
    InvalidateRect(lv_ext_, nullptr, FALSE);
    InvalidateRect(hwnd_, &ext_hdr_rc_, FALSE);

    const std::wstring wext = ext.empty() ? L"(无扩展名)" : utf8_to_utf16(ext);
    switch_tab(1);
    SetWindowTextW(edit_ext_filter_, wext.c_str());
    KillTimer(hwnd_, kTimerFileFilter);
    apply_file_filters();
    SetFocus(lv_files_);
}

void DiskAnalyzerWindow::on_command(int id, int code) {
    if (id == kIdComboTarget && code == CBN_SELCHANGE) {
        on_target_combo_changed();
        return;
    }

    if ((id == kIdEditFileFilter || id == kIdEditExtFilter) && code == EN_CHANGE) {
        SetTimer(hwnd_, kTimerFileFilter, 120, nullptr);
        return;
    }

    if (id == kIdComboFileMin && code == CBN_SELCHANGE) {
        apply_file_filters();
        return;
    }

    if (id == kIdComboCleanupCat && code == CBN_SELCHANGE) {
        apply_cleanup_filter();
        return;
    }

    switch (id) {
        case kIdBtnScan:
            start_scan();
            break;
        case kIdBtnRefresh:
            if (!scanning_.load()) refresh_targets(true);
            break;
        case kIdBtnExport:
            export_csv();
            break;
        case kIdBtnElevate:
            if (on_relaunch_admin_) on_relaunch_admin_();
            break;

        case kIdBtnCleanupSelAll:
            for (u32 idx : cleanup_filtered_) {
                const u32 nid = cleanup_report_.items[idx].node_id;
                if (tree_ && tree_->is_alive(nid)) cleanup_checked_.insert(nid);
            }
            InvalidateRect(lv_cleanup_, nullptr, FALSE);
            update_cleanup_summary();
            break;

        case kIdBtnCleanupSelNone:
            for (u32 idx : cleanup_filtered_) {
                cleanup_checked_.erase(cleanup_report_.items[idx].node_id);
            }
            InvalidateRect(lv_cleanup_, nullptr, FALSE);
            update_cleanup_summary();
            break;

        case kIdBtnCleanupRun: {
            if (!tree_) break;
            std::vector<u32> ids;
            for (u32 idx : cleanup_filtered_) {
                const u32 nid = cleanup_report_.items[idx].node_id;
                if (cleanup_checked_.contains(nid) && tree_->is_alive(nid)) {
                    ids.push_back(nid);
                }
            }
            if (ids.empty()) {
                ModalScope modal(*this);
                MessageBoxW(hwnd_, L"请先勾选需要清理的目录或文件。", L"清理建议", MB_ICONINFORMATION | MB_OK);
                break;
            }
            delete_nodes(std::move(ids), false);
            break;
        }

        case kIdBtnDupScan:
            start_dup_search();
            break;

        case kIdBtnDupAuto:
            apply_dup_keep_strategy();
            break;

        case kIdBtnDupDel: {
            if (!tree_) break;
            std::vector<u32> ids;
            for (const auto& r : dup_rows_) {
                if (r.checked && tree_->is_alive(r.node_id)) {
                    ids.push_back(r.node_id);
                }
            }
            if (ids.empty()) {
                ModalScope modal(*this);
                MessageBoxW(hwnd_, L"请先勾选要删除的重复副本（或点击“应用自动勾选”）。",
                            L"重复大文件", MB_ICONINFORMATION | MB_OK);
                break;
            }
            delete_nodes(std::move(ids), false);
            break;
        }

        case kIdBtnTmUp:
            if (tree_ && drill_root_ < tree_->node_count() && drill_root_ != tree_->root_id()) {
                const u32 p = tree_->node(drill_root_).parent;
                if (p != kInvalidId && tree_->is_alive(p)) {
                    drill_treemap_to(p);
                } else {
                    drill_treemap_to(tree_->root_id());
                }
            }
            break;

        case kIdBtnTmRoot:
            if (tree_ && tree_->is_alive(tree_->root_id())) {
                drill_treemap_to(tree_->root_id());
            }
            break;

        case kIdBtnTmClearExt:
            if (active_ext_filter_ != TreemapControl::kNoExtHighlight) {
                active_ext_filter_ = TreemapControl::kNoExtHighlight;
                treemap_.set_highlight_ext(TreemapControl::kNoExtHighlight);
                ListView_SetItemState(lv_ext_, -1, 0, LVIS_SELECTED);
                update_breadcrumb_buttons();
                InvalidateRect(lv_ext_, nullptr, FALSE);
                InvalidateRect(hwnd_, &ext_hdr_rc_, FALSE);
            }
            break;

        case kIdBtnTmToggle:
            treemap_visible_ = !treemap_visible_;
            SetWindowTextW(btn_tm_toggle_, treemap_visible_ ? L"隐藏树图" : L"显示树图");
            layout();
            InvalidateRect(hwnd_, nullptr, TRUE);
            break;

        default:
            break;
    }
}

LRESULT DiskAnalyzerWindow::on_notify(NMHDR* nm) {
    if (!nm) return 0;

    if (nm->idFrom == kIdTabMode && nm->code == TCN_SELCHANGE) {
        if (tab_mode_) switch_tab(TabCtrl_GetCurSel(tab_mode_));
        return 0;
    }

    if (nm->idFrom == kIdLvTree) {
        switch (nm->code) {
            case LVN_GETDISPINFOW: on_tree_getdispinfo(reinterpret_cast<NMLVDISPINFOW*>(nm)); return 0;
            case NM_CUSTOMDRAW:    return on_tree_customdraw(reinterpret_cast<NMLVCUSTOMDRAW*>(nm));
            case NM_CLICK:         on_tree_click(reinterpret_cast<NMITEMACTIVATE*>(nm)); return 0;
            case NM_DBLCLK:        on_tree_dblclick(reinterpret_cast<NMITEMACTIVATE*>(nm)); return 0;
            case LVN_KEYDOWN:      on_tree_keydown(reinterpret_cast<NMLVKEYDOWN*>(nm)); return 0;
            case NM_RCLICK: {
                const auto ids = get_list_selected_node_ids(lv_tree_, 0);
                if (!ids.empty()) {
                    POINT pt{};
                    GetCursorPos(&pt);
                    show_nodes_context_menu(ids, pt);
                }
                return 0;
            }
            case LVN_ITEMCHANGED: {
                auto* nmlv = reinterpret_cast<NMLISTVIEW*>(nm);
                if (!suppress_tree_sync_ && ((nmlv->uOldState ^ nmlv->uNewState) & LVIS_SELECTED) != 0 &&
                    (nmlv->uNewState & LVIS_SELECTED) != 0 && tree_ &&
                    nmlv->iItem >= 0 && static_cast<size_t>(nmlv->iItem) < tree_rows_.size()) {
                    const u32 nid = tree_rows_[static_cast<size_t>(nmlv->iItem)].node_id;
                    treemap_.set_selected_node(nid);
                    if (tree_->is_alive(nid)) {
                        tree_->get_full_path(nid, path_scratch_);
                        const DiskNode& dn = tree_->node(nid);
                        const u64 sz = (dn.allocated_size > 0) ? dn.allocated_size : dn.logical_size;
                        set_status_message(L"已选中: " + utf8_to_utf16(path_scratch_) + L" (" + format_size_wstr(sz) + L")");
                    }
                }
                return 0;
            }
        }
        return 0;
    }

    if (nm->idFrom == kIdLvFiles) {
        switch (nm->code) {
            case LVN_GETDISPINFOW: on_files_getdispinfo(reinterpret_cast<NMLVDISPINFOW*>(nm)); return 0;
            case NM_CUSTOMDRAW:    return on_files_customdraw(reinterpret_cast<NMLVCUSTOMDRAW*>(nm));
            case LVN_COLUMNCLICK:  on_files_column_click(reinterpret_cast<NMLISTVIEW*>(nm)->iSubItem); return 0;
            case NM_DBLCLK:        open_nodes(get_list_selected_node_ids(lv_files_, 1)); return 0;
            case NM_RCLICK: {
                const auto ids = get_list_selected_node_ids(lv_files_, 1);
                if (!ids.empty()) {
                    POINT pt{};
                    GetCursorPos(&pt);
                    show_nodes_context_menu(ids, pt);
                }
                return 0;
            }
            case LVN_ITEMCHANGED: {
                auto* nmlv = reinterpret_cast<NMLISTVIEW*>(nm);
                if (((nmlv->uOldState ^ nmlv->uNewState) & LVIS_SELECTED) != 0 &&
                    (nmlv->uNewState & LVIS_SELECTED) != 0 && tree_ &&
                    nmlv->iItem >= 0 && static_cast<size_t>(nmlv->iItem) < filtered_files_.size()) {
                    const u32 nid = filtered_files_[static_cast<size_t>(nmlv->iItem)];
                    treemap_.set_selected_node(nid);
                    if (tree_->is_alive(nid)) {
                        tree_->get_full_path(nid, path_scratch_);
                        set_status_message(L"已选中: " + utf8_to_utf16(path_scratch_) +
                                           L" (" + format_size_wstr(tree_->node(nid).allocated_size) + L")");
                    }
                }
                return 0;
            }
            case LVN_KEYDOWN:
                handle_list_common_keydown(1, lv_files_, reinterpret_cast<NMLVKEYDOWN*>(nm));
                return 0;
        }
        return 0;
    }

    if (nm->idFrom == kIdLvCleanup) {
        switch (nm->code) {
            case LVN_GETDISPINFOW: on_cleanup_getdispinfo(reinterpret_cast<NMLVDISPINFOW*>(nm)); return 0;
            case NM_CUSTOMDRAW:    return on_cleanup_customdraw(reinterpret_cast<NMLVCUSTOMDRAW*>(nm));
            case NM_CLICK:         on_cleanup_click(reinterpret_cast<NMITEMACTIVATE*>(nm)); return 0;
            case NM_DBLCLK:        open_nodes(get_list_selected_node_ids(lv_cleanup_, 2)); return 0;
            case NM_RCLICK: {
                const auto ids = get_list_selected_node_ids(lv_cleanup_, 2);
                if (!ids.empty()) {
                    POINT pt{};
                    GetCursorPos(&pt);
                    show_nodes_context_menu(ids, pt);
                }
                return 0;
            }
            case LVN_ITEMCHANGED: {
                auto* nmlv = reinterpret_cast<NMLISTVIEW*>(nm);
                if (((nmlv->uOldState ^ nmlv->uNewState) & LVIS_SELECTED) != 0 &&
                    (nmlv->uNewState & LVIS_SELECTED) != 0 && tree_ &&
                    nmlv->iItem >= 0 && static_cast<size_t>(nmlv->iItem) < cleanup_filtered_.size()) {
                    const CleanupItem& item = cleanup_report_.items[cleanup_filtered_[static_cast<size_t>(nmlv->iItem)]];
                    treemap_.set_selected_node(item.node_id);
                    if (tree_->is_alive(item.node_id)) {
                        tree_->get_full_path(item.node_id, path_scratch_);
                        set_status_message(L"已选中: " + utf8_to_utf16(path_scratch_) +
                                           L" (" + format_size_wstr(item.allocated_size) + L")");
                    }
                }
                return 0;
            }
            case LVN_KEYDOWN: {
                auto* kd = reinterpret_cast<NMLVKEYDOWN*>(nm);
                if (kd->wVKey == VK_SPACE) {
                    const auto ids = get_list_selected_node_ids(lv_cleanup_, 2);
                    if (!ids.empty()) {
                        bool all_checked = true;
                        for (u32 id : ids) {
                            if (!cleanup_checked_.contains(id)) {
                                all_checked = false;
                                break;
                            }
                        }
                        for (u32 id : ids) {
                            if (all_checked) cleanup_checked_.erase(id);
                            else cleanup_checked_.insert(id);
                        }
                        InvalidateRect(lv_cleanup_, nullptr, FALSE);
                        update_cleanup_summary();
                    }
                    return 0;
                }
                handle_list_common_keydown(2, lv_cleanup_, kd);
                return 0;
            }
        }
        return 0;
    }

    if (nm->idFrom == kIdLvDups) {
        switch (nm->code) {
            case LVN_GETDISPINFOW: on_dups_getdispinfo(reinterpret_cast<NMLVDISPINFOW*>(nm)); return 0;
            case NM_CUSTOMDRAW:    return on_dups_customdraw(reinterpret_cast<NMLVCUSTOMDRAW*>(nm));
            case NM_CLICK:         on_dups_click(reinterpret_cast<NMITEMACTIVATE*>(nm)); return 0;
            case NM_DBLCLK:        open_nodes(get_list_selected_node_ids(lv_dups_, 3)); return 0;
            case NM_RCLICK: {
                const auto ids = get_list_selected_node_ids(lv_dups_, 3);
                if (!ids.empty()) {
                    POINT pt{};
                    GetCursorPos(&pt);
                    show_nodes_context_menu(ids, pt);
                }
                return 0;
            }
            case LVN_ITEMCHANGED: {
                auto* nmlv = reinterpret_cast<NMLISTVIEW*>(nm);
                if (((nmlv->uOldState ^ nmlv->uNewState) & LVIS_SELECTED) != 0 &&
                    (nmlv->uNewState & LVIS_SELECTED) != 0 && tree_ &&
                    nmlv->iItem >= 0 && static_cast<size_t>(nmlv->iItem) < dup_rows_.size()) {
                    const u32 nid = dup_rows_[static_cast<size_t>(nmlv->iItem)].node_id;
                    treemap_.set_selected_node(nid);
                    if (tree_->is_alive(nid)) {
                        tree_->get_full_path(nid, path_scratch_);
                        set_status_message(L"已选中: " + utf8_to_utf16(path_scratch_) +
                                           L" (" + format_size_wstr(tree_->node(nid).allocated_size) + L")");
                    }
                }
                return 0;
            }
            case LVN_KEYDOWN: {
                auto* kd = reinterpret_cast<NMLVKEYDOWN*>(nm);
                if (kd->wVKey == VK_SPACE) {
                    std::vector<int> sel_rows;
                    int idx = -1;
                    bool all_checked = true;
                    while ((idx = ListView_GetNextItem(lv_dups_, idx, LVNI_SELECTED)) != -1) {
                        if (static_cast<size_t>(idx) < dup_rows_.size()) {
                            sel_rows.push_back(idx);
                            if (!dup_rows_[static_cast<size_t>(idx)].checked) all_checked = false;
                        }
                    }
                    if (!sel_rows.empty()) {
                        for (int r : sel_rows) dup_rows_[static_cast<size_t>(r)].checked = !all_checked;
                        InvalidateRect(lv_dups_, nullptr, FALSE);
                        update_dup_status();
                    }
                    return 0;
                }
                handle_list_common_keydown(3, lv_dups_, kd);
                return 0;
            }
        }
        return 0;
    }

    if (nm->idFrom == kIdLvExt) {
        switch (nm->code) {
            case LVN_GETDISPINFOW: on_ext_getdispinfo(reinterpret_cast<NMLVDISPINFOW*>(nm)); return 0;
            case NM_CUSTOMDRAW:    return on_ext_customdraw(reinterpret_cast<NMLVCUSTOMDRAW*>(nm));
            case NM_CLICK:         on_ext_click(reinterpret_cast<NMITEMACTIVATE*>(nm)); return 0;
            case NM_DBLCLK:        on_ext_dblclick(reinterpret_cast<NMITEMACTIVATE*>(nm)); return 0;
            case LVN_KEYDOWN: {
                auto* kd = reinterpret_cast<NMLVKEYDOWN*>(nm);
                const int row = ListView_GetNextItem(lv_ext_, -1, LVNI_SELECTED);
                if (row >= 0 && tree_ && static_cast<size_t>(row) < tree_->ext_stats().size()) {
                    if (kd->wVKey == VK_SPACE) {
                        NMITEMACTIVATE fake{};
                        fake.iItem = row;
                        on_ext_click(&fake);
                    } else if (kd->wVKey == VK_RETURN) {
                        NMITEMACTIVATE fake{};
                        fake.iItem = row;
                        on_ext_dblclick(&fake);
                    }
                }
                return 0;
            }
        }
        return 0;
    }

    return 0;
}

std::vector<u32> DiskAnalyzerWindow::get_list_selected_node_ids(HWND lv, int tab_idx) const {
    std::vector<u32> out;
    if (!tree_ || !lv) return out;
    int idx = -1;
    while ((idx = ListView_GetNextItem(lv, idx, LVNI_SELECTED)) != -1) {
        u32 nid = kInvalidId;
        switch (tab_idx) {
            case 0:
                if (static_cast<size_t>(idx) < tree_rows_.size()) nid = tree_rows_[static_cast<size_t>(idx)].node_id;
                break;
            case 1:
                if (static_cast<size_t>(idx) < filtered_files_.size()) nid = filtered_files_[static_cast<size_t>(idx)];
                break;
            case 2:
                if (static_cast<size_t>(idx) < cleanup_filtered_.size()) {
                    nid = cleanup_report_.items[cleanup_filtered_[static_cast<size_t>(idx)]].node_id;
                }
                break;
            case 3:
                if (static_cast<size_t>(idx) < dup_rows_.size()) nid = dup_rows_[static_cast<size_t>(idx)].node_id;
                break;
            default:
                break;
        }
        if (nid != kInvalidId && tree_->is_alive(nid)) {
            out.push_back(nid);
        }
        if (out.size() >= 10000) break;
    }
    return out;
}

std::vector<u32> DiskAnalyzerWindow::get_active_selected_node_ids() const {
    switch (active_tab_) {
        case 0: return get_list_selected_node_ids(lv_tree_, 0);
        case 1: return get_list_selected_node_ids(lv_files_, 1);
        case 2: return get_list_selected_node_ids(lv_cleanup_, 2);
        case 3: return get_list_selected_node_ids(lv_dups_, 3);
        default: return {};
    }
}

void DiskAnalyzerWindow::open_nodes(const std::vector<u32>& ids) {
    if (!tree_ || ids.empty()) return;
    for (u32 id : ids) {
        if (tree_->is_alive(id) && !tree_->node(id).is_virtual()) {
            shell::open_item(hwnd_, utf8_to_utf16(tree_->get_full_path_str(id)));
            break;
        }
    }
}

void DiskAnalyzerWindow::open_nodes_folders(const std::vector<u32>& ids) {
    if (!tree_ || ids.empty()) return;
    std::vector<std::wstring> paths;
    paths.reserve(ids.size());
    for (u32 id : ids) {
        if (tree_->is_alive(id) && !tree_->node(id).is_virtual()) {
            paths.push_back(utf8_to_utf16(tree_->get_full_path_str(id)));
        }
    }
    if (!paths.empty()) {
        shell::open_containing_folders(paths);
    }
}

void DiskAnalyzerWindow::copy_nodes_paths(const std::vector<u32>& ids) {
    if (!tree_ || ids.empty()) return;
    std::wstring joined;
    for (u32 id : ids) {
        if (!tree_->is_alive(id)) continue;
        if (!joined.empty()) joined += L"\r\n";
        joined += utf8_to_utf16(tree_->get_full_path_str(id));
    }
    if (!joined.empty()) {
        shell::copy_text_to_clipboard(hwnd_, joined);
        set_status_message(L"已复制 " + std::to_wstring(ids.size()) + L" 条完整路径到剪贴板");
    }
}

void DiskAnalyzerWindow::show_nodes_context_menu(const std::vector<u32>& ids, POINT screen_pt) {
    if (!tree_ || ids.empty()) return;

    ModalScope modal(*this);
    const u64 orig_tree_gen = tree_gen_;

    std::vector<u32> valid_ids;
    std::vector<std::wstring> real_wpaths;
    std::vector<u32> real_ids;
    valid_ids.reserve(ids.size());
    for (u32 id : ids) {
        if (!tree_->is_alive(id)) continue;
        valid_ids.push_back(id);
        if (!tree_->node(id).is_virtual()) {
            real_ids.push_back(id);
            real_wpaths.push_back(utf8_to_utf16(tree_->get_full_path_str(id)));
        }
    }
    if (valid_ids.empty()) return;

    HMENU pm = CreatePopupMenu();
    if (!pm) return;

    const bool has_real = !real_wpaths.empty();
    const bool single_dir = (valid_ids.size() == 1 && tree_->node(valid_ids[0]).is_dir() && !tree_->node(valid_ids[0]).is_virtual());
    const UINT real_flag = has_real ? MF_ENABLED : MF_GRAYED;

    AppendMenuW(pm, MF_STRING | real_flag, kCtxOpen,       L"打开(&O)\tEnter");
    AppendMenuW(pm, MF_STRING | real_flag, kCtxOpenFolder, L"打开所在文件夹(&P)\tCtrl+Enter");
    if (on_search_in_main_) {
        AppendMenuW(pm, MF_STRING | real_flag, kCtxSearchInMain, L"在 HyperSearch 中搜索此目录(&S)");
    }
    if (single_dir) {
        AppendMenuW(pm, MF_STRING, kCtxDrillTreemap, L"在树图中下钻到此处(&D)");
    }
    AppendMenuW(pm, MF_STRING, kCtxCopyPath, L"复制完整路径(&C)\tCtrl+Shift+C");
    AppendMenuW(pm, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(pm, MF_STRING | real_flag, kCtxDelRecycle,   L"删除到回收站(&R)\tDel");
    AppendMenuW(pm, MF_STRING | real_flag, kCtxDelPermanent, L"永久删除(&X)\tShift+Del");
    AppendMenuW(pm, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(pm, MF_STRING | real_flag, kCtxExplorerMenu, L"Explorer 原生右键菜单(&E)...");

    const UINT cmd = TrackPopupMenu(pm, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_LEFTALIGN,
                                    screen_pt.x, screen_pt.y, 0, hwnd_, nullptr);
    DestroyMenu(pm);

    if (closing_.load(std::memory_order_relaxed) || !hwnd_ || !tree_ || tree_gen_ != orig_tree_gen) {
        return;
    }

    switch (cmd) {
        case kCtxOpen:
            open_nodes(real_ids);
            break;
        case kCtxOpenFolder:
            open_nodes_folders(real_ids);
            break;
        case kCtxSearchInMain:
            if (on_search_in_main_ && !real_ids.empty()) {
                const u32 target_id = real_ids[0];
                const DiskNode& dn = tree_->node(target_id);
                const u32 dir_id = dn.is_dir() ? target_id
                    : ((dn.parent != kInvalidId && tree_->is_alive(dn.parent)) ? dn.parent : tree_->root_id());
                std::string dir_path = tree_->get_full_path_str(dir_id);
                if (!dir_path.empty() && dir_path.back() != '\\') {
                    dir_path.push_back('\\');
                }
                const bool needs_quote = (dir_path.find(' ') != std::string::npos ||
                                          dir_path.find('|') != std::string::npos ||
                                          dir_path.find('<') != std::string::npos ||
                                          dir_path.find('>') != std::string::npos);
                std::string query = needs_quote ? ("\"" + dir_path + "\" ") : (dir_path + " ");
                on_search_in_main_(query);
            }
            break;
        case kCtxDrillTreemap:
            if (single_dir) drill_treemap_to(valid_ids[0]);
            break;
        case kCtxCopyPath:
            copy_nodes_paths(valid_ids);
            break;
        case kCtxDelRecycle:
            delete_nodes(real_ids, false);
            break;
        case kCtxDelPermanent:
            delete_nodes(real_ids, true);
            break;
        case kCtxExplorerMenu:
            if (!real_wpaths.empty()) {
                shell::show_context_menu(hwnd_, screen_pt, real_wpaths);
                if (closing_.load(std::memory_order_relaxed) || !hwnd_ || !tree_ || tree_gen_ != orig_tree_gen) {
                    return;
                }
                u64 freed = 0;
                u32 removed = 0;
                for (size_t i = 0; i < real_ids.size(); ++i) {
                    if (tree_ && tree_->is_alive(real_ids[i]) && !shell::path_exists_on_disk(real_wpaths[i])) {
                        const DeletionDelta d = tree_->mark_deleted(real_ids[i]);
                        freed += d.allocated_freed;
                        ++removed;
                    }
                }
                if (removed > 0) {
                    refresh_views_after_tree_mutation();
                    set_status_message(L"已同步 Explorer 删除 · 释放 " + format_size_wstr(freed));
                }
            }
            break;
        default:
            break;
    }
}

void DiskAnalyzerWindow::delete_nodes(std::vector<u32> ids, bool permanent) {
    if (!tree_ || ids.empty()) return;

    ModalScope modal(*this);
    const u64 orig_tree_gen = tree_gen_;

    // 1. Filter to alive nodes and remove duplicate IDs
    std::unordered_set<u32> id_set;
    std::vector<u32> unique_alive;
    unique_alive.reserve(ids.size());
    for (u32 id : ids) {
        if (id < tree_->node_count() && tree_->is_alive(id) && id_set.insert(id).second) {
            unique_alive.push_back(id);
        }
    }
    if (unique_alive.empty()) return;

    // 2. Deduplicate nested selections: keep only highest selected ancestor
    std::vector<u32> top_ids;
    top_ids.reserve(unique_alive.size());
    for (u32 id : unique_alive) {
        bool has_selected_ancestor = false;
        u32 p = tree_->node(id).parent;
        u32 guard = 0;
        while (p != kInvalidId && p < tree_->node_count() && guard < tree_->node_count()) {
            if (id_set.contains(p)) {
                has_selected_ancestor = true;
                break;
            }
            if (p == tree_->root_id()) break;
            p = tree_->node(p).parent;
            ++guard;
        }
        if (!has_selected_ancestor) {
            top_ids.push_back(id);
        }
    }

    // 3. Safety assessment
    struct DeleteCandidate {
        u32            node_id;
        std::wstring   wpath;
        DeletionSafety safety;
        u64            alloc_bytes;
    };
    std::vector<DeleteCandidate> candidates;
    std::vector<std::wstring>    blocked_paths;
    std::vector<std::wstring>    critical_paths;
    bool has_caution = false;
    u64  total_alloc = 0;

    for (u32 id : top_ids) {
        const std::string full_utf8 = tree_->get_full_path_str(id);
        const std::wstring wpath = utf8_to_utf16(full_utf8);
        const DeletionSafety safety = (id == tree_->root_id())
            ? DeletionSafety::ReadOnlyBlocked
            : assess_deletion_safety(full_utf8, tree_->node(id).flags);

        if (safety == DeletionSafety::ReadOnlyBlocked) {
            blocked_paths.push_back(wpath);
            continue;
        }
        if (safety == DeletionSafety::CriticalProtected) {
            critical_paths.push_back(wpath);
        } else if (safety == DeletionSafety::Caution) {
            has_caution = true;
        }
        const u64 alloc = tree_->node(id).allocated_size;
        total_alloc += alloc;
        candidates.push_back(DeleteCandidate{ id, wpath, safety, alloc });
    }

    if (!blocked_paths.empty()) {
        std::wstring msg = L"以下受保护的系统项、盘符根目录或虚拟占位项禁止删除，已自动跳过：\n\n";
        const size_t lim = std::min<size_t>(blocked_paths.size(), 5);
        for (size_t i = 0; i < lim; ++i) {
            msg += L"• " + blocked_paths[i] + L"\n";
        }
        if (blocked_paths.size() > 5) {
            msg += L"... 等共 " + std::to_wstring(blocked_paths.size()) + L" 项\n";
        }
        MessageBoxW(hwnd_, msg.c_str(), L"受保护的系统项无法删除", MB_ICONERROR | MB_OK);
        if (closing_.load(std::memory_order_relaxed) || !hwnd_ || !tree_ || tree_gen_ != orig_tree_gen) {
            return;
        }
        if (candidates.empty()) return;
    }

    if (candidates.empty()) return;

    if (!critical_paths.empty()) {
        std::wstring msg = L"警告：所选项目中包含受 Windows 关键保护的系统文件/目录！\n删除可能导致系统不稳定或无法启动。\n\n";
        const size_t lim = std::min<size_t>(critical_paths.size(), 5);
        for (size_t i = 0; i < lim; ++i) {
            msg += L"• " + critical_paths[i] + L"\n";
        }
        if (critical_paths.size() > 5) {
            msg += L"... 等共 " + std::to_wstring(critical_paths.size()) + L" 项受保护项\n";
        }
        msg += L"\n本次共计 " + std::to_wstring(candidates.size()) + L" 项，预计释放 " +
               format_size_wstr(total_alloc) + L"。\n确定仍要继续吗？";
        if (MessageBoxW(hwnd_, msg.c_str(), L"系统关键保护警告",
                        MB_ICONWARNING | MB_YESNO | MB_DEFBUTTON2) != IDYES) {
            return;
        }
        if (closing_.load(std::memory_order_relaxed) || !hwnd_ || !tree_ || tree_gen_ != orig_tree_gen) {
            return;
        }
    }

    if (permanent) {
        std::wstring msg = L"警告：即将永久删除以下 " + std::to_wstring(candidates.size()) +
                           L" 项（共 " + format_size_wstr(total_alloc) + L"）。\n"
                           L"永久删除不会进入回收站，数据将无法恢复！\n\n";
        const size_t lim = std::min<size_t>(candidates.size(), 5);
        for (size_t i = 0; i < lim; ++i) {
            msg += L"• " + candidates[i].wpath + L"\n";
        }
        if (candidates.size() > 5) {
            msg += L"... 等共 " + std::to_wstring(candidates.size()) + L" 项\n";
        }
        msg += L"\n确定要永久删除吗？";
        if (MessageBoxW(hwnd_, msg.c_str(), L"永久删除确认",
                        MB_ICONWARNING | MB_YESNO | MB_DEFBUTTON2) != IDYES) {
            return;
        }
        if (closing_.load(std::memory_order_relaxed) || !hwnd_ || !tree_ || tree_gen_ != orig_tree_gen) {
            return;
        }
    } else if (has_caution && critical_paths.empty()) {
        const std::wstring msg = L"所选项目包含需要谨慎核实的目录/文件（如 .git、应用配置或用户根目录）。\n\n"
                                 L"共 " + std::to_wstring(candidates.size()) + L" 项 (" +
                                 format_size_wstr(total_alloc) + L")，确定移动到回收站吗？";
        if (MessageBoxW(hwnd_, msg.c_str(), L"请确认删除到回收站",
                        MB_ICONQUESTION | MB_YESNO | MB_DEFBUTTON2) != IDYES) {
            return;
        }
        if (closing_.load(std::memory_order_relaxed) || !hwnd_ || !tree_ || tree_gen_ != orig_tree_gen) {
            return;
        }
    }

    // 4. Execute Shell deletion (drive $Recycle.Bin roots use SHEmptyRecycleBinW)
    std::vector<DeleteCandidate> normal_candidates;
    std::vector<std::wstring>    normal_wpaths;
    struct RecycleCandidate {
        u32     node_id;
        wchar_t drive_letter;
    };
    std::vector<RecycleCandidate> recycle_candidates;

    normal_candidates.reserve(candidates.size());
    normal_wpaths.reserve(candidates.size());
    for (const auto& c : candidates) {
        wchar_t drv = L'\0';
        if (is_drive_recycle_bin_root(c.wpath, drv)) {
            recycle_candidates.push_back(RecycleCandidate{ c.node_id, drv });
        } else {
            normal_wpaths.push_back(c.wpath);
            normal_candidates.push_back(c);
        }
    }

    bool normal_op_ok = false;
    if (!normal_wpaths.empty()) {
        normal_op_ok = permanent
            ? shell::permanent_delete_files(hwnd_, normal_wpaths)
            : shell::recycle_files(hwnd_, normal_wpaths);
    }

    bool empty_ok = false;
    if (!recycle_candidates.empty() && !closing_.load(std::memory_order_relaxed) && hwnd_) {
        for (const auto& rc : recycle_candidates) {
            if (shell::empty_recycle_bin(hwnd_, rc.drive_letter)) {
                empty_ok = true;
            }
        }
    }

    const bool op_ok = normal_op_ok || empty_ok;

    if (closing_.load(std::memory_order_relaxed) || !hwnd_ || !tree_ || tree_gen_ != orig_tree_gen) {
        return;
    }

    // 5. Verify each path on disk before deducting from DiskTree
    u64 total_freed = 0;
    u32 deleted_count = 0;
    u32 failed_count = 0;
    for (const auto& c : normal_candidates) {
        if (!shell::path_exists_on_disk(c.wpath)) {
            const DeletionDelta d = tree_->mark_deleted(c.node_id);
            total_freed += d.allocated_freed;
            ++deleted_count;
        } else {
            ++failed_count;
        }
    }

    for (const auto& rc : recycle_candidates) {
        if (rc.node_id >= tree_->node_count() || !tree_->is_alive(rc.node_id)) continue;
        std::vector<u32> stack;
        for (u32 cid : tree_->children_of(rc.node_id)) {
            if (cid < tree_->node_count() && tree_->is_alive(cid)) {
                stack.push_back(cid);
            }
        }
        u32 rb_deleted = 0;
        u32 rb_failed = 0;
        while (!stack.empty()) {
            const u32 cid = stack.back();
            stack.pop_back();
            if (cid >= tree_->node_count() || !tree_->is_alive(cid)) continue;

            const std::wstring child_wpath = utf8_to_utf16(tree_->get_full_path_str(cid));
            if (!shell::path_exists_on_disk(child_wpath)) {
                const DeletionDelta d = tree_->mark_deleted(cid);
                total_freed += d.allocated_freed;
                if (d.files_removed > 0 || d.folders_removed > 0) {
                    ++rb_deleted;
                }
            } else if (tree_->node(cid).is_dir()) {
                for (u32 grand_cid : tree_->children_of(cid)) {
                    if (grand_cid < tree_->node_count() && tree_->is_alive(grand_cid)) {
                        stack.push_back(grand_cid);
                    }
                }
            } else {
                const std::string_view nm = tree_->name(cid);
                const bool is_desktop_ini = (nm.size() == 11 && _strnicmp(nm.data(), "desktop.ini", 11) == 0);
                if (!is_desktop_ini) {
                    ++rb_failed;
                }
            }
        }
        deleted_count += rb_deleted;
        failed_count += rb_failed;
    }

    // 6. Refresh all views immediately without rescanning disk
    if (deleted_count > 0) {
        refresh_views_after_tree_mutation();
        std::wstring st = L"已删除 " + std::to_wstring(deleted_count) + L" 项 · 已释放 " +
                          format_size_wstr(total_freed);
        if (failed_count > 0) {
            st += L" · " + std::to_wstring(failed_count) + L" 项被占用或无权限未删除";
        }
        set_status_message(st);
    } else if (!op_ok) {
        set_status_message(L"已取消删除操作");
    } else if (failed_count > 0) {
        set_status_message(std::to_wstring(failed_count) + L" 项被占用或无权限，未能删除");
    } else if (!recycle_candidates.empty()) {
        set_status_message(L"回收站已清空");
    }
}

void DiskAnalyzerWindow::export_csv() {
    if (!tree_) return;

    ModalScope modal(*this);
    const u64 orig_tree_gen = tree_gen_;

    wchar_t file_buf[MAX_PATH] = L"disk_analysis.csv";
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = hwnd_;
    ofn.lpstrFilter = L"CSV 文件 (*.csv)\0*.csv\0所有文件 (*.*)\0*.*\0";
    ofn.lpstrFile = file_buf;
    ofn.nMaxFile = MAX_PATH;
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    ofn.lpstrDefExt = L"csv";
    if (!GetSaveFileNameW(&ofn)) return;

    if (closing_.load(std::memory_order_relaxed) || !hwnd_ || !tree_ || tree_gen_ != orig_tree_gen) {
        return;
    }

    bool ok = false;
    switch (active_tab_) {
        case 0:
            ok = tree_->export_tree_csv(file_buf, drill_root_);
            break;
        case 1:
            ok = tree_->export_nodes_csv(file_buf, filtered_files_);
            break;
        case 2: {
            std::vector<u32> ids;
            ids.reserve(cleanup_filtered_.size());
            for (u32 idx : cleanup_filtered_) {
                ids.push_back(cleanup_report_.items[idx].node_id);
            }
            ok = tree_->export_nodes_csv(file_buf, ids);
            break;
        }
        case 3: {
            std::vector<u32> ids;
            ids.reserve(dup_rows_.size());
            for (const auto& r : dup_rows_) {
                ids.push_back(r.node_id);
            }
            ok = tree_->export_nodes_csv(file_buf, ids);
            break;
        }
        default:
            break;
    }

    if (ok) {
        set_status_message(std::wstring(L"已导出 CSV: ") + file_buf);
    } else {
        MessageBoxW(hwnd_, L"导出 CSV 失败，请检查目标路径写入权限。", L"导出 CSV", MB_ICONERROR | MB_OK);
    }
}

bool DiskAnalyzerWindow::handle_accelerator(const MSG& msg) {
    if (!hwnd_ || !IsWindow(hwnd_) || modal_depth_ > 0) return false;
    if (msg.hwnd != hwnd_ && !IsChild(hwnd_, msg.hwnd)) return false;
    if (msg.message != WM_KEYDOWN && msg.message != WM_SYSKEYDOWN) return false;

    const bool ctrl  = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
    const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
    const bool alt   = (GetKeyState(VK_MENU) & 0x8000) != 0;
    HWND focus = GetFocus();
    const bool editing_filter = (focus == edit_file_filter_ || focus == edit_ext_filter_);

    if (editing_filter) {
        if (msg.wParam == VK_RETURN) {
            KillTimer(hwnd_, kTimerFileFilter);
            apply_file_filters();
            return true;
        }
        if (msg.wParam == VK_DOWN) {
            SetFocus(lv_files_);
            if (!filtered_files_.empty() && ListView_GetSelectedCount(lv_files_) == 0) {
                ListView_SetItemState(lv_files_, 0, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
            }
            return true;
        }
        if (ctrl && !shift && !alt && msg.wParam == 'A') {
            SendMessageW(focus, EM_SETSEL, 0, -1);
            return true;
        }
    }

    if (ctrl && shift && !alt && msg.wParam == 'C') {
        copy_nodes_paths(get_active_selected_node_ids());
        return true;
    }
    if (ctrl && !shift && !alt && msg.wParam == 'S') {
        export_csv();
        return true;
    }
    if (ctrl && !shift && !alt && msg.wParam == 'F') {
        switch_tab(1);
        SetFocus(edit_file_filter_);
        SendMessageW(edit_file_filter_, EM_SETSEL, 0, -1);
        return true;
    }
    if (!ctrl && !shift && !alt && msg.wParam == VK_F5) {
        if (!scanning_.load()) start_scan();
        return true;
    }
    if (ctrl && !shift && !alt && msg.wParam == 'W') {
        PostMessageW(hwnd_, WM_CLOSE, 0, 0);
        return true;
    }
    if (alt && !ctrl && msg.wParam == VK_RETURN) {
        const auto ids = get_active_selected_node_ids();
        if (!ids.empty() && tree_ && tree_->is_alive(ids[0]) && !tree_->node(ids[0]).is_virtual()) {
            shell::show_properties(hwnd_, utf8_to_utf16(tree_->get_full_path_str(ids[0])));
            return true;
        }
    }
    if (!ctrl && !shift && !alt && msg.wParam == VK_ESCAPE && !editing_filter) {
        if (scanning_.load()) {
            cancel_scan();
            return true;
        }
        if (dup_running_.load()) {
            dup_cancel_.store(true);
            if (lbl_dup_status_) SetWindowTextW(lbl_dup_status_, L"正在停止查重...");
            return true;
        }
        if (active_ext_filter_ != TreemapControl::kNoExtHighlight) {
            on_command(kIdBtnTmClearExt, BN_CLICKED);
            return true;
        }
    }

    return false;
}

LRESULT CALLBACK DiskAnalyzerWindow::tab_subclass_proc(
    HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR uid, DWORD_PTR ref_data) {
    auto* self = reinterpret_cast<DiskAnalyzerWindow*>(ref_data);
    if (msg == WM_NCDESTROY) {
        RemoveWindowSubclass(hwnd, tab_subclass_proc, uid);
        return DefSubclassProc(hwnd, msg, wp, lp);
    }
    if (!self) return DefSubclassProc(hwnd, msg, wp, lp);

    if (msg == WM_ERASEBKGND) {
        return 1;
    }
    if (msg == WM_PAINT) {
        PAINTSTRUCT ps{};
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT rc{};
        GetClientRect(hwnd, &rc);
        const int cw = rc.right - rc.left;
        const int ch = rc.bottom - rc.top;
        if (cw > 0 && ch > 0) {
            HDC mem_dc = CreateCompatibleDC(hdc);
            HBITMAP mem_bmp = CreateCompatibleBitmap(hdc, cw, ch);
            HGDIOBJ old_bmp = SelectObject(mem_dc, mem_bmp);

            fill_solid_rect(mem_dc, rc, self->theme_.surface);
            RECT bot_line{ rc.left, rc.bottom - 1, rc.right, rc.bottom };
            fill_solid_rect(mem_dc, bot_line, self->theme_.border);

            const int cur_sel = TabCtrl_GetCurSel(hwnd);
            const int count   = TabCtrl_GetItemCount(hwnd);
            const int dpi     = self->theme_.dpi;
            SetBkMode(mem_dc, TRANSPARENT);

            for (int i = 0; i < count; ++i) {
                RECT tr{};
                if (!TabCtrl_GetItemRect(hwnd, i, &tr)) continue;
                const bool sel = (i == cur_sel);
                if (sel) {
                    RECT fill_rc{ tr.left, tr.top, tr.right, rc.bottom };
                    fill_solid_rect(mem_dc, fill_rc, self->theme_.bg);

                    RECT top_b{ tr.left, tr.top, tr.right, tr.top + 1 };
                    RECT left_b{ tr.left, tr.top, tr.left + 1, rc.bottom };
                    RECT right_b{ tr.right - 1, tr.top, tr.right, rc.bottom };
                    fill_solid_rect(mem_dc, top_b, self->theme_.border);
                    fill_solid_rect(mem_dc, left_b, self->theme_.border);
                    fill_solid_rect(mem_dc, right_b, self->theme_.border);

                    const int bar_h = std::max(2, scale_dpi(2, dpi));
                    RECT accent_rc{ tr.left + 1, rc.bottom - bar_h, tr.right - 1, rc.bottom };
                    fill_solid_rect(mem_dc, accent_rc, self->theme_.accent);
                }

                wchar_t label[64]{};
                TCITEMW ti{};
                ti.mask = TCIF_TEXT;
                ti.pszText = label;
                ti.cchTextMax = _countof(label);
                TabCtrl_GetItem(hwnd, i, &ti);

                HGDIOBJ old_font = SelectObject(mem_dc, sel ? self->theme_.font_ui_bold : self->theme_.font_ui);
                SetTextColor(mem_dc, sel ? self->theme_.fg : self->theme_.muted);
                DrawTextW(mem_dc, label, -1, &tr, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                SelectObject(mem_dc, old_font);
            }

            BitBlt(hdc, 0, 0, cw, ch, mem_dc, 0, 0, SRCCOPY);
            SelectObject(mem_dc, old_bmp);
            DeleteObject(mem_bmp);
            DeleteDC(mem_dc);
        }
        EndPaint(hwnd, &ps);
        return 0;
    }

    return DefSubclassProc(hwnd, msg, wp, lp);
}

LRESULT CALLBACK DiskAnalyzerWindow::wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* self = reinterpret_cast<DiskAnalyzerWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        self = static_cast<DiskAnalyzerWindow*>(cs->lpCreateParams);
        if (self) self->hwnd_ = hwnd;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    }
    if (!self) return DefWindowProcW(hwnd, msg, wp, lp);

    switch (msg) {
        case WM_GETMINMAXINFO: {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lp);
            mmi->ptMinTrackSize.x = scale_dpi(780, self->theme_.dpi);
            mmi->ptMinTrackSize.y = scale_dpi(500, self->theme_.dpi);
            return 0;
        }

        case WM_SIZE:
            self->layout();
            return 0;

        case WM_DPICHANGED: {
            const int old_dpi = self->theme_.dpi;
            const int new_dpi = static_cast<int>(HIWORD(wp));
            self->theme_.dpi = (new_dpi > 0) ? new_dpi : 96;
            self->rescale_columns(old_dpi, self->theme_.dpi);
            self->apply_theme(self->theme_.dark);
            const RECT* suggested = reinterpret_cast<const RECT*>(lp);
            if (suggested) {
                SetWindowPos(hwnd, nullptr,
                             suggested->left, suggested->top,
                             suggested->right - suggested->left,
                             suggested->bottom - suggested->top,
                             SWP_NOZORDER | SWP_NOACTIVATE);
            }
            return 0;
        }

        case WM_ERASEBKGND:
            return 1;

        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC hdc = BeginPaint(hwnd, &ps);
            self->paint(hdc);
            EndPaint(hwnd, &ps);
            return 0;
        }

        case WM_CTLCOLORSTATIC: {
            HDC hdc = reinterpret_cast<HDC>(wp);
            SetTextColor(hdc, self->theme_.fg);
            SetBkColor(hdc, self->theme_.surface);
            return reinterpret_cast<LRESULT>(self->theme_.br_surface);
        }

        case WM_CTLCOLOREDIT:
        case WM_CTLCOLORLISTBOX: {
            HDC hdc = reinterpret_cast<HDC>(wp);
            SetTextColor(hdc, self->theme_.fg);
            SetBkColor(hdc, self->theme_.bg);
            return reinterpret_cast<LRESULT>(self->theme_.br_bg);
        }

        case WM_SETCURSOR:
            if (LOWORD(lp) == HTCLIENT) {
                POINT pt{};
                if (GetCursorPos(&pt) && ScreenToClient(hwnd, &pt)) {
                    if (PtInRect(&self->v_splitter_rc_, pt)) {
                        SetCursor(LoadCursorW(nullptr, IDC_SIZEWE));
                        return TRUE;
                    }
                    if (self->treemap_visible_ && PtInRect(&self->h_splitter_rc_, pt)) {
                        SetCursor(LoadCursorW(nullptr, IDC_SIZENS));
                        return TRUE;
                    }
                }
            }
            break;

        case WM_LBUTTONDOWN: {
            const POINT pt{ static_cast<int>(static_cast<short>(LOWORD(lp))),
                            static_cast<int>(static_cast<short>(HIWORD(lp))) };
            if (PtInRect(&self->v_splitter_rc_, pt)) {
                self->dragging_v_ = true;
                SetCapture(hwnd);
                InvalidateRect(hwnd, &self->v_splitter_rc_, FALSE);
                return 0;
            }
            if (self->treemap_visible_ && PtInRect(&self->h_splitter_rc_, pt)) {
                self->dragging_h_ = true;
                SetCapture(hwnd);
                InvalidateRect(hwnd, &self->h_splitter_rc_, FALSE);
                return 0;
            }
            break;
        }

        case WM_MOUSEMOVE:
            if (self->dragging_v_ || self->dragging_h_) {
                RECT crc{};
                GetClientRect(hwnd, &crc);
                const int W = std::max(1, static_cast<int>(crc.right - crc.left));
                const int dpi = self->theme_.dpi;
                const int pad = scale_dpi(8, dpi);
                const int x = static_cast<int>(static_cast<short>(LOWORD(lp)));
                const int y = static_cast<int>(static_cast<short>(HIWORD(lp)));

                if (self->dragging_v_) {
                    const float ratio = static_cast<float>(W - pad - x) / static_cast<float>(W);
                    self->ext_split_ratio_ = std::clamp(ratio, 0.16f, 0.45f);
                    self->layout();
                    InvalidateRect(hwnd, nullptr, FALSE);
                } else if (self->dragging_h_) {
                    const int work_top    = self->cap_bar_rc_.bottom + scale_dpi(6, dpi);
                    const int work_bottom = std::max(work_top + 1, static_cast<int>(self->status_rc_.top) - scale_dpi(2, dpi));
                    const float ratio = static_cast<float>(work_bottom - y) / static_cast<float>(work_bottom - work_top);
                    self->treemap_split_ratio_ = std::clamp(ratio, 0.18f, 0.65f);
                    self->layout();
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            }
            break;

        case WM_LBUTTONUP:
        case WM_CAPTURECHANGED:
            if (self->dragging_v_ || self->dragging_h_) {
                self->dragging_v_ = false;
                self->dragging_h_ = false;
                if (msg == WM_LBUTTONUP) ReleaseCapture();
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            break;

        case WM_COMMAND:
            self->on_command(LOWORD(wp), HIWORD(wp));
            return 0;

        case WM_NOTIFY:
            return self->on_notify(reinterpret_cast<NMHDR*>(lp));

        case WM_TIMER:
            if (wp == kTimerFileFilter) {
                KillTimer(hwnd, kTimerFileFilter);
                self->apply_file_filters();
                return 0;
            }
            if (wp == kTimerScanAnim) {
                if (self->scanning_.load()) {
                    ++self->scan_anim_step_;
                    InvalidateRect(hwnd, &self->cap_bar_rc_, FALSE);
                } else {
                    KillTimer(hwnd, kTimerScanAnim);
                }
                return 0;
            }
            break;

        case WM_DA_ICON_READY:
            for (HWND lv : { self->lv_tree_, self->lv_files_, self->lv_cleanup_, self->lv_dups_ }) {
                if (lv && IsWindowVisible(lv)) InvalidateRect(lv, nullptr, FALSE);
            }
            return 0;

        case WM_DA_SCAN_PROGRESS:
            if (self->scanning_.load(std::memory_order_acquire)) {
                InvalidateRect(hwnd, &self->cap_bar_rc_, FALSE);
            }
            return 0;

        case WM_DA_SCAN_DONE:
            self->on_scan_done(static_cast<u64>(lp));
            return 0;

        case WM_DA_DUP_PROGRESS:
            if (self->dup_running_.load(std::memory_order_acquire)) {
                self->update_dup_status();
            }
            return 0;

        case WM_DA_DUP_DONE:
            self->on_dup_done(static_cast<u64>(lp));
            return 0;

        case WM_CLOSE:
            DestroyWindow(hwnd);
            return 0;

        case WM_DESTROY: {
            self->closing_.store(true);
            self->scan_gen_.fetch_add(1, std::memory_order_acq_rel);
            self->dup_gen_.fetch_add(1, std::memory_order_acq_rel);
            self->scan_cancel_.store(true);
            self->dup_cancel_.store(true);
            self->has_deferred_scan_done_ = false;
            KillTimer(hwnd, kTimerFileFilter);
            KillTimer(hwnd, kTimerScanAnim);
            if (self->scan_thread_.joinable()) self->scan_thread_.join();
            if (self->dup_thread_.joinable()) self->dup_thread_.join();
            self->icon_cache_.stop();
            self->treemap_.set_theme(nullptr);
            self->treemap_.set_data(nullptr, kInvalidId);
            self->treemap_.destroy();
            self->hwnd_ = nullptr;
            auto cb = self->on_closed_;
            if (!self->in_destructor_ && self->modal_depth_ == 0 && cb) {
                cb();
            }
            return 0;
        }

        case WM_NCDESTROY:
            self->free_custom_gdi();
            free_theme_palette(self->theme_);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
            self->hwnd_ = nullptr;
            return 0;

        default:
            break;
    }

    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace hs

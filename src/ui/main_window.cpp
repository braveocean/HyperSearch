#include "ui/main_window.h"
#include "core/simd_search.h"
#include "core/utf8.h"
#include "index/db_persistence.h"
#include "ntfs/mft_raw_reader.h"
#include "ntfs/usn_enum_reader.h"
#include "ntfs/dir_scanner.h"
#include "ui/shell_integration.h"
#include "ui/batch_rename_dialog.h"
#include "ui/options_dialog.h"
#include "ui/update_dialog.h"

#include <uxtheme.h>
#include <commdlg.h>
#include <algorithm>
#include <chrono>
#include <cstdio>

namespace hs {

namespace {

constexpr wchar_t kMainWndClass[] = L"HyperSearchMainWindowClass";

// Control & Menu Command IDs
constexpr int kIdEditSearch      = 1001;
constexpr int kIdBtnCase         = 1002;
constexpr int kIdBtnWord         = 1003;
constexpr int kIdBtnPath         = 1004;
constexpr int kIdBtnRegex        = 1005;
constexpr int kIdBtnPinyin       = 1006;
constexpr int kIdComboFilter     = 1007;
constexpr int kIdBtnPreview      = 1008;
constexpr int kIdListView        = 1009;
constexpr int kIdStatusBar       = 1010;

constexpr int kCmdFileExportCsv  = 2001;
constexpr int kCmdFileSaveDb     = 2002;
constexpr int kCmdFileElevate    = 2003;
constexpr int kCmdFileExit       = 2004;

constexpr int kCmdEditCopyPath   = 2101;
constexpr int kCmdEditCopyName   = 2102;
constexpr int kCmdEditCopyFiles  = 2103;
constexpr int kCmdEditSelectAll  = 2104;
constexpr int kCmdEditRename     = 2105;
constexpr int kCmdEditDelete     = 2106;

constexpr int kCmdViewPreview    = 2201;
constexpr int kCmdViewTheme      = 2202;
constexpr int kCmdViewDensity    = 2203;

constexpr int kCmdSearchCase     = 2301;
constexpr int kCmdSearchWord     = 2302;
constexpr int kCmdSearchPath     = 2303;
constexpr int kCmdSearchRegex    = 2304;
constexpr int kCmdSearchPinyin   = 2305;

constexpr int kCmdBmToday        = 2401;
constexpr int kCmdBmLarge        = 2402;
constexpr int kCmdBmCode         = 2403;
constexpr int kCmdBmDoc          = 2404;
constexpr int kCmdBmPic          = 2405;
constexpr int kCmdBmClear        = 2406;

constexpr int kCmdToolsAutoStart = 2500;
constexpr int kCmdToolsRebuild   = 2501;
constexpr int kCmdToolsOpenDbDir = 2502;
constexpr int kCmdToolsOptions   = 2503;

constexpr int kCmdHelpUpdate     = 2601;
constexpr int kCmdHelpAbout      = 2602;

constexpr int kCmdTrayShow       = 2701;
constexpr int kCmdTrayAutoStart  = 2702;
constexpr int kCmdTrayOptions    = 2703;
constexpr int kCmdTrayUpdate     = 2704;
constexpr int kCmdTrayExit       = 2705;

// Convert UTF-8 byte span into UTF-16 character span for GDI DrawText highlighting
std::pair<int, int> utf8_span_to_utf16_span(std::string_view utf8, MatchSpan sp) {
    if (sp.start >= utf8.size() || sp.length == 0) return { 0, 0 };
    const size_t s8 = sp.start;
    const size_t e8 = std::min<size_t>(utf8.size(), s8 + sp.length);
    const int wstart = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(s8), nullptr, 0);
    const int wlen   = MultiByteToWideChar(CP_UTF8, 0, utf8.data() + s8, static_cast<int>(e8 - s8), nullptr, 0);
    return { wstart, wlen };
}

} // namespace

MainWindow::MainWindow() {
    query_engine_ = std::make_unique<QueryEngine>(db_);
}

MainWindow::~MainWindow() {
    shutting_down_.store(true);
    cancel_index_.store(true);
    query_req_cv_.notify_all();
    fs_monitor_.stop();
    icon_cache_.stop();
    if (query_thread_.joinable()) query_thread_.join();
    if (index_thread_.joinable()) index_thread_.join();
    if (update_check_thread_.joinable()) update_check_thread_.join();
    remove_tray_icon();
    free_theme_palette(theme_);
}

bool MainWindow::create(HINSTANCE hinst, int show_cmd, bool start_minimized) {
    hinst_ = hinst;
    settings_ = load_app_settings();
    search_opts_.use_pinyin = settings_.default_pinyin;

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = hinst;
    wc.hIcon = LoadIconW(hinst, MAKEINTRESOURCEW(1));
    wc.hIconSm = wc.hIcon;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = nullptr;
    wc.lpszClassName = kMainWndClass;
    RegisterClassExW(&wc);

    const int dpi = static_cast<int>(GetDpiForSystem());
    init_theme_palette(theme_, is_system_dark_mode(), dpi);

    const int W = scale_dpi(1140, dpi);
    const int H = scale_dpi(700, dpi);
    const int sx = (GetSystemMetrics(SM_CXSCREEN) - W) / 2;
    const int sy = (GetSystemMetrics(SM_CYSCREEN) - H) / 2;

    create_menus();

    hwnd_ = CreateWindowExW(
        0, kMainWndClass, L"HyperSearch",
        WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
        sx, sy, W, H, nullptr, menu_bar_, hinst, this);
    if (!hwnd_) return false;

    create_controls();
    apply_theme(theme_.dark);
    setup_tray_icon();

    // Global hotkey: Alt+Space to summon/hide HyperSearch instantly from anywhere!
    RegisterHotKey(hwnd_, kHotkeyIdToggle, MOD_ALT | MOD_NOREPEAT, VK_SPACE);

    icon_cache_.start(hwnd_, WM_ICON_READY);
    ListView_SetImageList(listview_, icon_cache_.system_image_list(), LVSIL_SMALL);

    query_thread_ = std::thread(&MainWindow::query_worker_loop, this);

    if (start_minimized && tray_added_) {
        ShowWindow(hwnd_, SW_HIDE);
    } else {
        ShowWindow(hwnd_, show_cmd);
        UpdateWindow(hwnd_);
        SetFocus(edit_search_);
    }

    start_indexing(false);
    if (settings_.check_updates) {
        start_silent_update_check();
    }
    return true;
}

void MainWindow::create_menus() {
    menu_bar_ = CreateMenu();

    HMENU mFile = CreatePopupMenu();
    AppendMenuW(mFile, MF_STRING, kCmdFileExportCsv, L"导出搜索结果为 CSV...\tCtrl+S");
    AppendMenuW(mFile, MF_STRING, kCmdFileSaveDb,    L"立即保存索引快照 (.db)");
    AppendMenuW(mFile, MF_SEPARATOR, 0, nullptr);
    if (!is_process_elevated()) {
        AppendMenuW(mFile, MF_STRING, kCmdFileElevate, L"以管理员重启 (开启 Raw $MFT 极速模式)...");
        AppendMenuW(mFile, MF_SEPARATOR, 0, nullptr);
    }
    AppendMenuW(mFile, MF_STRING, kCmdFileExit, L"退出 HyperSearch\tCtrl+Q");
    AppendMenuW(menu_bar_, MF_POPUP, reinterpret_cast<UINT_PTR>(mFile), L"文件(&F)");

    HMENU mEdit = CreatePopupMenu();
    AppendMenuW(mEdit, MF_STRING, kCmdEditCopyPath,  L"复制完整路径\tCtrl+Shift+C");
    AppendMenuW(mEdit, MF_STRING, kCmdEditCopyName,  L"复制文件名");
    AppendMenuW(mEdit, MF_STRING, kCmdEditCopyFiles, L"复制文件对象\tCtrl+C");
    AppendMenuW(mEdit, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(mEdit, MF_STRING, kCmdEditSelectAll, L"全选\tCtrl+A");
    AppendMenuW(mEdit, MF_STRING, kCmdEditRename,    L"重命名 / 批量重命名...\tF2");
    AppendMenuW(mEdit, MF_STRING, kCmdEditDelete,    L"删除到回收站\tDel");
    AppendMenuW(menu_bar_, MF_POPUP, reinterpret_cast<UINT_PTR>(mEdit), L"编辑(&E)");

    HMENU mView = CreatePopupMenu();
    AppendMenuW(mView, MF_STRING | (settings_.show_preview_pane ? MF_CHECKED : MF_UNCHECKED),
                kCmdViewPreview, L"右侧快速预览窗格\tAlt+P");
    AppendMenuW(mView, MF_STRING, kCmdViewTheme,   L"切换深色 / 浅色主题");
    AppendMenuW(mView, MF_STRING, kCmdViewDensity, L"切换行高密度 (高密度 / 舒适)");
    AppendMenuW(menu_bar_, MF_POPUP, reinterpret_cast<UINT_PTR>(mView), L"视图(&V)");

    HMENU mSearch = CreatePopupMenu();
    AppendMenuW(mSearch, MF_STRING, kCmdSearchCase,   L"区分大小写 (Aa)\tCtrl+I");
    AppendMenuW(mSearch, MF_STRING, kCmdSearchWord,   L"全字匹配 (ab)\tCtrl+B");
    AppendMenuW(mSearch, MF_STRING, kCmdSearchPath,   L"匹配完整路径 (\\)\tCtrl+U");
    AppendMenuW(mSearch, MF_STRING, kCmdSearchRegex,  L"正则表达式 (.*)\tCtrl+R");
    AppendMenuW(mSearch, MF_STRING | (settings_.default_pinyin ? MF_CHECKED : MF_UNCHECKED),
                kCmdSearchPinyin, L"中文拼音首字母匹配 (拼)");
    AppendMenuW(menu_bar_, MF_POPUP, reinterpret_cast<UINT_PTR>(mSearch), L"搜索(&S)");

    HMENU mBm = CreatePopupMenu();
    AppendMenuW(mBm, MF_STRING, kCmdBmToday, L"今日修改文件 (dm:today)");
    AppendMenuW(mBm, MF_STRING, kCmdBmLarge, L"大文件 > 50 MB (size:>50mb)");
    AppendMenuW(mBm, MF_STRING, kCmdBmCode,  L"源码文件 (code:)");
    AppendMenuW(mBm, MF_STRING, kCmdBmDoc,   L"办公文档 (doc:)");
    AppendMenuW(mBm, MF_STRING, kCmdBmPic,   L"图片素材 (pic:)");
    AppendMenuW(mBm, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(mBm, MF_STRING, kCmdBmClear, L"清空搜索条件\tEsc");
    AppendMenuW(menu_bar_, MF_POPUP, reinterpret_cast<UINT_PTR>(mBm), L"书签(&B)");

    HMENU mTools = CreatePopupMenu();
    AppendMenuW(mTools, MF_STRING | (settings_.auto_start ? MF_CHECKED : MF_UNCHECKED),
                kCmdToolsAutoStart, L"随系统自动启动 (开机后台托盘)");
    AppendMenuW(mTools, MF_STRING, kCmdToolsOptions,   L"选项(&O)...\tCtrl+,");
    AppendMenuW(mTools, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(mTools, MF_STRING, kCmdToolsRebuild,   L"强制重建全盘索引\tF5");
    AppendMenuW(mTools, MF_STRING, kCmdToolsOpenDbDir, L"打开本地索引快照目录");
    AppendMenuW(menu_bar_, MF_POPUP, reinterpret_cast<UINT_PTR>(mTools), L"工具(&T)");

    HMENU mHelp = CreatePopupMenu();
    AppendMenuW(mHelp, MF_STRING, kCmdHelpUpdate, L"检查更新 (GitHub Releases)...");
    AppendMenuW(mHelp, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(mHelp, MF_STRING, kCmdHelpAbout,  L"关于 HyperSearch");
    AppendMenuW(menu_bar_, MF_POPUP, reinterpret_cast<UINT_PTR>(mHelp), L"帮助(&H)");
}

void MainWindow::create_controls() {
    edit_search_ = CreateWindowExW(
        WS_EX_CLIENTEDGE, L"EDIT", L"",
        WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL | WS_TABSTOP,
        0, 0, 400, 28, hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdEditSearch)), hinst_, nullptr);
    SendMessageW(edit_search_, EM_SETCUEBANNER, TRUE,
                 reinterpret_cast<LPARAM>(L"瞬间搜索全盘文件… 支持 空格(与) |(或) !(非) ext: size: dm: folder: regex: 拼音首字母"));
    SetWindowSubclass(edit_search_, search_edit_proc, 1, reinterpret_cast<DWORD_PTR>(this));

    auto make_toggle = [&](int id, const wchar_t* text, bool checked) -> HWND {
        HWND b = CreateWindowExW(
            0, L"BUTTON", text,
            WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX | BS_PUSHLIKE,
            0, 0, 34, 28, hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), hinst_, nullptr);
        SendMessageW(b, BM_SETCHECK, checked ? BST_CHECKED : BST_UNCHECKED, 0);
        return b;
    };

    btn_case_   = make_toggle(kIdBtnCase,   L"Aa", false);
    btn_word_   = make_toggle(kIdBtnWord,   L"ab", false);
    btn_path_   = make_toggle(kIdBtnPath,   L"\\", false);
    btn_regex_  = make_toggle(kIdBtnRegex,  L".*", false);
    btn_pinyin_ = make_toggle(kIdBtnPinyin, L"拼", settings_.default_pinyin);

    combo_filter_ = CreateWindowExW(
        0, L"COMBOBOX", L"",
        WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL,
        0, 0, 128, 220, hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdComboFilter)), hinst_, nullptr);
    const wchar_t* filters[] = {
        L"过滤器: 全部", L"代码 (code)", L"仅文件夹", L"文档 (doc)",
        L"图片 (pic)", L"视频 (video)", L"音频 (audio)", L"压缩包 (zip)", L"可执行 (exe)"
    };
    for (const wchar_t* f : filters) {
        SendMessageW(combo_filter_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(f));
    }
    SendMessageW(combo_filter_, CB_SETCURSEL, 0, 0);

    btn_preview_ = make_toggle(kIdBtnPreview, L"预览", settings_.show_preview_pane);

    listview_ = CreateWindowExW(
        0, WC_LISTVIEWW, L"",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | LVS_REPORT | LVS_OWNERDATA | LVS_SHOWSELALWAYS,
        0, 0, 600, 400, hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdListView)), hinst_, nullptr);

    ListView_SetExtendedListViewStyle(
        listview_,
        LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_HEADERDRAGDROP | LVS_EX_INFOTIP);

    struct ColDef { const wchar_t* title; int width; int fmt; };
    const ColDef cols[] = {
        { L"名称",     scale_dpi(280, theme_.dpi), LVCFMT_LEFT  },
        { L"路径",     scale_dpi(340, theme_.dpi), LVCFMT_LEFT  },
        { L"大小",     scale_dpi(96,  theme_.dpi), LVCFMT_RIGHT },
        { L"修改日期", scale_dpi(134, theme_.dpi), LVCFMT_RIGHT },
        { L"扩展名",   scale_dpi(72,  theme_.dpi), LVCFMT_LEFT  },
    };
    for (int i = 0; i < 5; ++i) {
        LVCOLUMNW c{};
        c.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_FMT;
        c.pszText = const_cast<LPWSTR>(cols[i].title);
        c.cx = cols[i].width;
        c.fmt = cols[i].fmt;
        ListView_InsertColumn(listview_, i, &c);
    }

    preview_pane_.create(hwnd_, hinst_, &theme_);
    preview_pane_.show(settings_.show_preview_pane);

    statusbar_ = CreateWindowExW(
        0, STATUSCLASSNAMEW, L"",
        WS_CHILD | WS_VISIBLE | SBARS_SIZEGRIP,
        0, 0, 0, 0, hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdStatusBar)), hinst_, nullptr);

    update_sort_arrows();
    layout();
}

void MainWindow::sync_toolbar_heights(int bar_h) {
    if (!combo_filter_) return;
    // Windows CBS_DROPDOWNLIST ignores MoveWindow height for its closed box;
    // set CB_SETITEMHEIGHT(-1, ...) and refine against actual measured GetWindowRect height
    // so the ComboBox matches search edit & toggle buttons to the exact pixel at every DPI!
    const int edge_est = GetSystemMetrics(SM_CYEDGE) * 2 + 2;
    int item_h = std::max(14, bar_h - edge_est);
    SendMessageW(combo_filter_, CB_SETITEMHEIGHT, static_cast<WPARAM>(-1), item_h);

    RECT crc{};
    GetWindowRect(combo_filter_, &crc);
    const int actual_h = crc.bottom - crc.top;
    if (actual_h > 0 && actual_h != bar_h) {
        item_h = std::max(12, item_h + (bar_h - actual_h));
        SendMessageW(combo_filter_, CB_SETITEMHEIGHT, static_cast<WPARAM>(-1), item_h);
    }
    // Comfortable dropdown item row height
    SendMessageW(combo_filter_, CB_SETITEMHEIGHT, 0, scale_dpi(22, theme_.dpi));
}

void MainWindow::apply_theme(bool dark) {
    init_theme_palette(theme_, dark, theme_.dpi);
    apply_dark_titlebar(hwnd_, dark);

    const wchar_t* theme_name = dark ? L"DarkMode_Explorer" : L"Explorer";
    SetWindowTheme(listview_, theme_name, nullptr);
    SetWindowTheme(combo_filter_, dark ? L"DarkMode_CFD" : L"Explorer", nullptr);
    SetWindowTheme(edit_search_, dark ? L"DarkMode_CFD" : L"Explorer", nullptr);

    ListView_SetBkColor(listview_, theme_.bg);
    ListView_SetTextBkColor(listview_, theme_.bg);
    ListView_SetTextColor(listview_, theme_.fg);

    HWND hdr = ListView_GetHeader(listview_);
    if (hdr) SetWindowTheme(hdr, dark ? L"DarkMode_ItemsView" : L"Explorer", nullptr);

    for (HWND c : { edit_search_, btn_case_, btn_word_, btn_path_, btn_regex_,
                    btn_pinyin_, combo_filter_, btn_preview_, listview_, statusbar_ }) {
        SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(theme_.font_ui), TRUE);
    }

    sync_toolbar_heights(scale_dpi(30, theme_.dpi));
    layout();

    preview_pane_.set_theme(&theme_);
    InvalidateRect(hwnd_, nullptr, TRUE);
    InvalidateRect(listview_, nullptr, TRUE);
}

void MainWindow::layout() {
    if (!hwnd_ || !listview_) return;
    RECT rc{};
    GetClientRect(hwnd_, &rc);
    const int W = rc.right - rc.left;
    const int H = rc.bottom - rc.top;

    const int pad = scale_dpi(6, theme_.dpi);
    const int bar_h = scale_dpi(30, theme_.dpi);
    const int top_h = bar_h + pad * 2;

    SendMessageW(statusbar_, WM_SIZE, 0, 0);
    RECT sb_rc{};
    GetWindowRect(statusbar_, &sb_rc);
    const int sb_h = sb_rc.bottom - sb_rc.top;

    // Status bar parts (generous width for USN Raw MFT + event counter!)
    const int w_part3 = scale_dpi(135, theme_.dpi);
    const int w_part2 = scale_dpi(220, theme_.dpi);
    const int w_part1 = scale_dpi(165, theme_.dpi);
    int parts[4] = {
        std::max(scale_dpi(200, theme_.dpi), W - (w_part1 + w_part2 + w_part3)),
        std::max(scale_dpi(340, theme_.dpi), W - (w_part2 + w_part3)),
        std::max(scale_dpi(500, theme_.dpi), W - w_part3),
        -1
    };
    SendMessageW(statusbar_, SB_SETPARTS, 4, reinterpret_cast<LPARAM>(parts));

    // Top search bar controls right-to-left (all strictly aligned at y = pad, height = bar_h)
    const int btn_w = scale_dpi(32, theme_.dpi);
    const int gap   = scale_dpi(4, theme_.dpi);
    const int prev_w = scale_dpi(54, theme_.dpi);
    const int flt_w  = scale_dpi(132, theme_.dpi);

    int rx = W - pad;
    rx -= prev_w;
    MoveWindow(btn_preview_, rx, pad, prev_w, bar_h, TRUE);
    rx -= gap + flt_w;
    MoveWindow(combo_filter_, rx, pad, flt_w, scale_dpi(240, theme_.dpi), TRUE);
    sync_toolbar_heights(bar_h);

    HWND toggles[] = { btn_pinyin_, btn_regex_, btn_path_, btn_word_, btn_case_ };
    for (HWND b : toggles) {
        rx -= gap + btn_w;
        MoveWindow(b, rx, pad, btn_w, bar_h, TRUE);
    }

    const int edit_w = std::max(120, rx - gap - pad);
    MoveWindow(edit_search_, pad, pad, edit_w, bar_h, TRUE);

    // Body: ListView + optional PreviewPane
    const int body_y = top_h;
    const int body_h = std::max(50, H - top_h - sb_h);
    const int prev_pane_w = (preview_pane_.is_visible() && W > scale_dpi(700, theme_.dpi))
        ? scale_dpi(300, theme_.dpi) : 0;

    MoveWindow(listview_, 0, body_y, W - prev_pane_w, body_h, TRUE);
    if (prev_pane_w > 0) {
        preview_pane_.set_bounds(W - prev_pane_w, body_y, prev_pane_w, body_h);
    }
}

void MainWindow::setup_tray_icon() {
    nid_.cbSize = sizeof(nid_);
    nid_.hWnd = hwnd_;
    nid_.uID = 1;
    nid_.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    nid_.uCallbackMessage = WM_TRAY_ICON;
    nid_.hIcon = LoadIconW(hinst_, MAKEINTRESOURCEW(1));
    wcscpy_s(nid_.szTip, L"HyperSearch (Alt+Space 快捷唤起)");
    tray_added_ = (Shell_NotifyIconW(NIM_ADD, &nid_) != FALSE);
}

void MainWindow::remove_tray_icon() {
    if (tray_added_) {
        Shell_NotifyIconW(NIM_DELETE, &nid_);
        tray_added_ = false;
    }
}

void MainWindow::start_indexing(bool force_rebuild) {
    if (indexing_.exchange(true)) return;
    cancel_index_.store(false);
    fs_monitor_.stop();
    if (index_thread_.joinable()) index_thread_.join();

    index_status_text_ = force_rebuild ? L"正在强制重建全盘索引..." : L"正在加载索引快照...";
    update_status_bar();

    index_thread_ = std::thread([this, force_rebuild]() {
        const auto t0 = std::chrono::steady_clock::now();
        enable_volume_privileges();
        const std::wstring db_path = DbPersistence::default_db_path();

        bool loaded_from_db = false;
        if (!force_rebuild && DbPersistence::load(db_, db_path)) {
            // Attempt USN offline delta catch-up for every NTFS volume
            bool all_ok = true;
            std::vector<VolumeInfo> vols = db_.volumes();
            for (auto& v : vols) {
                if (v.is_ntfs && v.usn_journal_id != 0) {
                    std::vector<FsChangeEvent> delta;
                    i64 last_usn = v.next_usn;
                    if (catch_up_usn_journal(v, last_usn, delta)) {
                        if (!delta.empty()) {
                            db_.apply_changes(delta, v.volume_id, last_usn);
                        }
                    } else if (is_process_elevated()) {
                        all_ok = false;
                        break;
                    }
                }
            }
            if (all_ok && db_.total_live_count() > 0) {
                loaded_from_db = true;
                for (const auto& v : db_.volumes()) {
                    if (v.used_raw_mft) used_raw_mft_ = true;
                }
            }
        }

        if (!loaded_from_db) {
            auto vols = enumerate_local_volumes(false);
            const bool elevated = is_process_elevated();
            std::vector<RawScanResult> scans(vols.size());
            std::vector<std::thread> vol_threads;

            for (size_t i = 0; i < vols.size(); ++i) {
                vol_threads.emplace_back([&, i]() {
                    const auto& v = vols[i];
                    auto prog_cb = [&](const ScanProgress& sp) {
                        if (!shutting_down_.load()) {
                            PostMessageW(hwnd_, WM_INDEX_PROGRESS,
                                         static_cast<WPARAM>(sp.drive_letter),
                                         static_cast<LPARAM>(sp.records_scanned));
                        }
                    };

                    if (v.is_ntfs && elevated) {
                        scans[i] = MftRawReader::scan_volume(v, prog_cb, &cancel_index_);
                        if (!scans[i].success) {
                            scans[i] = UsnEnumReader::scan_volume(v, prog_cb, &cancel_index_);
                        }
                    }
                    if (!scans[i].success) {
                        scans[i] = DirScanner::scan_root(v, 0, prog_cb, &cancel_index_);
                    }
                });
            }
            for (auto& t : vol_threads) t.join();

            if (!cancel_index_.load()) {
                used_raw_mft_ = false;
                for (const auto& sc : scans) {
                    if (sc.success && sc.volume.used_raw_mft) used_raw_mft_ = true;
                }
                db_.build_from_scans(std::move(scans));
                DbPersistence::save(db_, db_path);
            }
        }

        const auto t1 = std::chrono::steady_clock::now();
        last_index_ms_ = std::chrono::duration<double, std::milli>(t1 - t0).count();
        indexing_.store(false);

        if (!shutting_down_.load()) {
            // Start real-time USN / ReadDirectoryChangesW monitor
            fs_monitor_.start(db_.volumes(), [this](const std::vector<FsChangeEvent>& batch,
                                                    u8 vol_id, i64 latest_usn) {
                const u32 n = db_.apply_changes(batch, vol_id, latest_usn);
                if (n > 0 && !shutting_down_.load()) {
                    usn_event_count_.fetch_add(n, std::memory_order_relaxed);
                    PostMessageW(hwnd_, WM_USN_UPDATED, n, 0);
                }
            });
            PostMessageW(hwnd_, WM_INDEX_READY, loaded_from_db ? 1 : 0, 0);
        }
    });
}

void MainWindow::schedule_query() {
    const u64 gen = query_gen_.fetch_add(1, std::memory_order_acq_rel) + 1;
    {
        std::lock_guard<std::mutex> lk(query_req_mtx_);
        pending_query_ = current_query_utf8_;
        pending_opts_  = search_opts_;
        pending_sort_  = sort_spec_;
        pending_gen_   = gen;
    }
    query_req_cv_.notify_one();
}

void MainWindow::query_worker_loop() {
    u64 last_ran_gen = 0;
    while (!shutting_down_.load(std::memory_order_relaxed)) {
        std::string q;
        SearchOptions opts;
        SortSpec sort;
        u64 gen = 0;
        {
            std::unique_lock<std::mutex> lk(query_req_mtx_);
            query_req_cv_.wait(lk, [&] {
                return shutting_down_.load() || pending_gen_ != last_ran_gen;
            });
            if (shutting_down_.load()) break;
            q    = pending_query_;
            opts = pending_opts_;
            sort = pending_sort_;
            gen  = pending_gen_;
        }
        last_ran_gen = gen;

        QueryResult qr = query_engine_->execute(q, opts, sort, &query_gen_, gen);
        if (qr.cancelled || shutting_down_.load()) continue;

        {
            std::lock_guard<std::mutex> lk(query_out_mtx_);
            ready_result_ = std::move(qr);
            ready_gen_ = gen;
        }
        PostMessageW(hwnd_, WM_QUERY_DONE, 0, static_cast<LPARAM>(gen));
    }
}

void MainWindow::apply_query_result(QueryResult&& qr) {
    displayed_ = std::move(qr);
    ListView_SetItemCountEx(listview_, static_cast<int>(displayed_.entries.size()), LVSICF_NOSCROLL);
    ListView_EnsureVisible(listview_, 0, FALSE);
    InvalidateRect(listview_, nullptr, FALSE);
    update_window_title();
    update_status_bar();
    if (preview_pane_.is_visible()) {
        preview_pane_.update_selection(db_, get_selected_entries());
    }
}

void MainWindow::start_silent_update_check() {
    update_check_thread_ = std::thread([this]() {
        // Delay 2s so startup indexing & UI get 100% priority
        for (int i = 0; i < 20 && !shutting_down_.load(); ++i) Sleep(100);
        if (shutting_down_.load()) return;

        ReleaseInfo rel = SelfUpdater::check_latest_release();
        if (!shutting_down_.load() && rel.found && rel.update_available) {
            available_release_ = std::move(rel);
            PostMessageW(hwnd_, WM_UPDATE_AVAILABLE, 0, 0);
        }
    });
}

void MainWindow::update_window_title() {
    std::wstring title;
    if (!current_query_utf8_.empty()) {
        title = utf8_to_utf16(current_query_utf8_) + L" - HyperSearch";
    } else {
        title = L"HyperSearch v" HS_VERSION_STR;
    }
    if (has_update_banner_) {
        title += L"  [发现新版本 " + utf8_to_utf16(available_release_.tag_name) + L"]";
    }
    SetWindowTextW(hwnd_, title.c_str());
}

void MainWindow::update_status_bar() {
    if (!statusbar_) return;

    // Part 0: Object count & selection
    std::wstring p0;
    if (indexing_.load()) {
        p0 = index_status_text_;
    } else {
        const size_t shown = displayed_.entries.size();
        const u32 total = db_.total_live_count();
        if (shown == total) {
            p0 = std::to_wstring(total) + L" 个对象";
        } else {
            p0 = L"命中 " + std::to_wstring(shown) + L" / " + std::to_wstring(total) + L" 个对象";
        }
        const int sel_cnt = ListView_GetSelectedCount(listview_);
        if (sel_cnt > 0) {
            p0 += L"   |   已选 " + std::to_wstring(sel_cnt) + L" 项";
        }
    }
    SendMessageW(statusbar_, SB_SETTEXTW, 0, reinterpret_cast<LPARAM>(p0.c_str()));

    // Part 1: Latency + execution fast-path
    wchar_t p1[128];
    const wchar_t* tag = displayed_.used_narrowing ? L"窄化缓存"
                       : (displayed_.used_arena_avx2 ? L"AVX2 流扫描" : L"并行 SoA");
    swprintf_s(p1, L"%.2f ms · %s", displayed_.elapsed_ms, tag);
    SendMessageW(statusbar_, SB_SETTEXTW, 1, reinterpret_cast<LPARAM>(p1));

    // Part 2: Monitor mode + live USN events
    std::wstring p2;
    if (fs_monitor_.is_using_usn()) {
        p2 = L"USN 实时监控";
        if (used_raw_mft_) p2 += L" (Raw MFT)";
    } else if (fs_monitor_.is_running()) {
        p2 = L"目录监控 (标准权限)";
    } else {
        p2 = L"准备中...";
    }
    const u64 evs = usn_event_count_.load(std::memory_order_relaxed);
    if (evs > 0) p2 += L" +" + std::to_wstring(evs);
    SendMessageW(statusbar_, SB_SETTEXTW, 2, reinterpret_cast<LPARAM>(p2.c_str()));

    // Part 3: Memory usage or update banner
    std::wstring p3;
    if (has_update_banner_) {
        p3 = L"新版本 " + utf8_to_utf16(available_release_.tag_name) + L" 可用";
    } else {
        const u64 mem = get_process_memory_bytes();
        p3 = L"RAM: " + utf8_to_utf16(format_size_bytes(mem));
    }
    SendMessageW(statusbar_, SB_SETTEXTW, 3, reinterpret_cast<LPARAM>(p3.c_str()));
}

void MainWindow::update_sort_arrows() {
    HWND hdr = ListView_GetHeader(listview_);
    if (!hdr) return;
    int active_col = 0;
    switch (sort_spec_.column) {
        case SortColumn::Name:         active_col = 0; break;
        case SortColumn::Path:         active_col = 1; break;
        case SortColumn::Size:         active_col = 2; break;
        case SortColumn::DateModified: active_col = 3; break;
        case SortColumn::Extension:    active_col = 4; break;
        default: active_col = 0; break;
    }
    for (int i = 0; i < 5; ++i) {
        HDITEMW hi{};
        hi.mask = HDI_FORMAT;
        Header_GetItem(hdr, i, &hi);
        hi.fmt &= ~(HDF_SORTUP | HDF_SORTDOWN);
        if (i == active_col) {
            hi.fmt |= sort_spec_.ascending ? HDF_SORTUP : HDF_SORTDOWN;
        }
        Header_SetItem(hdr, i, &hi);
    }
}

void MainWindow::update_toggle_styles() {
    SendMessageW(btn_case_,   BM_SETCHECK, search_opts_.match_case ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(btn_word_,   BM_SETCHECK, search_opts_.match_word ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(btn_path_,   BM_SETCHECK, search_opts_.match_path ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(btn_regex_,  BM_SETCHECK, search_opts_.use_regex  ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(btn_pinyin_, BM_SETCHECK, search_opts_.use_pinyin ? BST_CHECKED : BST_UNCHECKED, 0);

    CheckMenuItem(menu_bar_, kCmdSearchCase,   MF_BYCOMMAND | (search_opts_.match_case ? MF_CHECKED : MF_UNCHECKED));
    CheckMenuItem(menu_bar_, kCmdSearchWord,   MF_BYCOMMAND | (search_opts_.match_word ? MF_CHECKED : MF_UNCHECKED));
    CheckMenuItem(menu_bar_, kCmdSearchPath,   MF_BYCOMMAND | (search_opts_.match_path ? MF_CHECKED : MF_UNCHECKED));
    CheckMenuItem(menu_bar_, kCmdSearchRegex,  MF_BYCOMMAND | (search_opts_.use_regex  ? MF_CHECKED : MF_UNCHECKED));
    CheckMenuItem(menu_bar_, kCmdSearchPinyin, MF_BYCOMMAND | (search_opts_.use_pinyin ? MF_CHECKED : MF_UNCHECKED));
}

void MainWindow::on_listview_getdispinfo(NMLVDISPINFOW* di) {
    const int row = di->item.iItem;
    if (row < 0 || static_cast<size_t>(row) >= displayed_.entries.size()) return;

    const EntryRef ref = displayed_.entries[static_cast<size_t>(row)];
    std::shared_lock<std::shared_mutex> lk(db_.mutex());
    if (!db_.is_alive(ref)) {
        if (di->item.mask & LVIF_TEXT) di->item.pszText[0] = L'\0';
        return;
    }

    if (di->item.mask & LVIF_IMAGE) {
        db_.get_entry_full_path(ref, path_scratch_);
        di->item.iImage = icon_cache_.get_icon_index(ref.is_dir(), db_.get_ext_name(ref), path_scratch_);
    }

    if (di->item.mask & LVIF_TEXT) {
        disp_scratch_.clear();
        switch (di->item.iSubItem) {
            case 0: disp_scratch_ = utf8_to_utf16(db_.get_name(ref)); break;
            case 1:
                db_.get_entry_parent_path(ref, path_scratch_);
                disp_scratch_ = utf8_to_utf16(path_scratch_);
                break;
            case 2:
                if (!ref.is_dir()) disp_scratch_ = utf8_to_utf16(format_size_bytes(db_.get_size(ref)));
                break;
            case 3:
                disp_scratch_ = utf8_to_utf16(format_filetime_local(db_.get_mtime(ref)));
                break;
            case 4:
                disp_scratch_ = ref.is_dir() ? L"文件夹" : utf8_to_utf16(db_.get_ext_name(ref));
                break;
        }
        wcsncpy_s(di->item.pszText, di->item.cchTextMax, disp_scratch_.c_str(), _TRUNCATE);
    }
}

LRESULT MainWindow::on_listview_customdraw(NMLVCUSTOMDRAW* cd) {
    switch (cd->nmcd.dwDrawStage) {
        case CDDS_PREPAINT:
            return CDRF_NOTIFYITEMDRAW;
        case CDDS_ITEMPREPAINT:
            return CDRF_NOTIFYSUBITEMDRAW;
        case CDDS_ITEMPREPAINT | CDDS_SUBITEM: {
            const int row = static_cast<int>(cd->nmcd.dwItemSpec);
            const int col = cd->iSubItem;
            const bool selected = (ListView_GetItemState(listview_, row, LVIS_SELECTED) & LVIS_SELECTED) != 0;

            cd->clrTextBk = selected ? theme_.sel_bg : ((row & 1) ? theme_.row_alt : theme_.bg);
            cd->clrText   = (col == 0) ? theme_.fg : theme_.muted;

            // Custom-draw Column 0 when there are search highlights so matched letters & Pinyin pop!
            if (col == 0 && row >= 0 && static_cast<size_t>(row) < displayed_.entries.size() &&
                (!displayed_.highlight_literals.empty() || !displayed_.highlight_pinyins.empty())) {
                const EntryRef ref = displayed_.entries[static_cast<size_t>(row)];
                std::string name_utf8;
                std::string full_utf8;
                std::string ext_utf8;
                bool alive = false;
                {
                    std::shared_lock<std::shared_mutex> lk(db_.mutex());
                    alive = db_.is_alive(ref);
                    if (alive) {
                        name_utf8 = std::string(db_.get_name(ref));
                        ext_utf8  = std::string(db_.get_ext_name(ref));
                        db_.get_entry_full_path(ref, full_utf8);
                    }
                }
                if (!alive) return CDRF_DODEFAULT;

                const auto spans = QueryEngine::compute_highlights(
                    name_utf8, displayed_.highlight_literals, displayed_.highlight_pinyins,
                    search_opts_.match_case, search_opts_.use_pinyin);
                if (spans.empty()) return CDRF_DODEFAULT;

                HDC hdc = cd->nmcd.hdc;
                RECT rc{};
                ListView_GetSubItemRect(listview_, row, 0, LVIR_BOUNDS, &rc);

                HBRUSH br = CreateSolidBrush(cd->clrTextBk);
                FillRect(hdc, &rc, br);
                DeleteObject(br);

                // Draw shell icon
                const int icon_idx = icon_cache_.get_icon_index(ref.is_dir(), ext_utf8, full_utf8);
                const int icon_x = rc.left + 4;
                const int icon_y = rc.top + std::max<int>(0, static_cast<int>((rc.bottom - rc.top) - 16) / 2);
                ImageList_Draw(icon_cache_.system_image_list(), icon_idx, hdc, icon_x, icon_y, ILD_TRANSPARENT);

                // Draw filename segments with highlight spans
                const std::wstring name_w = utf8_to_utf16(name_utf8);
                int cur_x = icon_x + 22;
                const int max_x = rc.right - 4;
                int cur_w = 0;

                SetBkMode(hdc, TRANSPARENT);
                auto draw_seg = [&](int start_w, int len_w, bool hl) {
                    if (len_w <= 0 || cur_x >= max_x) return;
                    SelectObject(hdc, hl ? theme_.font_ui_bold : theme_.font_ui);
                    SIZE sz{};
                    GetTextExtentPoint32W(hdc, name_w.c_str() + start_w, len_w, &sz);
                    RECT seg_rc = { cur_x, rc.top + 1, std::min<int>(max_x, cur_x + static_cast<int>(sz.cx) + (hl ? 2 : 0)), rc.bottom - 1 };
                    if (hl) {
                        HBRUSH hbr = CreateSolidBrush(theme_.mark_bg);
                        FillRect(hdc, &seg_rc, hbr);
                        DeleteObject(hbr);
                        SetTextColor(hdc, theme_.mark_fg);
                    } else {
                        SetTextColor(hdc, theme_.fg);
                    }
                    DrawTextW(hdc, name_w.c_str() + start_w, len_w, &seg_rc,
                              DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
                    cur_x += sz.cx + (hl ? 2 : 0);
                };

                for (const auto& sp : spans) {
                    const auto [ws, wl] = utf8_span_to_utf16_span(name_utf8, sp);
                    if (ws > cur_w) draw_seg(cur_w, ws - cur_w, false);
                    draw_seg(ws, wl, true);
                    cur_w = std::max(cur_w, ws + wl);
                }
                if (cur_w < static_cast<int>(name_w.size())) {
                    draw_seg(cur_w, static_cast<int>(name_w.size()) - cur_w, false);
                }
                return CDRF_SKIPDEFAULT;
            }
            return CDRF_NEWFONT;
        }
    }
    return CDRF_DODEFAULT;
}

void MainWindow::on_listview_column_click(int col) {
    SortColumn target = SortColumn::Name;
    switch (col) {
        case 0: target = SortColumn::Name; break;
        case 1: target = SortColumn::Path; break;
        case 2: target = SortColumn::Size; break;
        case 3: target = SortColumn::DateModified; break;
        case 4: target = SortColumn::Extension; break;
    }
    if (sort_spec_.column == target) {
        sort_spec_.ascending = !sort_spec_.ascending;
    } else {
        sort_spec_.column = target;
        sort_spec_.ascending = (target == SortColumn::Name || target == SortColumn::Path || target == SortColumn::Extension);
    }
    update_sort_arrows();

    // Instant in-place Fast Sort without re-scanning when possible!
    const auto t0 = std::chrono::steady_clock::now();
    {
        std::shared_lock<std::shared_mutex> lk(db_.mutex());
        query_engine_->sort_results(displayed_.entries, sort_spec_);
    }
    const auto t1 = std::chrono::steady_clock::now();
    displayed_.elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    displayed_.used_narrowing = false;
    InvalidateRect(listview_, nullptr, FALSE);
    update_status_bar();
}

std::vector<EntryRef> MainWindow::get_selected_entries() const {
    std::vector<EntryRef> out;
    int idx = -1;
    while ((idx = ListView_GetNextItem(listview_, idx, LVNI_SELECTED)) != -1) {
        if (static_cast<size_t>(idx) < displayed_.entries.size()) {
            out.push_back(displayed_.entries[static_cast<size_t>(idx)]);
        }
        if (out.size() >= 10000) break;
    }
    return out;
}

std::vector<std::wstring> MainWindow::get_selected_full_paths() const {
    const auto refs = get_selected_entries();
    std::vector<std::wstring> paths;
    paths.reserve(refs.size());
    std::shared_lock<std::shared_mutex> lk(db_.mutex());
    std::string tmp;
    for (EntryRef r : refs) {
        if (!db_.is_alive(r)) continue;
        db_.get_entry_full_path(r, tmp);
        if (!tmp.empty()) paths.push_back(utf8_to_utf16(tmp));
    }
    return paths;
}

void MainWindow::open_selected() {
    const auto paths = get_selected_full_paths();
    if (!paths.empty()) shell::open_item(hwnd_, paths[0]);
}

void MainWindow::open_selected_folder() {
    const auto paths = get_selected_full_paths();
    if (!paths.empty()) shell::open_containing_folder(paths[0]);
}

void MainWindow::copy_selected_paths(bool name_only) {
    const auto refs = get_selected_entries();
    if (refs.empty()) return;
    std::wstring joined;
    std::shared_lock<std::shared_mutex> lk(db_.mutex());
    std::string tmp;
    for (size_t i = 0; i < refs.size(); ++i) {
        if (!db_.is_alive(refs[i])) continue;
        if (i > 0) joined += L"\r\n";
        if (name_only) {
            joined += utf8_to_utf16(db_.get_name(refs[i]));
        } else {
            db_.get_entry_full_path(refs[i], tmp);
            joined += utf8_to_utf16(tmp);
        }
    }
    shell::copy_text_to_clipboard(hwnd_, joined);
}

void MainWindow::rename_selected() {
    const auto refs = get_selected_entries();
    if (refs.empty()) return;
    const int n = show_batch_rename_dialog(hwnd_, hinst_, theme_, db_, refs);
    if (n > 0) {
        query_engine_->invalidate_cache();
        schedule_query();
    }
}

void MainWindow::delete_selected() {
    const auto refs = get_selected_entries();
    const auto paths = get_selected_full_paths();
    if (paths.empty()) return;
    if (shell::recycle_files(hwnd_, paths)) {
        for (EntryRef r : refs) db_.mark_entry_deleted(r);
        query_engine_->invalidate_cache();
        schedule_query();
    }
}

void MainWindow::on_listview_right_click() {
    const auto paths = get_selected_full_paths();
    if (paths.empty()) return;
    POINT pt{};
    GetCursorPos(&pt);
    shell::show_context_menu(hwnd_, pt, paths);
}

void MainWindow::on_listview_begin_drag() {
    const auto paths = get_selected_full_paths();
    if (!paths.empty()) shell::start_drag_drop(paths);
}

void MainWindow::export_results_csv() {
    wchar_t file_buf[MAX_PATH] = L"hypersearch_results.csv";
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = hwnd_;
    ofn.lpstrFilter = L"CSV 文件 (*.csv)\0*.csv\0所有文件 (*.*)\0*.*\0";
    ofn.lpstrFile = file_buf;
    ofn.nMaxFile = MAX_PATH;
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST;
    ofn.lpstrDefExt = L"csv";
    if (!GetSaveFileNameW(&ofn)) return;

    HANDLE h = CreateFileW(file_buf, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;

    const char bom_hdr[] = "\xEF\xBB\xBFName,Path,Size,DateModified\r\n";
    DWORD written = 0;
    WriteFile(h, bom_hdr, sizeof(bom_hdr) - 1, &written, nullptr);

    std::shared_lock<std::shared_mutex> lk(db_.mutex());
    std::string line, parent;
    for (EntryRef ref : displayed_.entries) {
        if (!db_.is_alive(ref)) continue;
        db_.get_entry_parent_path(ref, parent);
        line.clear();
        line += '"'; line.append(db_.get_name(ref)); line += "\",\"";
        line += parent; line += "\",";
        line += std::to_string(db_.get_size(ref)); line += ",\"";
        line += format_filetime_local(db_.get_mtime(ref)); line += "\"\r\n";
        WriteFile(h, line.data(), static_cast<DWORD>(line.size()), &written, nullptr);
    }
    CloseHandle(h);
}

void MainWindow::relaunch_as_admin() {
    wchar_t exe[MAX_PATH] = {};
    if (GetModuleFileNameW(nullptr, exe, MAX_PATH) == 0) return;
    HINSTANCE hi = ShellExecuteW(hwnd_, L"runas", exe, L"--force-rebuild", nullptr, SW_SHOWNORMAL);
    if (reinterpret_cast<INT_PTR>(hi) > 32) {
        really_closing_ = true;
        DestroyWindow(hwnd_);
    }
}

void MainWindow::save_database_now() {
    if (db_.total_live_count() > 0) {
        DbPersistence::save(db_, DbPersistence::default_db_path());
    }
}

void MainWindow::schedule_selection_sync() {
    // Coalesce Win32 ListView's 3-4 rapid deselect->select LVN_ITEMCHANGED transitions into 1 clean update
    SetTimer(hwnd_, kTimerSelectionSync, 15, nullptr);
}

void MainWindow::toggle_auto_start() {
    const bool next = !settings_.auto_start;
    if (set_auto_start_enabled(next)) {
        settings_.auto_start = next;
        save_app_settings(settings_);
        CheckMenuItem(menu_bar_, kCmdToolsAutoStart,
                      MF_BYCOMMAND | (settings_.auto_start ? MF_CHECKED : MF_UNCHECKED));
    } else {
        MessageBoxW(hwnd_, L"设置开机自启动失败（注册表写入被拒绝）。",
                    L"HyperSearch", MB_ICONWARNING);
    }
}

void MainWindow::open_options_dialog() {
    if (show_options_dialog(hwnd_, hinst_, theme_, settings_)) {
        CheckMenuItem(menu_bar_, kCmdToolsAutoStart,
                      MF_BYCOMMAND | (settings_.auto_start ? MF_CHECKED : MF_UNCHECKED));
        if (preview_pane_.is_visible() != settings_.show_preview_pane) {
            preview_pane_.show(settings_.show_preview_pane);
            SendMessageW(btn_preview_, BM_SETCHECK,
                         settings_.show_preview_pane ? BST_CHECKED : BST_UNCHECKED, 0);
            CheckMenuItem(menu_bar_, kCmdViewPreview,
                          MF_BYCOMMAND | (settings_.show_preview_pane ? MF_CHECKED : MF_UNCHECKED));
            layout();
            if (settings_.show_preview_pane) {
                preview_pane_.update_selection(db_, get_selected_entries());
            }
        }
        if (search_opts_.use_pinyin != settings_.default_pinyin) {
            search_opts_.use_pinyin = settings_.default_pinyin;
            update_toggle_styles();
            schedule_query();
        }
    }
}

void MainWindow::toggle_visibility() {
    if (IsWindowVisible(hwnd_) && GetForegroundWindow() == hwnd_) {
        ShowWindow(hwnd_, SW_HIDE);
    } else {
        ShowWindow(hwnd_, SW_SHOW);
        if (IsIconic(hwnd_)) ShowWindow(hwnd_, SW_RESTORE);
        SetForegroundWindow(hwnd_);
        SetFocus(edit_search_);
        SendMessageW(edit_search_, EM_SETSEL, 0, -1);
    }
}

void MainWindow::on_command(int id, int code) {
    if (id == kIdEditSearch && code == EN_CHANGE) {
        const int len = GetWindowTextLengthW(edit_search_);
        std::wstring w(static_cast<size_t>(std::max(0, len)), L'\0');
        if (len > 0) GetWindowTextW(edit_search_, w.data(), len + 1);
        current_query_utf8_ = utf16_to_utf8(w);
        schedule_query();
        return;
    }

    if (id == kIdComboFilter && code == CBN_SELCHANGE) {
        const int sel = static_cast<int>(SendMessageW(combo_filter_, CB_GETCURSEL, 0, 0));
        if (sel >= 0 && sel <= static_cast<int>(QuickFilter::Executable)) {
            search_opts_.filter = static_cast<QuickFilter>(sel);
            schedule_query();
        }
        return;
    }

    auto set_query_text = [&](const wchar_t* q) {
        SetWindowTextW(edit_search_, q);
        SetFocus(edit_search_);
        SendMessageW(edit_search_, EM_SETSEL, wcslen(q), wcslen(q));
    };

    switch (id) {
        case kIdBtnCase:
        case kCmdSearchCase:
            search_opts_.match_case = !search_opts_.match_case;
            update_toggle_styles();
            schedule_query();
            break;
        case kIdBtnWord:
        case kCmdSearchWord:
            search_opts_.match_word = !search_opts_.match_word;
            update_toggle_styles();
            schedule_query();
            break;
        case kIdBtnPath:
        case kCmdSearchPath:
            search_opts_.match_path = !search_opts_.match_path;
            update_toggle_styles();
            schedule_query();
            break;
        case kIdBtnRegex:
        case kCmdSearchRegex:
            search_opts_.use_regex = !search_opts_.use_regex;
            update_toggle_styles();
            schedule_query();
            break;
        case kIdBtnPinyin:
        case kCmdSearchPinyin:
            search_opts_.use_pinyin = !search_opts_.use_pinyin;
            update_toggle_styles();
            schedule_query();
            break;
        case kIdBtnPreview:
        case kCmdViewPreview: {
            const bool next = !preview_pane_.is_visible();
            settings_.show_preview_pane = next;
            save_app_settings(settings_);
            preview_pane_.show(next);
            SendMessageW(btn_preview_, BM_SETCHECK, next ? BST_CHECKED : BST_UNCHECKED, 0);
            CheckMenuItem(menu_bar_, kCmdViewPreview, MF_BYCOMMAND | (next ? MF_CHECKED : MF_UNCHECKED));
            layout();
            if (next) preview_pane_.update_selection(db_, get_selected_entries());
            break;
        }
        case kCmdViewTheme:
            apply_theme(!theme_.dark);
            break;
        case kCmdViewDensity:
            compact_density_ = !compact_density_;
            // Toggle slightly larger image list height hint via font refresh
            InvalidateRect(listview_, nullptr, TRUE);
            break;

        case kCmdFileExportCsv: export_results_csv(); break;
        case kCmdFileSaveDb:    save_database_now(); break;
        case kCmdFileElevate:   relaunch_as_admin(); break;
        case kCmdFileExit:
        case kCmdTrayExit:
            really_closing_ = true;
            DestroyWindow(hwnd_);
            break;
        case kCmdTrayShow:
            ShowWindow(hwnd_, SW_SHOW);
            SetForegroundWindow(hwnd_);
            SetFocus(edit_search_);
            break;

        case kCmdEditCopyPath:  copy_selected_paths(false); break;
        case kCmdEditCopyName:  copy_selected_paths(true); break;
        case kCmdEditCopyFiles: shell::copy_files_to_clipboard(hwnd_, get_selected_full_paths(), false); break;
        case kCmdEditSelectAll:
            if (GetFocus() == edit_search_) {
                SendMessageW(edit_search_, EM_SETSEL, 0, -1);
            } else {
                const int cap = std::min<int>(static_cast<int>(displayed_.entries.size()), 5000);
                for (int i = 0; i < cap; ++i) ListView_SetItemState(listview_, i, LVIS_SELECTED, LVIS_SELECTED);
                update_status_bar();
            }
            break;
        case kCmdEditRename: rename_selected(); break;
        case kCmdEditDelete: delete_selected(); break;

        case kCmdBmToday: set_query_text(L"dm:today "); break;
        case kCmdBmLarge: set_query_text(L"size:>50mb "); break;
        case kCmdBmCode:  set_query_text(L"code: "); break;
        case kCmdBmDoc:   set_query_text(L"doc: "); break;
        case kCmdBmPic:   set_query_text(L"pic: "); break;
        case kCmdBmClear: set_query_text(L""); break;

        case kCmdToolsAutoStart:
        case kCmdTrayAutoStart:
            toggle_auto_start();
            break;
        case kCmdToolsOptions:
        case kCmdTrayOptions:
            open_options_dialog();
            break;
        case kCmdToolsRebuild:
            start_indexing(true);
            break;
        case kCmdToolsOpenDbDir:
            shell::open_containing_folder(DbPersistence::default_db_path());
            break;

        case kCmdHelpUpdate:
        case kCmdTrayUpdate:
            show_update_dialog(hwnd_, hinst_, theme_,
                               has_update_banner_ ? &available_release_ : nullptr,
                               [this]() { save_database_now(); });
            break;
        case kCmdHelpAbout: {
            const auto& cpu = cpu_features();
            std::wstring msg =
                L"HyperSearch v" HS_VERSION_STR L"\n"
                L"极致性能 Windows 文件搜索引擎 (C++23 / Pure Win32)\n\n"
                L"核心引擎特性:\n"
                L"• Raw NTFS $MFT 顺序大块解析 + USN Journal 实时零丢增量\n"
                L"• SoA 内存列存 + 连续 NameArena 4KB 页反查表\n"
                L"• " + std::wstring(cpu.has_avx2 ? L"AVX2 矢量化加速已启用" : L"SSE4.2/标量模式") + L" + 增量窄化缓存\n"
                L"• 内置中文拼音首字母搜索 + 无回溯 Thompson NFA 正则\n"
                L"• GitHub Releases 自动更新与 SHA-256 校验\n\n"
                L"项目地址: https://github.com/braveocean/HyperSearch";
            MessageBoxW(hwnd_, msg.c_str(), L"关于 HyperSearch", MB_ICONINFORMATION);
            break;
        }
    }
}

LRESULT CALLBACK MainWindow::search_edit_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp,
                                              UINT_PTR, DWORD_PTR ref_data) {
    auto* self = reinterpret_cast<MainWindow*>(ref_data);
    if (msg == WM_KEYDOWN) {
        if (wp == VK_DOWN) {
            SetFocus(self->listview_);
            if (ListView_GetItemCount(self->listview_) > 0 && ListView_GetSelectedCount(self->listview_) == 0) {
                ListView_SetItemState(self->listview_, 0, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
            }
            return 0;
        }
        if (wp == VK_RETURN) {
            if (!self->displayed_.entries.empty()) {
                if (ListView_GetSelectedCount(self->listview_) == 0) {
                    ListView_SetItemState(self->listview_, 0, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
                }
                if (GetKeyState(VK_CONTROL) & 0x8000) self->open_selected_folder();
                else self->open_selected();
            }
            return 0;
        }
        if (wp == VK_ESCAPE) {
            if (!self->current_query_utf8_.empty()) {
                SetWindowTextW(hwnd, L"");
            } else {
                ShowWindow(self->hwnd_, SW_HIDE);
            }
            return 0;
        }
        if (wp == 'A' && (GetKeyState(VK_CONTROL) & 0x8000)) {
            SendMessageW(hwnd, EM_SETSEL, 0, -1);
            return 0;
        }
    }
    return DefSubclassProc(hwnd, msg, wp, lp);
}

LRESULT CALLBACK MainWindow::wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* self = reinterpret_cast<MainWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        self = static_cast<MainWindow*>(cs->lpCreateParams);
        self->hwnd_ = hwnd;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    }
    if (!self) return DefWindowProcW(hwnd, msg, wp, lp);

    switch (msg) {
        case WM_SIZE:
            self->layout();
            return 0;

        case WM_ERASEBKGND: {
            HDC hdc = reinterpret_cast<HDC>(wp);
            RECT rc{};
            GetClientRect(hwnd, &rc);
            FillRect(hdc, &rc, self->theme_.br_surface);
            return 1;
        }

        case WM_CTLCOLOREDIT:
        case WM_CTLCOLORLISTBOX:
        case WM_CTLCOLORSTATIC: {
            HDC hdc = reinterpret_cast<HDC>(wp);
            SetTextColor(hdc, self->theme_.fg);
            SetBkColor(hdc, self->theme_.bg);
            return reinterpret_cast<LRESULT>(self->theme_.br_bg);
        }

        case WM_HOTKEY:
            if (wp == kHotkeyIdToggle) self->toggle_visibility();
            return 0;

        case kMsgActivateExisting:
            ShowWindow(hwnd, SW_SHOW);
            if (IsIconic(hwnd)) ShowWindow(hwnd, SW_RESTORE);
            SetForegroundWindow(hwnd);
            SetFocus(self->edit_search_);
            return 0;

        case WM_COMMAND:
            self->on_command(LOWORD(wp), HIWORD(wp));
            return 0;

        case WM_NOTIFY: {
            auto* nm = reinterpret_cast<NMHDR*>(lp);
            if (nm->idFrom == kIdListView) {
                switch (nm->code) {
                    case LVN_GETDISPINFOW:
                        self->on_listview_getdispinfo(reinterpret_cast<NMLVDISPINFOW*>(lp));
                        return 0;
                    case NM_CUSTOMDRAW:
                        return self->on_listview_customdraw(reinterpret_cast<NMLVCUSTOMDRAW*>(lp));
                    case LVN_COLUMNCLICK:
                        self->on_listview_column_click(reinterpret_cast<NMLISTVIEW*>(lp)->iSubItem);
                        return 0;
                    case NM_DBLCLK:
                        self->open_selected();
                        return 0;
                    case NM_RCLICK:
                        self->on_listview_right_click();
                        return 0;
                    case LVN_BEGINDRAG:
                        self->on_listview_begin_drag();
                        return 0;
                    case LVN_ITEMCHANGED: {
                        auto* nmlv = reinterpret_cast<NMLISTVIEW*>(lp);
                        if (((nmlv->uOldState ^ nmlv->uNewState) & LVIS_SELECTED) != 0) {
                            self->schedule_selection_sync();
                        }
                        return 0;
                    }
                    case LVN_ODSTATECHANGED:
                        self->schedule_selection_sync();
                        return 0;
                    case LVN_KEYDOWN: {
                        auto* kd = reinterpret_cast<NMLVKEYDOWN*>(lp);
                        if (kd->wVKey == VK_RETURN) {
                            if (GetKeyState(VK_CONTROL) & 0x8000) self->open_selected_folder();
                            else self->open_selected();
                        } else if (kd->wVKey == VK_F2) {
                            self->rename_selected();
                        } else if (kd->wVKey == VK_DELETE) {
                            self->delete_selected();
                        } else if (kd->wVKey == VK_ESCAPE) {
                            SetFocus(self->edit_search_);
                        }
                        return 0;
                    }
                }
            }
            return 0;
        }

        case WM_ICON_READY:
            InvalidateRect(self->listview_, nullptr, FALSE);
            return 0;

        case WM_INDEX_PROGRESS: {
            const wchar_t drv = static_cast<wchar_t>(wp);
            const u64 cnt = static_cast<u64>(lp);
            self->index_status_text_ = L"正在高速索引 " + std::wstring(1, drv) + L":  已扫描 " +
                                       std::to_wstring(cnt) + L" 项...";
            self->update_status_bar();
            return 0;
        }

        case WM_INDEX_READY:
            self->query_engine_->invalidate_cache();
            self->schedule_query();
            self->update_status_bar();
            return 0;

        case WM_USN_UPDATED:
            self->schedule_query();
            return 0;

        case WM_QUERY_DONE: {
            QueryResult qr;
            u64 gen = 0;
            {
                std::lock_guard<std::mutex> lk(self->query_out_mtx_);
                gen = self->ready_gen_;
                if (gen == self->query_gen_.load(std::memory_order_acquire)) {
                    qr = std::move(self->ready_result_);
                }
            }
            if (gen == self->query_gen_.load(std::memory_order_acquire)) {
                self->apply_query_result(std::move(qr));
            }
            return 0;
        }

        case WM_UPDATE_AVAILABLE:
            self->has_update_banner_ = true;
            self->update_window_title();
            self->update_status_bar();
            return 0;

        case WM_TIMER:
            if (wp == kTimerSelectionSync) {
                KillTimer(hwnd, kTimerSelectionSync);
                self->update_status_bar();
                if (self->preview_pane_.is_visible()) {
                    self->preview_pane_.update_selection(self->db_, self->get_selected_entries());
                }
            }
            return 0;

        case WM_TRAY_ICON:
            if (lp == WM_LBUTTONUP || lp == WM_LBUTTONDBLCLK) {
                self->toggle_visibility();
            } else if (lp == WM_RBUTTONUP) {
                HMENU pm = CreatePopupMenu();
                AppendMenuW(pm, MF_STRING, kCmdTrayShow,   L"显示 HyperSearch (Alt+Space)");
                AppendMenuW(pm, MF_STRING | (self->settings_.auto_start ? MF_CHECKED : MF_UNCHECKED),
                            kCmdTrayAutoStart, L"随系统自动启动");
                AppendMenuW(pm, MF_STRING, kCmdTrayOptions, L"选项...");
                AppendMenuW(pm, MF_STRING, kCmdTrayUpdate, L"检查更新...");
                AppendMenuW(pm, MF_SEPARATOR, 0, nullptr);
                AppendMenuW(pm, MF_STRING, kCmdTrayExit,   L"退出 HyperSearch");
                POINT pt{};
                GetCursorPos(&pt);
                SetForegroundWindow(hwnd);
                TrackPopupMenu(pm, TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd, nullptr);
                DestroyMenu(pm);
            }
            return 0;

        case WM_CLOSE:
            if (!self->really_closing_ && self->settings_.minimize_to_tray && self->tray_added_) {
                ShowWindow(hwnd, SW_HIDE);
                return 0;
            }
            DestroyWindow(hwnd);
            return 0;

        case WM_DESTROY:
            UnregisterHotKey(hwnd, kHotkeyIdToggle);
            self->save_database_now();
            self->remove_tray_icon();
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int MainWindow::run_message_loop() {
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == WM_KEYDOWN || msg.message == WM_SYSKEYDOWN) {
            const bool ctrl  = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            const bool alt   = (GetKeyState(VK_MENU) & 0x8000) != 0;

            if (alt && msg.wParam == 'P') { on_command(kCmdViewPreview, 0); continue; }
            if (ctrl && (msg.wParam == 'F' || msg.wParam == 'K')) {
                SetFocus(edit_search_); SendMessageW(edit_search_, EM_SETSEL, 0, -1); continue;
            }
            if (ctrl && shift && msg.wParam == 'C') { on_command(kCmdEditCopyPath, 0); continue; }
            if (ctrl && !shift && msg.wParam == 'C' && GetFocus() == listview_) { on_command(kCmdEditCopyFiles, 0); continue; }
            if (ctrl && msg.wParam == 'I') { on_command(kCmdSearchCase, 0); continue; }
            if (ctrl && msg.wParam == 'B') { on_command(kCmdSearchWord, 0); continue; }
            if (ctrl && msg.wParam == 'U') { on_command(kCmdSearchPath, 0); continue; }
            if (ctrl && msg.wParam == 'R') { on_command(kCmdSearchRegex, 0); continue; }
            if (ctrl && msg.wParam == 'S') { on_command(kCmdFileExportCsv, 0); continue; }
            if (ctrl && msg.wParam == 'Q') { on_command(kCmdFileExit, 0); continue; }
            if (ctrl && msg.wParam == VK_OEM_COMMA) { on_command(kCmdToolsOptions, 0); continue; }
            if (msg.wParam == VK_F5)       { on_command(kCmdToolsRebuild, 0); continue; }
            if (msg.wParam == VK_F2 && GetFocus() != edit_search_) { on_command(kCmdEditRename, 0); continue; }
            if (alt && msg.wParam == VK_RETURN && GetFocus() == listview_) {
                const auto paths = get_selected_full_paths();
                if (!paths.empty()) shell::show_properties(hwnd_, paths[0]);
                continue;
            }
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return static_cast<int>(msg.wParam);
}

} // namespace hs

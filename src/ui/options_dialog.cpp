#include "ui/options_dialog.h"

namespace hs {

namespace {

constexpr wchar_t kOptionsWndClass[] = L"HyperSearchOptionsDialog";
constexpr int kIdChkAutoStart = 401;
constexpr int kIdChkAutoUpd   = 402;
constexpr int kIdChkTray      = 403;
constexpr int kIdChkPinyin    = 404;
constexpr int kIdChkPreview   = 405;
constexpr int kIdBtnOk        = 406;
constexpr int kIdBtnCancel    = 407;

struct OptionsState {
    HWND hwnd = nullptr;
    HWND chk_autostart = nullptr;
    HWND chk_autoupd   = nullptr;
    HWND chk_tray      = nullptr;
    HWND chk_pinyin    = nullptr;
    HWND chk_preview   = nullptr;
    AppSettings* settings = nullptr;
    bool accepted = false;
    bool done = false;
};

LRESULT CALLBACK options_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = reinterpret_cast<OptionsState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        st = static_cast<OptionsState*>(cs->lpCreateParams);
        st->hwnd = hwnd;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
    }
    if (!st) return DefWindowProcW(hwnd, msg, wp, lp);

    switch (msg) {
        case WM_COMMAND: {
            const int id = LOWORD(wp);
            if (id == kIdBtnOk) {
                AppSettings next = *st->settings;
                next.auto_start        = (SendMessageW(st->chk_autostart, BM_GETCHECK, 0, 0) == BST_CHECKED);
                next.check_updates     = (SendMessageW(st->chk_autoupd,   BM_GETCHECK, 0, 0) == BST_CHECKED);
                next.minimize_to_tray  = (SendMessageW(st->chk_tray,      BM_GETCHECK, 0, 0) == BST_CHECKED);
                next.default_pinyin    = (SendMessageW(st->chk_pinyin,    BM_GETCHECK, 0, 0) == BST_CHECKED);
                next.show_preview_pane = (SendMessageW(st->chk_preview,   BM_GETCHECK, 0, 0) == BST_CHECKED);

                if (!save_app_settings(next)) {
                    MessageBoxW(hwnd, L"写入开机自启动注册表项失败，请检查安全软件拦截或权限设置。",
                                L"HyperSearch 选项", MB_ICONWARNING);
                } else {
                    *st->settings = next;
                    st->accepted = true;
                    st->done = true;
                    DestroyWindow(hwnd);
                }
            } else if (id == kIdBtnCancel) {
                st->done = true;
                DestroyWindow(hwnd);
            }
            return 0;
        }
        case WM_CLOSE:
            st->done = true;
            DestroyWindow(hwnd);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace

bool show_options_dialog(HWND parent, HINSTANCE hinst, const ThemePalette& theme,
                         AppSettings& in_out_settings) {
    // Sync current registry truth before displaying
    in_out_settings.auto_start = is_auto_start_enabled();

    OptionsState st{};
    st.settings = &in_out_settings;

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = options_wnd_proc;
    wc.hInstance = hinst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
    wc.lpszClassName = kOptionsWndClass;
    RegisterClassExW(&wc);

    const int W = scale_dpi(430, theme.dpi);
    const int H = scale_dpi(290, theme.dpi);
    RECT prc{};
    GetWindowRect(parent, &prc);
    const int X = prc.left + ((prc.right - prc.left) - W) / 2;
    const int Y = prc.top + ((prc.bottom - prc.top) - H) / 2;

    HWND dlg = CreateWindowExW(
        WS_EX_DLGMODALFRAME, kOptionsWndClass, L"HyperSearch 选项",
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_VISIBLE,
        X, Y, W, H, parent, nullptr, hinst, &st);
    if (!dlg) return false;
    apply_dark_titlebar(dlg, theme.dark);

    const int pad = scale_dpi(18, theme.dpi);
    const int cw = W - pad * 2 - 16;
    const int row_h = scale_dpi(28, theme.dpi);
    int y = pad;

    auto make_chk = [&](int id, const wchar_t* label, bool checked) -> HWND {
        HWND h = CreateWindowExW(0, L"BUTTON", label,
                                 WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX | WS_TABSTOP,
                                 pad, y, cw, row_h, dlg,
                                 reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), hinst, nullptr);
        SendMessageW(h, BM_SETCHECK, checked ? BST_CHECKED : BST_UNCHECKED, 0);
        SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(theme.font_ui), TRUE);
        y += row_h + scale_dpi(4, theme.dpi);
        return h;
    };

    st.chk_autostart = make_chk(kIdChkAutoStart, L"随 Windows 自动启动（开机静默驻留系统托盘）", in_out_settings.auto_start);
    st.chk_autoupd   = make_chk(kIdChkAutoUpd,   L"启动时在后台自动检查 GitHub Releases 更新", in_out_settings.check_updates);
    st.chk_tray      = make_chk(kIdChkTray,      L"点击关闭按钮时最小化到系统托盘（Alt+Space 唤起）", in_out_settings.minimize_to_tray);
    st.chk_pinyin    = make_chk(kIdChkPinyin,    L"默认开启中文拼音首字母搜索", in_out_settings.default_pinyin);
    st.chk_preview   = make_chk(kIdChkPreview,   L"默认显示右侧快速预览窗格 (Alt+P)", in_out_settings.show_preview_pane);

    const int by = H - scale_dpi(76, theme.dpi);
    const int bw = scale_dpi(88, theme.dpi);
    const int bh = scale_dpi(30, theme.dpi);
    HWND btn_ok = CreateWindowExW(0, L"BUTTON", L"确定",
                                  WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON | WS_TABSTOP,
                                  pad + cw - bw * 2 - 8, by, bw, bh, dlg,
                                  reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdBtnOk)), hinst, nullptr);
    HWND btn_cancel = CreateWindowExW(0, L"BUTTON", L"取消",
                                      WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON | WS_TABSTOP,
                                      pad + cw - bw, by, bw, bh, dlg,
                                      reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdBtnCancel)), hinst, nullptr);
    SendMessageW(btn_ok, WM_SETFONT, reinterpret_cast<WPARAM>(theme.font_ui), TRUE);
    SendMessageW(btn_cancel, WM_SETFONT, reinterpret_cast<WPARAM>(theme.font_ui), TRUE);

    EnableWindow(parent, FALSE);
    MSG msg{};
    while (!st.done && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == WM_KEYDOWN && msg.wParam == VK_ESCAPE) {
            st.done = true;
            DestroyWindow(dlg);
            break;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    EnableWindow(parent, TRUE);
    SetForegroundWindow(parent);
    return st.accepted;
}

} // namespace hs

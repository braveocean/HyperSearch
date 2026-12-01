#include "ui/options_dialog.h"

namespace hs {

namespace {

constexpr wchar_t kOptionsWndClass[] = L"HyperSearchOptionsDialog";
constexpr int kIdChkAutoStart   = 401;
constexpr int kIdChkAutoUpd     = 402;
constexpr int kIdChkTray        = 403;
constexpr int kIdChkPinyin      = 404;
constexpr int kIdChkPreview     = 405;
constexpr int kIdBtnOk          = 406;
constexpr int kIdBtnCancel      = 407;
constexpr int kIdBtnResetFuzzy  = 408;
constexpr int kIdFuzzyBase      = 420; // 420..431 for the 12 fuzzy Pinyin checkboxes

struct FuzzyRuleItem {
    u16            bit;
    const wchar_t* label;
    bool           is_final; // false = left col (声母), true = right col (韵母)
};

constexpr FuzzyRuleItem kFuzzyItems[12] = {
    { kFuzzyZ_Zh,     L"z = zh",     false },
    { kFuzzyC_Ch,     L"c = ch",     false },
    { kFuzzyS_Sh,     L"s = sh",     false },
    { kFuzzyG_K,      L"g = k",      false },
    { kFuzzyH_F,      L"h = f",      false },
    { kFuzzyN_L,      L"n = l",      false },
    { kFuzzyR_L,      L"r = l",      false },
    { kFuzzyAn_Ang,   L"an = ang",   true  },
    { kFuzzyEn_Eng,   L"en = eng",   true  },
    { kFuzzyIn_Ing,   L"in = ing",   true  },
    { kFuzzyIan_Iang, L"ian = iang", true  },
    { kFuzzyUan_Uang, L"uan = uang", true  },
};

struct OptionsState {
    HWND hwnd = nullptr;
    HWND chk_autostart = nullptr;
    HWND chk_autoupd   = nullptr;
    HWND chk_tray      = nullptr;
    HWND chk_pinyin    = nullptr;
    HWND chk_preview   = nullptr;
    HWND chk_fuzzy[12] = {};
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
            if (id == kIdBtnResetFuzzy) {
                for (int i = 0; i < 12; ++i) {
                    const bool on = (kFuzzyDefault & kFuzzyItems[i].bit) != 0;
                    SendMessageW(st->chk_fuzzy[i], BM_SETCHECK, on ? BST_CHECKED : BST_UNCHECKED, 0);
                }
                return 0;
            }
            if (id == kIdBtnOk) {
                AppSettings next = *st->settings;
                next.auto_start        = (SendMessageW(st->chk_autostart, BM_GETCHECK, 0, 0) == BST_CHECKED);
                next.check_updates     = (SendMessageW(st->chk_autoupd,   BM_GETCHECK, 0, 0) == BST_CHECKED);
                next.minimize_to_tray  = (SendMessageW(st->chk_tray,      BM_GETCHECK, 0, 0) == BST_CHECKED);
                next.default_pinyin    = (SendMessageW(st->chk_pinyin,    BM_GETCHECK, 0, 0) == BST_CHECKED);
                next.show_preview_pane = (SendMessageW(st->chk_preview,   BM_GETCHECK, 0, 0) == BST_CHECKED);

                u16 fuzzy_bits = 0;
                for (int i = 0; i < 12; ++i) {
                    if (SendMessageW(st->chk_fuzzy[i], BM_GETCHECK, 0, 0) == BST_CHECKED) {
                        fuzzy_bits |= kFuzzyItems[i].bit;
                    }
                }
                next.fuzzy_pinyin = fuzzy_bits;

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

    const DWORD style    = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_VISIBLE;
    const DWORD ex_style = WS_EX_DLGMODALFRAME;

    const int client_w = scale_dpi(456, theme.dpi);
    const int client_h = scale_dpi(436, theme.dpi);
    RECT wrc = { 0, 0, client_w, client_h };
    AdjustWindowRectEx(&wrc, style, FALSE, ex_style);
    const int W = wrc.right - wrc.left;
    const int H = wrc.bottom - wrc.top;

    RECT prc{};
    GetWindowRect(parent, &prc);
    const int X = prc.left + ((prc.right - prc.left) - W) / 2;
    const int Y = prc.top + ((prc.bottom - prc.top) - H) / 2;

    HWND dlg = CreateWindowExW(
        ex_style, kOptionsWndClass, L"HyperSearch 选项",
        style, X, Y, W, H, parent, nullptr, hinst, &st);
    if (!dlg) return false;
    apply_dark_titlebar(dlg, theme.dark);

    const int pad   = scale_dpi(16, theme.dpi);
    const int cw    = client_w - pad * 2;
    const int row_h = scale_dpi(24, theme.dpi);
    const int gap   = scale_dpi(4, theme.dpi);
    int y = scale_dpi(14, theme.dpi);

    auto make_chk = [&](int id, const wchar_t* label, bool checked) -> HWND {
        HWND h = CreateWindowExW(0, L"BUTTON", label,
                                 WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX | WS_TABSTOP,
                                 pad, y, cw, row_h, dlg,
                                 reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), hinst, nullptr);
        SendMessageW(h, BM_SETCHECK, checked ? BST_CHECKED : BST_UNCHECKED, 0);
        SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(theme.font_ui), TRUE);
        y += row_h + gap;
        return h;
    };

    st.chk_autostart = make_chk(kIdChkAutoStart, L"随 Windows 自动启动（开机静默驻留系统托盘）", in_out_settings.auto_start);
    st.chk_autoupd   = make_chk(kIdChkAutoUpd,   L"启动时在后台自动检查 GitHub Releases 更新", in_out_settings.check_updates);
    st.chk_tray      = make_chk(kIdChkTray,      L"点击关闭按钮时最小化到系统托盘（Alt+Space 唤起）", in_out_settings.minimize_to_tray);
    st.chk_pinyin    = make_chk(kIdChkPinyin,    L"默认开启中文拼音搜索（支持简拼 / 全拼 / 模糊拼音）", in_out_settings.default_pinyin);
    st.chk_preview   = make_chk(kIdChkPreview,   L"默认显示右侧快速预览窗格 (Alt+P)", in_out_settings.show_preview_pane);

    // Fuzzy Pinyin GroupBox (2 clean columns: 声母 left, 韵母 right)
    y += scale_dpi(6, theme.dpi);
    const int frow_h = scale_dpi(24, theme.dpi);
    const int grp_top_pad = scale_dpi(24, theme.dpi);
    const int grp_h = grp_top_pad + 7 * frow_h + scale_dpi(14, theme.dpi);

    HWND grp = CreateWindowExW(0, L"BUTTON", L"模糊拼音设置（声母 / 韵母，修改后立即生效）",
                               WS_CHILD | WS_VISIBLE | BS_GROUPBOX,
                               pad, y, cw, grp_h, dlg, nullptr, hinst, nullptr);
    SendMessageW(grp, WM_SETFONT, reinterpret_cast<WPARAM>(theme.font_ui), TRUE);

    const int inner_pad = scale_dpi(16, theme.dpi);
    const int col_w     = (cw - inner_pad * 3) / 2;
    const int col_x[2]  = { pad + inner_pad, pad + inner_pad * 2 + col_w };
    int col_y[2]        = { y + grp_top_pad, y + grp_top_pad };

    for (int i = 0; i < 12; ++i) {
        const int col = kFuzzyItems[i].is_final ? 1 : 0;
        const bool on = (in_out_settings.fuzzy_pinyin & kFuzzyItems[i].bit) != 0;
        HWND h = CreateWindowExW(0, L"BUTTON", kFuzzyItems[i].label,
                                 WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX | WS_TABSTOP,
                                 col_x[col], col_y[col], col_w, frow_h, dlg,
                                 reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdFuzzyBase + i)),
                                 hinst, nullptr);
        SendMessageW(h, BM_SETCHECK, on ? BST_CHECKED : BST_UNCHECKED, 0);
        SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(theme.font_ui), TRUE);
        st.chk_fuzzy[i] = h;
        col_y[col] += frow_h;
    }

    // Convenience button in the spare bottom-right slot of the Fuzzy group
    HWND btn_reset = CreateWindowExW(0, L"BUTTON", L"恢复默认模糊音",
                                     WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON | WS_TABSTOP,
                                     col_x[1], col_y[1] + scale_dpi(12, theme.dpi),
                                     scale_dpi(124, theme.dpi), scale_dpi(26, theme.dpi),
                                     dlg, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdBtnResetFuzzy)),
                                     hinst, nullptr);
    SendMessageW(btn_reset, WM_SETFONT, reinterpret_cast<WPARAM>(theme.font_ui), TRUE);

    // Bottom OK / Cancel buttons
    const int by = y + grp_h + scale_dpi(14, theme.dpi);
    const int bw = scale_dpi(88, theme.dpi);
    const int bh = scale_dpi(30, theme.dpi);
    const int bgap = scale_dpi(10, theme.dpi);
    HWND btn_ok = CreateWindowExW(0, L"BUTTON", L"确定",
                                  WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON | WS_TABSTOP,
                                  pad + cw - bw * 2 - bgap, by, bw, bh, dlg,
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

#include "ui/update_dialog.h"
#include "core/utf8.h"

#include <commctrl.h>
#include <shellapi.h>
#include <algorithm>
#include <atomic>
#include <thread>

namespace hs {

namespace {

constexpr wchar_t kUpdateWndClass[] = L"HyperSearchUpdateDialog";
constexpr UINT WM_UPD_CHECK_DONE    = WM_APP + 50;
constexpr UINT WM_UPD_PROGRESS      = WM_APP + 51;
constexpr UINT WM_UPD_DOWNLOAD_DONE = WM_APP + 52;

constexpr int kIdStatus   = 301;
constexpr int kIdNotes    = 302;
constexpr int kIdProgress = 303;
constexpr int kIdBtnAction = 304;
constexpr int kIdBtnBrowser = 305;
constexpr int kIdBtnClose = 306;

struct UpdateDlgState {
    HWND hwnd = nullptr;
    HWND lbl_status = nullptr;
    HWND edit_notes = nullptr;
    HWND prog = nullptr;
    HWND btn_action = nullptr;
    HWND btn_browser = nullptr;
    HWND btn_close = nullptr;

    ReleaseInfo info;
    std::wstring staged_path;
    std::string  download_err;
    bool         download_ok = false;
    bool         downloading = false;
    bool         done = false;
    std::atomic<bool> cancel{ false };
    std::thread  worker;
    std::function<void()> on_before_restart;
};

void refresh_ui_from_info(UpdateDlgState* st) {
    if (!st->info.found) {
        const std::wstring msg = L"检查更新失败：" + utf8_to_utf16(st->info.error_msg);
        SetWindowTextW(st->lbl_status, msg.c_str());
        SetWindowTextW(st->edit_notes,
            L"当前版本: v" HS_VERSION_STR L"\r\n仓库地址: https://github.com/braveocean/HyperSearch");
        EnableWindow(st->btn_action, FALSE);
        return;
    }

    if (st->info.update_available) {
        std::wstring hdr = L"发现新版本 " + utf8_to_utf16(st->info.tag_name) +
                           L"（当前版本 " + utf8_to_utf16(SelfUpdater::current_version_string()) + L"）";
        if (st->info.exe_size_bytes > 0) {
            hdr += L" · " + utf8_to_utf16(format_size_bytes(st->info.exe_size_bytes));
        }
        SetWindowTextW(st->lbl_status, hdr.c_str());

        std::string notes = st->info.release_notes;
        // Convert \n -> \r\n for Win32 EDIT control
        std::string crlf;
        crlf.reserve(notes.size() + 64);
        for (size_t i = 0; i < notes.size(); ++i) {
            if (notes[i] == '\n' && (i == 0 || notes[i - 1] != '\r')) crlf.push_back('\r');
            crlf.push_back(notes[i]);
        }
        SetWindowTextW(st->edit_notes, crlf.empty() ? L"此版本包含性能优化与问题修复。" : utf8_to_utf16(crlf).c_str());
        EnableWindow(st->btn_action, !st->info.exe_download_url.empty());
        EnableWindow(st->btn_browser, !st->info.html_url.empty());
    } else {
        std::wstring hdr = L"当前已是最新版本 (" + utf8_to_utf16(SelfUpdater::current_version_string()) +
                           L" / 最新 " + utf8_to_utf16(st->info.tag_name) + L")";
        SetWindowTextW(st->lbl_status, hdr.c_str());
        SetWindowTextW(st->edit_notes, L"无需更新。HyperSearch 会自动在启动时静默检查 GitHub Releases。");
        EnableWindow(st->btn_action, FALSE);
        EnableWindow(st->btn_browser, !st->info.html_url.empty());
    }
}

void start_download(UpdateDlgState* st) {
    if (st->downloading) return;
    st->downloading = true;
    EnableWindow(st->btn_action, FALSE);
    SetWindowTextW(st->lbl_status, L"正在从 GitHub Releases 下载并校验 SHA-256...");
    SendMessageW(st->prog, PBM_SETPOS, 0, 0);

    if (st->worker.joinable()) st->worker.join();
    st->worker = std::thread([st]() {
        std::wstring staged;
        std::string err;
        const bool ok = SelfUpdater::download_and_verify(
            st->info, staged, err,
            [st](u64 done, u64 total) {
                const int pct = (total > 0) ? static_cast<int>((done * 100ULL) / total) : 50;
                PostMessageW(st->hwnd, WM_UPD_PROGRESS, static_cast<WPARAM>(pct), 0);
            },
            &st->cancel);
        st->staged_path  = std::move(staged);
        st->download_err = std::move(err);
        st->download_ok  = ok;
        PostMessageW(st->hwnd, WM_UPD_DOWNLOAD_DONE, ok ? 1 : 0, 0);
    });
}

LRESULT CALLBACK update_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = reinterpret_cast<UpdateDlgState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        st = static_cast<UpdateDlgState*>(cs->lpCreateParams);
        st->hwnd = hwnd;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
    }
    if (!st) return DefWindowProcW(hwnd, msg, wp, lp);

    switch (msg) {
        case WM_UPD_CHECK_DONE:
            refresh_ui_from_info(st);
            return 0;
        case WM_UPD_PROGRESS:
            SendMessageW(st->prog, PBM_SETPOS, wp, 0);
            return 0;
        case WM_UPD_DOWNLOAD_DONE: {
            st->downloading = false;
            if (wp == 1) {
                SendMessageW(st->prog, PBM_SETPOS, 100, 0);
                SetWindowTextW(st->lbl_status, L"下载与 SHA-256 校验通过，正在替换并重启...");
                if (st->on_before_restart) st->on_before_restart();
                std::string apply_err;
                if (SelfUpdater::apply_and_restart(st->staged_path, apply_err)) {
                    st->done = true;
                    DestroyWindow(hwnd);
                    PostQuitMessage(0);
                } else {
                    const std::wstring werr = L"更新应用失败：" + utf8_to_utf16(apply_err);
                    SetWindowTextW(st->lbl_status, werr.c_str());
                    EnableWindow(st->btn_action, TRUE);
                }
            } else {
                const std::wstring werr = L"下载失败：" + utf8_to_utf16(st->download_err);
                SetWindowTextW(st->lbl_status, werr.c_str());
                EnableWindow(st->btn_action, TRUE);
            }
            return 0;
        }
        case WM_COMMAND: {
            const int id = LOWORD(wp);
            if (id == kIdBtnAction) {
                start_download(st);
            } else if (id == kIdBtnBrowser) {
                const std::wstring url = st->info.html_url.empty()
                    ? L"https://github.com/braveocean/HyperSearch/releases"
                    : utf8_to_utf16(st->info.html_url);
                ShellExecuteW(hwnd, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            } else if (id == kIdBtnClose) {
                st->cancel.store(true);
                st->done = true;
                DestroyWindow(hwnd);
            }
            return 0;
        }
        case WM_CLOSE:
            st->cancel.store(true);
            st->done = true;
            DestroyWindow(hwnd);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace

void show_update_dialog(HWND parent, HINSTANCE hinst, const ThemePalette& theme,
                        const ReleaseInfo* pre_fetched,
                        std::function<void()> on_before_restart) {
    UpdateDlgState st;
    st.on_before_restart = std::move(on_before_restart);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = update_wnd_proc;
    wc.hInstance = hinst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
    wc.lpszClassName = kUpdateWndClass;
    RegisterClassExW(&wc);

    const int W = scale_dpi(540, theme.dpi);
    const int H = scale_dpi(360, theme.dpi);
    RECT prc{};
    GetWindowRect(parent, &prc);
    const int X = prc.left + ((prc.right - prc.left) - W) / 2;
    const int Y = prc.top + ((prc.bottom - prc.top) - H) / 2;

    HWND dlg = CreateWindowExW(
        WS_EX_DLGMODALFRAME, kUpdateWndClass, L"HyperSearch 检查更新 (GitHub Releases)",
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_VISIBLE,
        X, Y, W, H, parent, nullptr, hinst, &st);
    if (!dlg) return;
    apply_dark_titlebar(dlg, theme.dark);

    RECT crc{};
    GetClientRect(dlg, &crc);
    const int client_w = crc.right - crc.left;
    const int client_h = crc.bottom - crc.top;
    const int pad   = scale_dpi(14, theme.dpi);
    const int gap   = scale_dpi(8, theme.dpi);
    const int cw    = client_w - pad * 2;
    const int lbl_h = scale_dpi(24, theme.dpi);
    const int prg_h = scale_dpi(18, theme.dpi);
    const int btn_h = scale_dpi(30, theme.dpi);
    const int by    = client_h - pad - btn_h;
    const int prg_y = by - gap - prg_h;
    const int n_y   = pad + lbl_h + scale_dpi(6, theme.dpi);
    const int n_h   = std::max(scale_dpi(80, theme.dpi), prg_y - gap - n_y);

    st.lbl_status = CreateWindowExW(0, L"STATIC", L"正在连接 GitHub Releases 检查最新版本...",
                                    WS_CHILD | WS_VISIBLE, pad, pad, cw, lbl_h, dlg,
                                    reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdStatus)), hinst, nullptr);

    st.edit_notes = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
                                    WS_CHILD | WS_VISIBLE | ES_MULTILINE | ES_READONLY | WS_VSCROLL,
                                    pad, n_y, cw, n_h, dlg,
                                    reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdNotes)), hinst, nullptr);

    st.prog = CreateWindowExW(0, PROGRESS_CLASSW, L"",
                              WS_CHILD | WS_VISIBLE | PBS_SMOOTH,
                              pad, prg_y, cw, prg_h, dlg,
                              reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdProgress)), hinst, nullptr);
    SendMessageW(st.prog, PBM_SETRANGE, 0, MAKELPARAM(0, 100));

    const int w_browser = scale_dpi(156, theme.dpi);
    const int w_action  = scale_dpi(136, theme.dpi);
    const int w_close   = scale_dpi(84, theme.dpi);

    st.btn_browser = CreateWindowExW(0, L"BUTTON", L"打开 GitHub 发布页",
                                     WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                     pad, by, w_browser, btn_h, dlg,
                                     reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdBtnBrowser)), hinst, nullptr);

    st.btn_close = CreateWindowExW(0, L"BUTTON", L"关闭",
                                   WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                   client_w - pad - w_close, by, w_close, btn_h, dlg,
                                   reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdBtnClose)), hinst, nullptr);

    st.btn_action = CreateWindowExW(0, L"BUTTON", L"立即更新并重启",
                                    WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON,
                                    client_w - pad - w_close - gap - w_action, by, w_action, btn_h, dlg,
                                    reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdBtnAction)), hinst, nullptr);
    EnableWindow(st.btn_action, FALSE);

    for (HWND c : { st.lbl_status, st.edit_notes, st.btn_browser, st.btn_action, st.btn_close }) {
        SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(theme.font_ui), TRUE);
    }

    if (pre_fetched) {
        st.info = *pre_fetched;
        refresh_ui_from_info(&st);
    } else {
        st.worker = std::thread([&st]() {
            st.info = SelfUpdater::check_latest_release();
            if (!st.cancel.load()) {
                PostMessageW(st.hwnd, WM_UPD_CHECK_DONE, 0, 0);
            }
        });
    }

    EnableWindow(parent, FALSE);
    MSG msg{};
    while (!st.done && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == WM_KEYDOWN && msg.wParam == VK_ESCAPE) {
            st.cancel.store(true);
            st.done = true;
            DestroyWindow(dlg);
            break;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    st.cancel.store(true);
    if (st.worker.joinable()) st.worker.join();
    EnableWindow(parent, TRUE);
    SetForegroundWindow(parent);
}

} // namespace hs

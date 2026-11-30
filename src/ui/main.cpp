#include "ui/main_window.h"
#include "updater/updater.h"

#include <windows.h>
#include <commctrl.h>
#include <ole2.h>
#include <cstring>

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR lpCmdLine, int nCmdShow) {
    // Clean up `.exe.old` left over from a previous self-update
    hs::SelfUpdater::cleanup_previous_binary();

    // Check startup flags
    const bool start_minimized = (lpCmdLine && wcsstr(lpCmdLine, L"--startup") != nullptr);
    if (lpCmdLine && wcsstr(lpCmdLine, L"--updated-cleanup")) {
        hs::SelfUpdater::cleanup_previous_binary();
    }

    // Single-instance guard: bring existing HyperSearch window to front immediately
    HANDLE hMutex = CreateMutexW(nullptr, TRUE, L"Local\\HyperSearchSingleInstanceMutex_v1");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND existing = FindWindowW(L"HyperSearchMainWindowClass", nullptr);
        if (existing) {
            PostMessageW(existing, hs::MainWindow::kMsgActivateExisting, 0, 0);
        }
        if (hMutex) CloseHandle(hMutex);
        return 0;
    }

    OleInitialize(nullptr);

    INITCOMMONCONTROLSEX icc{};
    icc.dwSize = sizeof(icc);
    icc.dwICC = ICC_LISTVIEW_CLASSES | ICC_BAR_CLASSES | ICC_PROGRESS_CLASS | ICC_STANDARD_CLASSES;
    InitCommonControlsEx(&icc);

    int exit_code = 0;
    {
        hs::MainWindow win;
        if (win.create(hInstance, nCmdShow, start_minimized)) {
            exit_code = win.run_message_loop();
        }
    }

    OleUninitialize();
    if (hMutex) CloseHandle(hMutex);
    return exit_code;
}

#include "ui/main_window.h"
#include "core/single_instance.h"
#include "updater/updater.h"

#include <windows.h>
#include <commctrl.h>
#include <ole2.h>
#include <cstring>

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR lpCmdLine, int nCmdShow) {
    // Clean up `.exe.old` left over from a previous self-update
    hs::SelfUpdater::cleanup_previous_binary();

    // Parse startup & relaunch flags
    const hs::StartupArgs args = hs::parse_startup_args(lpCmdLine);
    if (args.updated_cleanup) {
        hs::SelfUpdater::cleanup_previous_binary();
    }

    // Single-instance guard: wait cleanly during UAC elevation / update relaunch handoff;
    // otherwise bring existing HyperSearch window to front immediately.
    hs::SingleInstanceGuard single_inst;
    if (!single_inst.acquire(L"Local\\HyperSearchSingleInstanceMutex_v1",
                             args.is_relaunch(),
                             args.wait_pid,
                             15000)) {
        HWND existing = FindWindowW(L"HyperSearchMainWindowClass", nullptr);
        if (existing) {
            PostMessageW(existing, hs::MainWindow::kMsgActivateExisting, 0, 0);
        }
        return 0;
    }

    OleInitialize(nullptr);

    INITCOMMONCONTROLSEX icc{};
    icc.dwSize = sizeof(icc);
    icc.dwICC = ICC_LISTVIEW_CLASSES | ICC_TAB_CLASSES | ICC_BAR_CLASSES | ICC_PROGRESS_CLASS | ICC_STANDARD_CLASSES;
    InitCommonControlsEx(&icc);

    int exit_code = 0;
    {
        hs::MainWindow win;
        if (win.create(hInstance, nCmdShow, args.start_minimized, args.force_rebuild, args.open_analyzer,
                       [&single_inst]() { single_inst.release(); })) {
            exit_code = win.run_message_loop();
        }
    }

    OleUninitialize();
    single_inst.release();
    return exit_code;
}

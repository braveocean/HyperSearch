#pragma once

#include "updater/updater.h"
#include "ui/theme.h"
#include <windows.h>
#include <functional>

namespace hs {

// Displays the interactive GitHub Releases Auto-Update dialog.
// If `pre_fetched` is non-null, displays it immediately; otherwise checks GitHub asynchronously.
// Calls `on_before_restart` right before atomic binary replacement (so MainWindow saves `.db` cleanly).
void show_update_dialog(HWND parent, HINSTANCE hinst, const ThemePalette& theme,
                        const ReleaseInfo* pre_fetched,
                        std::function<void()> on_before_restart);

} // namespace hs

#pragma once

#include "core/settings.h"
#include "ui/theme.h"
#include <windows.h>

namespace hs {

// Displays the native Win32 Options dialog (Auto-Start, Auto-Update, Tray, Pinyin, Preview).
// Returns true if the user clicked OK and settings were updated.
bool show_options_dialog(HWND parent, HINSTANCE hinst, const ThemePalette& theme,
                         AppSettings& in_out_settings);

} // namespace hs

#pragma once

#include "core/pinyin.h"
#include <string>

namespace hs {

struct AppSettings {
    bool auto_start        = false;         // Mirrors HKCU\...\Run\HyperSearch
    bool check_updates     = true;          // Silent GitHub Releases check on startup
    bool minimize_to_tray  = true;          // Hide to tray when closing window
    bool default_pinyin    = true;          // Enable Chinese Pinyin (initials + full + fuzzy) by default
    bool show_preview_pane = true;          // Show right preview pane
    u16  fuzzy_pinyin      = kFuzzyDefault; // IME-style fuzzy Pinyin bitmask (kFuzzy*)
};

// Reads/writes HKCU\Software\Microsoft\Windows\CurrentVersion\Run ("HyperSearch")
bool is_auto_start_enabled() noexcept;
bool set_auto_start_enabled(bool enabled) noexcept;

// Persists settings to %LOCALAPPDATA%\HyperSearch\settings.ini
std::wstring default_settings_path();
AppSettings  load_app_settings();
bool         save_app_settings(const AppSettings& s);

} // namespace hs

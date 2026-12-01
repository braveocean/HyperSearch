#include "core/settings.h"

#include <windows.h>
#include <shlobj.h>

namespace hs {

namespace {

constexpr wchar_t kRunRegPath[]   = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kRunValueName[] = L"HyperSearch";

} // namespace

bool is_auto_start_enabled() noexcept {
    HKEY hkey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunRegPath, 0, KEY_QUERY_VALUE, &hkey) != ERROR_SUCCESS) {
        return false;
    }
    DWORD type = 0;
    DWORD cb = 0;
    const LSTATUS st = RegQueryValueExW(hkey, kRunValueName, nullptr, &type, nullptr, &cb);
    RegCloseKey(hkey);
    return (st == ERROR_SUCCESS && (type == REG_SZ || type == REG_EXPAND_SZ) && cb > sizeof(wchar_t));
}

bool set_auto_start_enabled(bool enabled) noexcept {
    HKEY hkey = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRunRegPath, 0, nullptr, 0,
                        KEY_SET_VALUE, nullptr, &hkey, nullptr) != ERROR_SUCCESS) {
        return false;
    }

    LSTATUS st = ERROR_SUCCESS;
    if (enabled) {
        wchar_t exe[MAX_PATH] = {};
        if (GetModuleFileNameW(nullptr, exe, MAX_PATH) == 0) {
            RegCloseKey(hkey);
            return false;
        }
        const std::wstring cmd = L"\"" + std::wstring(exe) + L"\" --startup";
        const DWORD bytes = static_cast<DWORD>((cmd.size() + 1) * sizeof(wchar_t));
        st = RegSetValueExW(hkey, kRunValueName, 0, REG_SZ,
                            reinterpret_cast<const BYTE*>(cmd.c_str()), bytes);
    } else {
        st = RegDeleteValueW(hkey, kRunValueName);
        if (st == ERROR_FILE_NOT_FOUND) st = ERROR_SUCCESS;
    }

    RegCloseKey(hkey);
    return st == ERROR_SUCCESS;
}

std::wstring default_settings_path() {
    wchar_t* appdata = nullptr;
    std::wstring dir;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &appdata)) && appdata) {
        dir = std::wstring(appdata) + L"\\HyperSearch";
        CoTaskMemFree(appdata);
    } else {
        wchar_t exe[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        dir = exe;
        const size_t slash = dir.rfind(L'\\');
        if (slash != std::wstring::npos) dir.resize(slash);
    }
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir + L"\\settings.ini";
}

AppSettings load_app_settings() {
    AppSettings s{};
    const std::wstring path = default_settings_path();
    s.check_updates     = GetPrivateProfileIntW(L"General", L"CheckUpdates", 1, path.c_str()) != 0;
    s.minimize_to_tray  = GetPrivateProfileIntW(L"General", L"MinimizeToTray", 1, path.c_str()) != 0;
    s.default_pinyin    = GetPrivateProfileIntW(L"Search",  L"DefaultPinyin", 1, path.c_str()) != 0;
    s.fuzzy_pinyin      = static_cast<u16>(GetPrivateProfileIntW(
                              L"Search", L"FuzzyPinyin", static_cast<INT>(kFuzzyDefault), path.c_str())) & kFuzzyAll;
    s.show_preview_pane = GetPrivateProfileIntW(L"View",    L"ShowPreviewPane", 1, path.c_str()) != 0;
    s.auto_start        = is_auto_start_enabled();
    return s;
}

bool save_app_settings(const AppSettings& s) {
    const std::wstring path = default_settings_path();
    WritePrivateProfileStringW(L"General", L"CheckUpdates",    s.check_updates ? L"1" : L"0", path.c_str());
    WritePrivateProfileStringW(L"General", L"MinimizeToTray",  s.minimize_to_tray ? L"1" : L"0", path.c_str());
    WritePrivateProfileStringW(L"Search",  L"DefaultPinyin",   s.default_pinyin ? L"1" : L"0", path.c_str());
    const std::wstring fuzzy_str = std::to_wstring(static_cast<unsigned int>(s.fuzzy_pinyin & kFuzzyAll));
    WritePrivateProfileStringW(L"Search",  L"FuzzyPinyin",     fuzzy_str.c_str(), path.c_str());
    WritePrivateProfileStringW(L"View",    L"ShowPreviewPane", s.show_preview_pane ? L"1" : L"0", path.c_str());
    return set_auto_start_enabled(s.auto_start);
}

} // namespace hs

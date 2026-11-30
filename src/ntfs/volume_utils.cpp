#include "ntfs/volume_utils.h"
#include "core/utf8.h"
#include <windows.h>
#include <psapi.h>

namespace hs {

std::vector<VolumeInfo> enumerate_local_volumes(bool include_removable) {
    std::vector<VolumeInfo> vols;
    const DWORD mask = GetLogicalDrives();
    u8 vol_id = 0;
    for (int i = 0; i < 26; ++i) {
        if ((mask & (1u << i)) == 0) continue;
        wchar_t root[4] = { static_cast<wchar_t>(L'A' + i), L':', L'\\', L'\0' };
        const UINT dtype = GetDriveTypeW(root);
        if (dtype != DRIVE_FIXED && !(include_removable && dtype == DRIVE_REMOVABLE)) {
            continue;
        }
        wchar_t fs_buf[64] = {};
        if (!GetVolumeInformationW(root, nullptr, 0, nullptr, nullptr, nullptr, fs_buf, 64)) {
            continue;
        }
        VolumeInfo v{};
        v.volume_id = vol_id++;
        v.drive_letter = root[0];
        v.root_path = std::string(1, static_cast<char>('A' + i)) + ":";
        v.fs_name = utf16_to_utf8(fs_buf, wcslen(fs_buf));
        v.is_ntfs = (v.fs_name == "NTFS");
        vols.push_back(std::move(v));
    }
    return vols;
}

bool is_process_elevated() noexcept {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        return false;
    }
    TOKEN_ELEVATION elev{};
    DWORD cb = sizeof(elev);
    const BOOL ok = GetTokenInformation(token, TokenElevation, &elev, sizeof(elev), &cb);
    CloseHandle(token);
    return ok && elev.TokenIsElevated != 0;
}

void enable_volume_privileges() noexcept {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token)) {
        return;
    }
    const wchar_t* privs[] = { SE_MANAGE_VOLUME_NAME, SE_BACKUP_NAME };
    for (const wchar_t* name : privs) {
        LUID luid{};
        if (LookupPrivilegeValueW(nullptr, name, &luid)) {
            TOKEN_PRIVILEGES tp{};
            tp.PrivilegeCount = 1;
            tp.Privileges[0].Luid = luid;
            tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
            AdjustTokenPrivileges(token, FALSE, &tp, sizeof(tp), nullptr, nullptr);
        }
    }
    CloseHandle(token);
}

u64 get_process_memory_bytes() noexcept {
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    if (GetProcessMemoryInfo(GetCurrentProcess(),
                             reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc),
                             sizeof(pmc))) {
        return static_cast<u64>(pmc.PrivateUsage);
    }
    return 0;
}

} // namespace hs

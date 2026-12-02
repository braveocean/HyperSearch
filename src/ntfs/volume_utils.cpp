#include "ntfs/volume_utils.h"
#include "core/utf8.h"
#include <windows.h>
#include <psapi.h>
#include <iterator>

namespace hs {

VolumeSpaceInfo query_volume_space(std::string_view root_path, bool is_whole_volume) {
    VolumeSpaceInfo info{};
    info.is_whole_volume = is_whole_volume;
    if (root_path.empty()) return info;

    std::wstring wpath = utf8_to_utf16(root_path);
    for (wchar_t& ch : wpath) {
        if (ch == L'/') ch = L'\\';
    }
    if (wpath.rfind(L"\\\\?\\UNC\\", 0) == 0) {
        wpath = L"\\\\" + wpath.substr(8);
    } else if (wpath.rfind(L"\\\\?\\", 0) == 0 && wpath.rfind(L"\\\\?\\Volume{", 0) != 0) {
        wpath = wpath.substr(4);
    }
    if (wpath.size() == 2 && wpath[1] == L':') {
        wpath.push_back(L'\\');
    }

    std::wstring vol_root;
    wchar_t root_buf[1024] = {};
    if (GetVolumePathNameW(wpath.c_str(), root_buf, static_cast<DWORD>(std::size(root_buf)))) {
        vol_root = root_buf;
    } else if (wpath.size() >= 2 &&
               ((wpath[0] >= L'A' && wpath[0] <= L'Z') || (wpath[0] >= L'a' && wpath[0] <= L'z')) &&
               wpath[1] == L':') {
        vol_root = { wpath[0], L':', L'\\' };
    } else if (wpath.rfind(L"\\\\", 0) == 0) {
        const size_t srv_end = wpath.find(L'\\', 2);
        if (srv_end != std::wstring::npos && srv_end + 1 < wpath.size()) {
            const size_t share_end = wpath.find(L'\\', srv_end + 1);
            vol_root = (share_end == std::wstring::npos)
                ? (wpath + L'\\')
                : wpath.substr(0, share_end + 1);
        }
    }

    if (vol_root.empty()) return info;
    if (vol_root.back() != L'\\') vol_root.push_back(L'\\');

    ULARGE_INTEGER avail_bytes{};
    ULARGE_INTEGER total_bytes{};
    ULARGE_INTEGER free_bytes{};
    if (GetDiskFreeSpaceExW(vol_root.c_str(), &avail_bytes, &total_bytes, &free_bytes)) {
        info.total_bytes = static_cast<u64>(total_bytes.QuadPart);
        info.free_bytes  = static_cast<u64>(free_bytes.QuadPart);
        info.used_bytes  = (info.total_bytes > info.free_bytes)
                         ? (info.total_bytes - info.free_bytes)
                         : 0ULL;
    }

    DWORD sectors_per_cluster = 0;
    DWORD bytes_per_sector = 0;
    DWORD free_clusters = 0;
    DWORD total_clusters = 0;
    if (GetDiskFreeSpaceW(vol_root.c_str(), &sectors_per_cluster, &bytes_per_sector,
                          &free_clusters, &total_clusters)) {
        const u64 clus = static_cast<u64>(sectors_per_cluster) * static_cast<u64>(bytes_per_sector);
        if (clus > 0) {
            info.cluster_size = clus;
        }
    }

    wchar_t label_buf[MAX_PATH + 1] = {};
    if (GetVolumeInformationW(vol_root.c_str(), label_buf, static_cast<DWORD>(std::size(label_buf)),
                              nullptr, nullptr, nullptr, nullptr, 0)) {
        info.volume_label = utf16_to_utf8(label_buf, wcslen(label_buf));
    }

    return info;
}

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

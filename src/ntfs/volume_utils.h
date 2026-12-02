#pragma once

#include "core/types.h"
#include "core/arena.h"
#include <vector>
#include <string>
#include <string_view>
#include <functional>
#include <atomic>

namespace hs {

inline constexpr u8 kRawFlagHardlinkDup = 0x01u; // Secondary hardlink of same FRN (allocated_size = 0)
inline constexpr u8 kRawFlagSystemMeta  = 0x02u; // NTFS internal metadata ($MFT/$LogFile/$Extend etc.)
inline constexpr u8 kRawFlagCompressed  = 0x04u; // Compressed or sparse storage

// Flat zero-allocation staging record produced by any scanner (Raw MFT, USN Enum, DirScanner)
struct RawRecord {
    u64 frn            = 0;
    u64 parent_frn     = 0;
    u64 file_size      = 0;
    u64 allocated_size = 0;
    u64 date_modified  = 0;
    u64 date_created   = 0;
    u32 name_off       = 0;
    u32 attrs          = 0;
    u16 name_len       = 0;
    u8  is_dir         = 0;
    u8  flags          = 0;
};

struct RawScanResult {
    VolumeInfo             volume;
    StringArena            names;
    std::vector<RawRecord> records;
    u64                    root_frn = 5; // NTFS root directory FRN is always 5
    double                 elapsed_ms = 0.0;
    u32                    access_denied_dirs = 0;
    bool                   success = false;
    std::string            error_msg;
};

struct VolumeSpaceInfo {
    u64         total_bytes = 0;
    u64         free_bytes  = 0;
    u64         used_bytes  = 0;
    u64         cluster_size = 4096;
    std::string volume_label;
    bool        is_whole_volume = false;
};

VolumeSpaceInfo query_volume_space(std::string_view root_path, bool is_whole_volume);

struct ScanProgress {
    wchar_t drive_letter = L'C';
    u64     records_scanned = 0;
    u64     records_estimated = 0;
};

using ScanProgressCb = std::function<void(const ScanProgress&)>;

// Enumerates fixed (and optionally removable) local volumes on Windows.
std::vector<VolumeInfo> enumerate_local_volumes(bool include_removable = false);

// Returns true if current process has elevated Administrator token.
bool is_process_elevated() noexcept;

// Best-effort enable SeManageVolumePrivilege / SeBackupPrivilege for raw volume access.
void enable_volume_privileges() noexcept;

// Returns current process private working set in bytes (for telemetry).
u64 get_process_memory_bytes() noexcept;

} // namespace hs

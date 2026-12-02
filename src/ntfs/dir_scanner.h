#pragma once

#include "ntfs/volume_utils.h"

namespace hs {

struct DirScanOptions {
    bool track_allocated = false;
    u64  cluster_size    = 4096;
};

// Multi-threaded Win32 directory scanner (FindFirstFileExW + LARGE_FETCH).
// Used for non-NTFS volumes (FAT32/exFAT/network), custom folder roots, or standard non-admin mode!
class DirScanner {
public:
    static RawScanResult scan_root(
        const VolumeInfo& vol,
        u32 max_threads = 0,
        const ScanProgressCb& progress_cb = nullptr,
        const std::atomic<bool>* cancel_flag = nullptr,
        DirScanOptions opts = {});
};

} // namespace hs

#pragma once

#include "ntfs/volume_utils.h"

namespace hs {

// Safe fallback NTFS/ReFS indexer via FSCTL_ENUM_USN_DATA (1MB output buffer).
class UsnEnumReader {
public:
    static RawScanResult scan_volume(
        const VolumeInfo& vol,
        const ScanProgressCb& progress_cb = nullptr,
        const std::atomic<bool>* cancel_flag = nullptr);
};

} // namespace hs

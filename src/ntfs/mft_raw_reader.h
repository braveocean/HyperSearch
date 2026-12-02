#pragma once

#include "ntfs/volume_utils.h"
#include "ntfs/mft_structures.h"

namespace hs {

struct MftScanOptions {
    bool include_system_meta = false; // Search engine keeps default false; disk analyzer uses true
    bool track_allocated     = false; // Search engine keeps default false; disk analyzer uses true
};

// Turbo-path NTFS indexer: reads Raw $MFT extents sequentially in large 8MB chunks,
// extracting Filename + Parent FRN + Size + DateModified + DateCreated + Attributes
// in a single sequential pass, while capturing the pre-scan USN checkpoint for zero-loss sync.
class MftRawReader {
public:
    static RawScanResult scan_volume(
        const VolumeInfo& vol,
        const ScanProgressCb& progress_cb = nullptr,
        const std::atomic<bool>* cancel_flag = nullptr,
        MftScanOptions opts = {});
};

} // namespace hs

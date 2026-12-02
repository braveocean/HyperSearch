#pragma once

#include "analyzer/disk_tree.h"
#include "ntfs/volume_utils.h"

#include <atomic>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace hs {

struct DiskScanTarget {
    std::string     root_path;        // "C:" / "E:" or "D:\\Engine\\Project"
    std::string     display_label;    // e.g. "C: 系统 [NTFS]" or folder path
    std::string     fs_name;          // "NTFS", "exFAT", "FAT32", "FOLDER", etc.
    wchar_t         drive_letter = 0; // 'C'..'Z' for whole volume, 0 for custom folder
    bool            is_ntfs = false;
    bool            is_whole_volume = false;
    VolumeSpaceInfo space{};
};

struct DiskScanResult {
    std::unique_ptr<DiskTree> tree;
    bool                      success = false;
    bool                      used_raw_mft = false;
    bool                      cancelled = false;
    double                    elapsed_ms = 0.0;
    std::string               error_msg;
};

class DiskScanner {
public:
    static constexpr u64 kUnattributedThresholdBytes = 16ULL * 1024ULL * 1024ULL; // 16 MB

    // Enumerates fixed + removable volumes enriched with VolumeSpaceInfo & display labels
    static std::vector<DiskScanTarget> enumerate_targets();

    // Builds a scan target for an arbitrary folder path (normalizes trailing slashes, queries cluster size)
    static DiskScanTarget make_folder_target(std::string_view folder_path);

    // Scans a volume or folder into a ready-to-use DiskTree (auto-routing Raw $MFT vs DirScanner)
    static DiskScanResult scan(
        const DiskScanTarget& target,
        const ScanProgressCb& progress_cb = nullptr,
        const std::atomic<bool>* cancel_flag = nullptr);

    // Adds "[系统保留 / 卷影副本]" virtual node when whole-volume used_bytes exceeds root allocated by > 16 MB
    static void reconcile_unattributed_space(DiskTree& tree);
};

} // namespace hs

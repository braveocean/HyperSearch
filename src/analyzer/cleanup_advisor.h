#pragma once

#include "analyzer/disk_tree.h"

#include <array>
#include <string>
#include <string_view>
#include <vector>

namespace hs {

enum class DeletionSafety : u8 {
    Safe = 0,          // Regular user file/folder
    Caution,           // .git, AppData\Roaming, Documents/Desktop root
    CriticalProtected, // Windows/System32/Program Files/pagefile.sys/hiberfil.sys etc.
    ReadOnlyBlocked,   // Drive root, NTFS metadata ($MFT/$LogFile), virtual placeholder
};

[[nodiscard]] DeletionSafety assess_deletion_safety(std::string_view full_path, u8 node_flags);
[[nodiscard]] std::string_view deletion_safety_label(DeletionSafety safety) noexcept;

enum class CleanupCategory : u8 {
    SystemTemp = 0,
    AppAndGpuCache,
    DevBuildCache,
    LargeJunkFiles,
    Count
};

[[nodiscard]] std::string_view cleanup_category_label(CleanupCategory cat) noexcept;

struct CleanupItem {
    u32             node_id        = kInvalidId;
    CleanupCategory category       = CleanupCategory::SystemTemp;
    DeletionSafety  safety         = DeletionSafety::Safe;
    u64             allocated_size = 0;
    u64             logical_size   = 0;
    u32             file_count     = 0;
    std::string     reason;        // UTF-8 Chinese description
};

struct CleanupReport {
    std::vector<CleanupItem> items;
    std::array<u64, static_cast<size_t>(CleanupCategory::Count)> category_bytes{};
    u64 total_reclaimable_bytes = 0;
};

class CleanupAdvisor {
public:
    static constexpr u64 kDefaultLargeJunkMinBytes = 100ULL * 1024ULL * 1024ULL; // 100 MB

    // Pure in-memory single-pass rule analyzer over DiskTree (<5ms on millions of nodes)
    [[nodiscard]] static CleanupReport analyze(
        const DiskTree& tree,
        u64 large_junk_min_bytes = kDefaultLargeJunkMinBytes);
};

} // namespace hs

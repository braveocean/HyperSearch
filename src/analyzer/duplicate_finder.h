#pragma once

#include "analyzer/disk_tree.h"

#include <array>
#include <atomic>
#include <functional>
#include <string>
#include <vector>

namespace hs {

struct DuplicateSearchOptions {
    u64 min_file_size = 10ULL * 1024ULL * 1024ULL; // Default 10 MB
    u32 max_threads   = 0;                         // 0 = auto (clamped 2..6 for I/O friendliness)
};

struct DuplicateCandidate {
    u32         node_id        = kInvalidId;
    std::string full_path;
    u64         logical_size   = 0;
    u64         allocated_size = 0;
    u64         mtime          = 0;
};

struct DuplicateGroup {
    std::array<u8, 32> sha256{};
    u64                logical_size   = 0;
    u64                allocated_size = 0;
    u64                wasted_bytes   = 0; // (node_ids.size() - 1) * allocated_size
    std::vector<u32>   node_ids;
};

struct DuplicateProgress {
    u32 stage     = 1; // 1 = size bucketing, 2 = partial hash, 3 = full SHA-256
    u64 processed = 0;
    u64 total     = 0;
};

using DuplicateProgressCb = std::function<void(const DuplicateProgress&)>;

class DuplicateFinder {
public:
    // Called on UI thread: snapshots immutable candidates from DiskTree (excludes dirs, dead,
    // hardlink duplicates, system metadata, virtual nodes, and zero-allocated cloud placeholders)
    [[nodiscard]] static std::vector<DuplicateCandidate> collect_candidates(
        const DiskTree& tree,
        u64 min_file_size);

    // Pure worker-safe 3-stage duplicate detector (zero access to DiskTree!)
    [[nodiscard]] static std::vector<DuplicateGroup> find_duplicates(
        const std::vector<DuplicateCandidate>& candidates,
        const DuplicateSearchOptions& opts = {},
        const DuplicateProgressCb& progress_cb = nullptr,
        const std::atomic<bool>* cancel_flag = nullptr);
};

} // namespace hs

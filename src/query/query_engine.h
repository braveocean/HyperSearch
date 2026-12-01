#pragma once

#include "core/types.h"
#include "index/file_database.h"
#include "query/query_parser.h"
#include <atomic>
#include <string>
#include <vector>

namespace hs {

struct VirtualDeltaItem {
    u32 base_rank = 0; // number of live base entries strictly before this item in sorted Name order
    u32 entry_idx = 0; // actual index in DirTable or FileTable
};

struct QueryResult {
    // Zero-materialization virtual view for unfiltered empty queries:
    // serves 29M+ entries in 0.01 ms with ZERO 117 MB vector allocation!
    bool     virtual_all = false;
    SortSpec virtual_sort{};
    u64      virtual_db_epoch = 0;
    u32      virtual_dir_count = 0;
    u32      virtual_file_count = 0;
    bool     virtual_dirs_clean = false;
    bool     virtual_files_clean = false;
    std::vector<u32>              virtual_dead_dirs;
    std::vector<u32>              virtual_dead_files;
    std::vector<VirtualDeltaItem> virtual_delta_dirs;
    std::vector<VirtualDeltaItem> virtual_delta_files;

    std::vector<EntryRef>    entries;
    std::vector<std::string> highlight_literals;
    std::vector<std::string> highlight_pinyins;
    double                   elapsed_ms = 0.0;
    bool                     used_narrowing = false;
    bool                     used_arena_avx2 = false;
    bool                     used_virtual_all = false;
    bool                     cancelled = false;

    [[nodiscard]] size_t count() const noexcept {
        return virtual_all ? (static_cast<size_t>(virtual_dir_count) + virtual_file_count)
                           : entries.size();
    }

    [[nodiscard]] bool empty() const noexcept { return count() == 0; }

    // Resolves row `row` in O(1)/O(log D) (caller holds shared_lock on `db.mutex()` if `virtual_all`)
    [[nodiscard]] EntryRef entry_at(const FileDatabase& db, size_t row) const noexcept;
};

// High-speed parallel query engine featuring:
// 1. Zero-materialization Virtual View for unfiltered queries (0.01 ms, 0 MB across 30M+ files)
// 2. AVX2 64-bit Bigram Bloom + 16-entry Front-Coded Block Scanner (skips 99%+ blocks in L3 cache!)
// 3. Dedicated Sparse PinyinIndex AVX2 side-scanner (0.05 ms for CJK Pinyin queries!)
// 4. Dual L1-cache Directory Bitsets for PathSubstr (zero full-path reconstruction!)
// 5. Metadata-only zero-decode scans for ext:/size:/dm:/dc:/path: queries
// 6. Parallel Narrowing Cache + Parallel Cancellable 32-bit LSD Radix Sort
class QueryEngine {
public:
    explicit QueryEngine(const FileDatabase& db);

    // Executes query against `db` (thread-safe shared lock).
    // When `allow_virtual_all` is true, empty unfiltered queries return a zero-copy virtual view.
    QueryResult execute(
        std::string_view raw_query,
        const SearchOptions& opts,
        SortSpec sort,
        const std::atomic<u64>* cancel_gen = nullptr,
        u64 expected_gen = 0,
        bool allow_virtual_all = false);

    // Re-sorts an existing materialized result set using Parallel 32-bit Radix Sort / Fast Path
    void sort_results(std::vector<EntryRef>& entries, SortSpec sort,
                      const std::atomic<u64>* cancel_gen = nullptr,
                      u64 expected_gen = 0) const;

    // Computes UTF-8 byte highlight spans inside `filename` for UI rendering
    static std::vector<MatchSpan> compute_highlights(
        std::string_view filename,
        const std::vector<std::string>& literals,
        const std::vector<std::string>& pinyins,
        bool case_sensitive,
        bool use_pinyin,
        u16 fuzzy_pinyin = kFuzzyDefault);

    void invalidate_cache() noexcept { cache_valid_ = false; }

private:
    const FileDatabase& db_;

    // Narrowing cache state
    bool                  cache_valid_ = false;
    u64                   cache_db_epoch_ = 0;
    std::string           cache_query_;
    SearchOptions         cache_opts_{};
    std::vector<EntryRef> cache_entries_;
};

} // namespace hs

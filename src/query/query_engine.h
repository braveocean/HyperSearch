#pragma once

#include "core/types.h"
#include "index/file_database.h"
#include "query/query_parser.h"
#include <atomic>
#include <string>
#include <vector>

namespace hs {

struct QueryResult {
    std::vector<EntryRef>    entries;
    std::vector<std::string> highlight_literals;
    std::vector<std::string> highlight_pinyins;
    double                   elapsed_ms = 0.0;
    bool                     used_narrowing = false;
    bool                     used_arena_avx2 = false;
    bool                     cancelled = false;
};

// High-speed parallel query engine featuring:
// 1. Contiguous NameArena AVX2 multi-core stream scanner (0.5-2ms across 1M files)
// 2. L1-cache Directory Bitset prefilter for path: / \ queries
// 3. O(1) interned extension bitset filter
// 4. Incremental Narrowing Cache (< 0.1ms when refining as-you-type)
// 5. Lock-free atomic generation query cancellation
// 6. Zero-sort emission on Name ASC + instant Fast Sort switching
class QueryEngine {
public:
    explicit QueryEngine(const FileDatabase& db);

    // Executes query against `db` (thread-safe shared lock).
    // If `cancel_gen` != nullptr and `*cancel_gen != expected_gen`, aborts immediately.
    QueryResult execute(
        std::string_view raw_query,
        const SearchOptions& opts,
        SortSpec sort,
        const std::atomic<u64>* cancel_gen = nullptr,
        u64 expected_gen = 0);

    // Re-sorts an existing result set rapidly using Fast Sort metadata
    void sort_results(std::vector<EntryRef>& entries, SortSpec sort) const;

    // Computes UTF-8 byte highlight spans inside `filename` for UI rendering
    static std::vector<MatchSpan> compute_highlights(
        std::string_view filename,
        const std::vector<std::string>& literals,
        const std::vector<std::string>& pinyins,
        bool case_sensitive,
        bool use_pinyin);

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

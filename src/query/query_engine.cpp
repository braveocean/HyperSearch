#include "query/query_engine.h"
#include "core/pinyin.h"
#include "core/simd_search.h"
#include "core/thread_pool.h"
#include "core/utf8.h"

#include <windows.h>
#include <algorithm>
#include <chrono>
#include <cstring>
#include <unordered_map>

namespace hs {

namespace {

// Compact bitset (e.g. 100K dirs = 12.5 KB -> fits inside CPU L1 Cache!)
struct Bitset {
    std::vector<u64> words;
    void resize(size_t n_bits, bool val = false) {
        words.assign((n_bits + 63) >> 6, val ? ~0ULL : 0ULL);
    }
    inline void set(u32 bit) noexcept { words[bit >> 6] |= (1ULL << (bit & 63)); }
    inline bool test(u32 bit) const noexcept { return (words[bit >> 6] & (1ULL << (bit & 63))) != 0; }
};

struct CompiledClause {
    const AndClause* raw = nullptr;
    bool allow_dirs  = true;
    bool allow_files = true;
    bool has_ext_filter = false;
    bool ext_negated = false;
    std::vector<u8> ext_mask; // indexed by ext_id (0..ext_count)

    // Pre-computed L1-cache dir bitsets for PathSubstr / ParentPath / DepthRange terms
    struct DirFilter {
        Bitset allowed_dirs;
        bool   negated = false;
        bool   match_self_too = true; // for PathSubstr (also checks filename in case path match spans filename)
        const QueryTerm* term = nullptr;
    };
    std::vector<DirFilter> dir_filters;
    std::vector<const QueryTerm*> remaining_terms;

    // Best mandatory non-negated literal substring for contiguous NameArena AVX2 stream scan
    const QueryTerm* primary_substr = nullptr;
};

bool search_file_content_mmap(const FileDatabase& db, EntryRef ref, const QueryTerm& term) {
    if (ref.is_dir()) return false;
    const u64 fsz = db.get_size(ref);
    if (fsz == 0 || fsz > 128ULL * 1024ULL * 1024ULL) return false; // Cap streaming search at 128 MB

    std::string full;
    db.get_entry_full_path(ref, full);
    const std::wstring wpath = utf8_to_utf16(full);

    HANDLE h = CreateFileW(wpath.c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;

    HANDLE hmap = CreateFileMappingW(h, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (!hmap) { CloseHandle(h); return false; }

    const auto* view = static_cast<const char*>(MapViewOfFile(hmap, FILE_MAP_READ, 0, 0, 0));
    bool found = false;
    if (view) {
        const std::string_view sv(view, static_cast<size_t>(fsz));
        found = term.case_sensitive
            ? contains_case_simd(sv, term.text)
            : contains_nocase_simd(sv, term.text_lower);
        UnmapViewOfFile(view);
    }
    CloseHandle(hmap);
    CloseHandle(h);
    return found;
}

CompiledClause compile_clause(const FileDatabase& db, const AndClause& clause,
                              QuickFilter qf, const std::vector<u8>& qf_ext_mask) {
    CompiledClause cc;
    cc.raw = &clause;

    const u32 num_dirs = db.dirs().size();
    const u16 ext_cnt  = db.exts().count();

    if (qf == QuickFilter::Folder) {
        cc.allow_files = false;
    } else if (qf != QuickFilter::All) {
        cc.allow_dirs = false;
        cc.has_ext_filter = true;
        cc.ext_mask = qf_ext_mask;
    }

    for (const auto& t : clause.terms) {
        if (t.kind == TermKind::FileOnly) {
            if (!t.negated) cc.allow_dirs = false;
            else cc.allow_files = false;
            continue;
        }
        if (t.kind == TermKind::FolderOnly) {
            if (!t.negated) cc.allow_files = false;
            else cc.allow_dirs = false;
            continue;
        }
        if (t.kind == TermKind::ExtList && !t.negated) {
            cc.allow_dirs = false;
            std::vector<u8> local_mask(ext_cnt, 0);
            for (const auto& e : t.ext_list) {
                const u16 id = db.exts().find(e);
                if (id != kNoExtId && id < ext_cnt) local_mask[id] = 1;
            }
            if (!cc.has_ext_filter) {
                cc.ext_mask = std::move(local_mask);
                cc.has_ext_filter = true;
            } else {
                for (u16 i = 0; i < ext_cnt; ++i) cc.ext_mask[i] &= local_mask[i];
            }
            continue;
        }
        if (t.kind == TermKind::ParentPath) {
            CompiledClause::DirFilter df;
            df.allowed_dirs.resize(num_dirs, false);
            df.negated = t.negated;
            df.match_self_too = false;
            df.term = &t;
            std::string pbuf;
            for (u32 d = 0; d < num_dirs; ++d) {
                if (!db.dirs().alive[d]) continue;
                db.get_dir_path(d, pbuf);
                if (compare_nocase_ascii(pbuf, t.text) == 0) {
                    df.allowed_dirs.set(d);
                }
            }
            cc.dir_filters.push_back(std::move(df));
            continue;
        }
        if (t.kind == TermKind::PathSubstr) {
            // Precompute L1-cache bitset of all directories whose path contains t.text in parallel!
            CompiledClause::DirFilter df;
            df.allowed_dirs.resize(num_dirs, false);
            df.negated = t.negated;
            df.match_self_too = !t.text.empty() && t.text.back() != '\\';
            df.term = &t;

            const std::string& trimmed = t.text;
            const std::string& trimmed_low = t.text_lower;
            const bool trailing_slash = (!trimmed.empty() && trimmed.back() == '\\');

            auto& pool = ThreadPool::global();
            const u32 nthreads = pool.thread_count();
            std::vector<std::vector<u32>> hits(nthreads);
            pool.parallel_for(num_dirs, 4096, [&](u32 tid, size_t b, size_t e) {
                auto& local = hits[tid];
                std::string pbuf;
                pbuf.reserve(256);
                const auto& alive = db.dirs().alive;
                for (size_t d = b; d < e; ++d) {
                    if (!alive[d]) continue;
                    db.get_dir_path(static_cast<u32>(d), pbuf);
                    if (trailing_slash) pbuf.push_back('\\');
                    const bool hit = t.case_sensitive
                        ? contains_case_simd(pbuf, trimmed)
                        : contains_nocase_simd(pbuf, trimmed_low);
                    if (hit) local.push_back(static_cast<u32>(d));
                }
            });
            for (const auto& h : hits) {
                for (u32 d : h) df.allowed_dirs.set(d);
            }
            cc.dir_filters.push_back(std::move(df));
            continue;
        }

        // Track best primary literal substring for AVX2 contiguous arena stream scan
        if (t.kind == TermKind::Substring && !t.negated && !t.whole_word && !t.allow_pinyin &&
            t.text.size() >= 2) {
            if (!cc.primary_substr || t.text.size() > cc.primary_substr->text.size()) {
                cc.primary_substr = &t;
            }
        }
        cc.remaining_terms.push_back(&t);
    }

    return cc;
}

inline bool eval_term_on_entry(const FileDatabase& db, EntryRef ref,
                               const QueryTerm& t, std::string& scratch_path) {
    const std::string_view name = db.get_name(ref);
    bool hit = false;

    switch (t.kind) {
        case TermKind::Substring: {
            if (t.whole_word) {
                hit = contains_whole_word(name, t.case_sensitive ? t.text : t.text_lower, t.case_sensitive);
            } else if (t.case_sensitive) {
                hit = contains_case_simd(name, t.text);
            } else {
                hit = contains_nocase_simd(name, t.text_lower);
                if (!hit && t.allow_pinyin) {
                    const std::string_view py = db.get_pinyin(ref);
                    if (!py.empty()) hit = contains_case_simd(py, t.text_lower);
                }
            }
            break;
        }
        case TermKind::ExactName: {
            hit = t.case_sensitive ? (name == t.text) : (compare_nocase_ascii(name, t.text) == 0);
            break;
        }
        case TermKind::Wildcard: {
            if (t.match_path) {
                db.get_entry_full_path(ref, scratch_path);
                hit = wildcard_match(scratch_path, t.text, t.case_sensitive);
            } else {
                hit = wildcard_match(name, t.text, t.case_sensitive);
            }
            break;
        }
        case TermKind::Regex: {
            if (t.regex && t.regex->valid()) {
                if (t.match_path) {
                    db.get_entry_full_path(ref, scratch_path);
                    hit = t.regex->search(scratch_path);
                } else {
                    hit = t.regex->search(name);
                }
            }
            break;
        }
        case TermKind::ExtList: {
            if (ref.is_dir()) {
                hit = false;
            } else {
                const std::string_view ext = db.get_ext_name(ref);
                for (const auto& e : t.ext_list) {
                    if (ext == e) { hit = true; break; }
                }
            }
            break;
        }
        case TermKind::SizeRange: {
            if (ref.is_dir()) {
                hit = false;
            } else {
                const u64 sz = db.get_size(ref);
                hit = (sz >= t.min_u64 && sz <= t.max_u64);
            }
            break;
        }
        case TermKind::DateModRange: {
            const u64 mt = db.get_mtime(ref);
            hit = (mt >= t.min_u64 && mt <= t.max_u64);
            break;
        }
        case TermKind::DateCreRange: {
            const u64 ct = db.get_ctime(ref);
            hit = (ct >= t.min_u64 && ct <= t.max_u64);
            break;
        }
        case TermKind::LenRange: {
            const u64 len = name.size();
            hit = (len >= t.min_u64 && len <= t.max_u64);
            break;
        }
        case TermKind::DepthRange: {
            const u32 pdir = db.get_parent_dir(ref);
            const u32 depth = (pdir == kInvalidId) ? 0u : (db.get_dir_depth(pdir) + 1u);
            hit = (depth >= t.min_u64 && depth <= t.max_u64);
            break;
        }
        case TermKind::AttribMask: {
            hit = (db.get_attrs(ref) & t.attr_mask) == t.attr_mask;
            break;
        }
        case TermKind::EmptyDir: {
            if (!ref.is_dir()) {
                hit = false;
            } else {
                // Check if any alive dir or file has parent == ref.index()
                const u32 did = ref.index();
                bool has_child = false;
                const auto& dirs = db.dirs();
                for (u32 i = 0; i < dirs.size(); ++i) {
                    if (dirs.alive[i] && dirs.parent_dir[i] == did) { has_child = true; break; }
                }
                if (!has_child) {
                    const auto& files = db.files();
                    for (u32 i = 0; i < files.size(); ++i) {
                        if (files.alive[i] && files.parent_dir[i] == did) { has_child = true; break; }
                    }
                }
                hit = !has_child;
            }
            break;
        }
        case TermKind::ContentSearch: {
            hit = search_file_content_mmap(db, ref, t);
            break;
        }
        default:
            hit = true;
            break;
    }

    return t.negated ? !hit : hit;
}

inline bool eval_clause_on_entry(const FileDatabase& db, EntryRef ref,
                                 const CompiledClause& cc,
                                 const QueryTerm* skip_term,
                                 std::string& scratch_path) {
    if (ref.is_dir()) {
        if (!cc.allow_dirs) return false;
    } else {
        if (!cc.allow_files) return false;
        if (cc.has_ext_filter) {
            const u16 eid = db.get_ext_id(ref);
            if (eid >= cc.ext_mask.size() || !cc.ext_mask[eid]) return false;
        }
    }

    // L1-Cache Directory Bitset filters (1 CPU cycle on 99% of entries!)
    const u32 pdir = db.get_parent_dir(ref);
    for (const auto& df : cc.dir_filters) {
        bool hit = false;
        if (!df.match_self_too) {
            if (ref.is_dir() && df.term->kind == TermKind::PathSubstr) {
                hit = df.allowed_dirs.test(ref.index());
            } else {
                hit = (pdir != kInvalidId) && df.allowed_dirs.test(pdir);
            }
        } else {
            if (pdir != kInvalidId && df.allowed_dirs.test(pdir)) {
                hit = true;
            } else {
                db.get_entry_full_path(ref, scratch_path);
                hit = df.term->case_sensitive
                    ? contains_case_simd(scratch_path, df.term->text)
                    : contains_nocase_simd(scratch_path, df.term->text_lower);
            }
        }
        if (df.negated) hit = !hit;
        if (!hit) return false;
    }

    for (const QueryTerm* t : cc.remaining_terms) {
        if (t == skip_term) continue;
        if (!eval_term_on_entry(db, ref, *t, scratch_path)) return false;
    }
    return true;
}

} // namespace

QueryEngine::QueryEngine(const FileDatabase& db) : db_(db) {}

QueryResult QueryEngine::execute(
    std::string_view raw_query,
    const SearchOptions& opts,
    SortSpec sort,
    const std::atomic<u64>* cancel_gen,
    u64 expected_gen) {

    const auto t0 = std::chrono::steady_clock::now();
    QueryResult res;

    auto is_cancelled = [&]() noexcept -> bool {
        return cancel_gen && cancel_gen->load(std::memory_order_relaxed) != expected_gen;
    };

    const ParsedQuery pq = parse_everything_query(raw_query, opts);
    res.highlight_literals = pq.highlight_literals;
    res.highlight_pinyins  = pq.highlight_pinyins;

    std::shared_lock<std::shared_mutex> lk(db_.mutex());
    const u64 db_epoch = db_.mutation_epoch();

    // Build QuickFilter extension mask once
    std::vector<u8> qf_ext_mask;
    if (opts.filter != QuickFilter::All && opts.filter != QuickFilter::Folder) {
        const u16 ext_cnt = db_.exts().count();
        qf_ext_mask.assign(ext_cnt, 0);
        for (const auto& e : get_filter_extensions(opts.filter)) {
            const u16 id = db_.exts().find(e);
            if (id != kNoExtId && id < ext_cnt) qf_ext_mask[id] = 1;
        }
    }

    std::vector<CompiledClause> clauses;
    if (pq.or_clauses.empty()) {
        // Empty text query -> single pass-all clause (respecting QuickFilter)
        static const AndClause kEmptyClause{};
        clauses.push_back(compile_clause(db_, kEmptyClause, opts.filter, qf_ext_mask));
    } else {
        clauses.reserve(pq.or_clauses.size());
        for (const auto& c : pq.or_clauses) {
            clauses.push_back(compile_clause(db_, c, opts.filter, qf_ext_mask));
        }
    }

    auto matches_any_clause = [&](EntryRef ref, std::string& scratch) -> bool {
        for (const auto& cc : clauses) {
            if (eval_clause_on_entry(db_, ref, cc, nullptr, scratch)) return true;
        }
        return false;
    };

    // --- Path 1: Incremental Narrowing Cache (< 0.1 ms when typing smoothly!) ---
    const bool same_opts =
        cache_opts_.match_case == opts.match_case &&
        cache_opts_.match_word == opts.match_word &&
        cache_opts_.match_path == opts.match_path &&
        cache_opts_.use_regex  == opts.use_regex &&
        cache_opts_.use_pinyin == opts.use_pinyin &&
        cache_opts_.filter     == opts.filter;

    const bool can_narrow =
        cache_valid_ &&
        cache_db_epoch_ == db_epoch &&
        same_opts &&
        pq.is_simple_and_refinable &&
        !cache_query_.empty() &&
        raw_query.size() > cache_query_.size() &&
        raw_query.starts_with(cache_query_) &&
        cache_entries_.size() < (db_.total_live_count() / 2 + 1);

    if (can_narrow) {
        res.used_narrowing = true;
        res.entries.reserve(cache_entries_.size() / 2 + 16);
        std::string scratch;
        for (size_t i = 0; i < cache_entries_.size(); ++i) {
            if ((i & 4095u) == 0 && is_cancelled()) { res.cancelled = true; return res; }
            const EntryRef ref = cache_entries_[i];
            if (db_.is_alive(ref) && matches_any_clause(ref, scratch)) {
                res.entries.push_back(ref);
            }
        }
    } else if (clauses.size() == 1 && clauses[0].primary_substr != nullptr &&
               !pq.has_dupe && !pq.has_sizedupe) {
        // --- Path 2: Contiguous NameArena Multi-Core AVX2 Stream Scanner! ---
        // Scans raw packed UTF-8 arena at memory-bandwidth speeds (~40-60 GB/s across cores)
        // and maps byte hits -> entry_id in O(1) via our 4KB page index!
        res.used_arena_avx2 = true;
        const CompiledClause& cc = clauses[0];
        const QueryTerm& prim = *cc.primary_substr;
        const std::string_view needle = prim.case_sensitive ? std::string_view(prim.text)
                                                            : std::string_view(prim.text_lower);

        auto& pool = ThreadPool::global();
        const u32 nthreads = pool.thread_count();

        // Helper lambda to stream-scan either DirTable or FileTable arena in parallel
        auto scan_arena = [&](const auto& table, bool is_dir) {
            const size_t arena_bytes = table.names.size_bytes();
            const char* base = table.names.data();
            if (table.size() == 0 || arena_bytes <= needle.size()) return;

            std::vector<std::vector<EntryRef>> shards(nthreads);
            pool.parallel_for(arena_bytes, 64 * 1024, [&](u32 tid, size_t begin, size_t end) {
                auto& out = shards[tid];
                std::string scratch;
                // Align begin backwards slightly to not miss matches crossing chunk boundary,
                // while filtering strictly to entries whose hit starts inside [begin, end).
                size_t scan_pos = begin;
                const size_t scan_end = std::min(arena_bytes, end + needle.size() - 1);
                u32 last_emitted = kInvalidId;
                u32 iter = 0;

                while (scan_pos < end && scan_pos + needle.size() <= scan_end) {
                    if ((++iter & 1023u) == 0 && is_cancelled()) return;
                    const std::string_view chunk(base + scan_pos, scan_end - scan_pos);
                    const size_t rel = prim.case_sensitive
                        ? find_case_simd(chunk, needle)
                        : find_nocase_simd(chunk, needle);
                    if (rel == std::string_view::npos) break;

                    const size_t abs_pos = scan_pos + rel;
                    if (abs_pos >= end) break;

                    const u32 idx = table.find_entry_by_arena_offset(static_cast<u32>(abs_pos));
                    if (idx != kInvalidId && idx != last_emitted) {
                        last_emitted = idx;
                        if (table.alive[idx]) {
                            const EntryRef ref = is_dir ? EntryRef::make_dir(idx) : EntryRef::make_file(idx);
                            if (eval_clause_on_entry(db_, ref, cc, &prim, scratch)) {
                                out.push_back(ref);
                            }
                        }
                        // Jump directly past this entry's '\0' terminator
                        const size_t next_entry_off = static_cast<size_t>(table.name_off[idx]) + table.name_len[idx] + 1;
                        scan_pos = std::max(abs_pos + 1, next_entry_off);
                    } else {
                        scan_pos = abs_pos + 1;
                    }
                }
            });

            if (is_cancelled()) return;
            size_t add_sz = 0;
            for (const auto& s : shards) add_sz += s.size();
            res.entries.reserve(res.entries.size() + add_sz);
            for (const auto& s : shards) {
                res.entries.insert(res.entries.end(), s.begin(), s.end());
            }
        };

        if (cc.allow_dirs)  scan_arena(db_.dirs(), true);
        if (!is_cancelled() && cc.allow_files) scan_arena(db_.files(), false);
        if (is_cancelled()) { res.cancelled = true; return res; }
    } else {
        // --- Path 3: Parallel Partitioned SoA Scan (handles OR, regex, pinyin, empty query, etc.) ---
        auto& pool = ThreadPool::global();
        const u32 nthreads = pool.thread_count();

        bool any_dir_allowed = false, any_file_allowed = false;
        for (const auto& cc : clauses) {
            if (cc.allow_dirs) any_dir_allowed = true;
            if (cc.allow_files) any_file_allowed = true;
        }

        if (any_dir_allowed && db_.dirs().size() > 0) {
            const u32 nd = db_.dirs().size();
            std::vector<std::vector<EntryRef>> shards(nthreads);
            pool.parallel_for(nd, 8192, [&](u32 tid, size_t b, size_t e) {
                auto& out = shards[tid];
                std::string scratch;
                const auto& alive = db_.dirs().alive;
                for (size_t i = b; i < e; ++i) {
                    if ((i & 4095u) == 0 && is_cancelled()) return;
                    if (!alive[i]) continue;
                    const EntryRef ref = EntryRef::make_dir(static_cast<u32>(i));
                    if (matches_any_clause(ref, scratch)) out.push_back(ref);
                }
            });
            if (is_cancelled()) { res.cancelled = true; return res; }
            for (const auto& s : shards) res.entries.insert(res.entries.end(), s.begin(), s.end());
        }

        if (any_file_allowed && db_.files().size() > 0) {
            const u32 nf = db_.files().size();
            // Fast-path: completely unfiltered empty query with pre-built Fast Sort!
            if (pq.or_clauses.empty() && opts.filter == QuickFilter::All &&
                !pq.has_dupe && !pq.has_sizedupe) {
                res.entries.reserve(res.entries.size() + nf);
                const auto& alive = db_.files().alive;
                if (sort.column == SortColumn::Size && db_.files().sort_by_size.size() == nf) {
                    const auto& perm = db_.files().sort_by_size;
                    if (sort.ascending) {
                        for (u32 i = 0; i < nf; ++i) if (alive[perm[i]]) res.entries.push_back(EntryRef::make_file(perm[i]));
                    } else {
                        for (u32 i = nf; i-- > 0;) if (alive[perm[i]]) res.entries.push_back(EntryRef::make_file(perm[i]));
                    }
                    // Already sorted by size!
                    const auto t1 = std::chrono::steady_clock::now();
                    res.elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
                    return res;
                }
                if (sort.column == SortColumn::DateModified && db_.files().sort_by_mtime.size() == nf) {
                    const auto& perm = db_.files().sort_by_mtime;
                    if (sort.ascending) {
                        for (u32 i = 0; i < nf; ++i) if (alive[perm[i]]) res.entries.push_back(EntryRef::make_file(perm[i]));
                    } else {
                        for (u32 i = nf; i-- > 0;) if (alive[perm[i]]) res.entries.push_back(EntryRef::make_file(perm[i]));
                    }
                    const auto t1 = std::chrono::steady_clock::now();
                    res.elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
                    return res;
                }
            }

            std::vector<std::vector<EntryRef>> shards(nthreads);
            pool.parallel_for(nf, 16384, [&](u32 tid, size_t b, size_t e) {
                auto& out = shards[tid];
                std::string scratch;
                const auto& alive = db_.files().alive;
                for (size_t i = b; i < e; ++i) {
                    if ((i & 4095u) == 0 && is_cancelled()) return;
                    if (!alive[i]) continue;
                    const EntryRef ref = EntryRef::make_file(static_cast<u32>(i));
                    if (matches_any_clause(ref, scratch)) out.push_back(ref);
                }
            });
            if (is_cancelled()) { res.cancelled = true; return res; }
            size_t add_sz = 0;
            for (const auto& s : shards) add_sz += s.size();
            res.entries.reserve(res.entries.size() + add_sz);
            for (const auto& s : shards) res.entries.insert(res.entries.end(), s.begin(), s.end());
        }
    }

    // Optional dupe: / sizedupe: post-filter
    if (pq.has_dupe) {
        std::unordered_map<std::string, u32> counts;
        counts.reserve(res.entries.size());
        for (EntryRef r : res.entries) ++counts[to_lower_ascii(db_.get_name(r))];
        std::erase_if(res.entries, [&](EntryRef r) { return counts[to_lower_ascii(db_.get_name(r))] < 2; });
    } else if (pq.has_sizedupe) {
        std::unordered_map<u64, u32> counts;
        counts.reserve(res.entries.size());
        for (EntryRef r : res.entries) if (!r.is_dir()) ++counts[db_.get_size(r)];
        std::erase_if(res.entries, [&](EntryRef r) { return r.is_dir() || counts[db_.get_size(r)] < 2; });
    }

    // Update narrowing cache before non-Name sort (keep results cleanly cached for next keystroke!)
    if (pq.is_simple_and_refinable && !res.cancelled && res.entries.size() <= 400000) {
        cache_valid_    = true;
        cache_db_epoch_ = db_epoch;
        cache_query_    = std::string(raw_query);
        cache_opts_     = opts;
        cache_entries_  = res.entries;
    } else if (raw_query.empty()) {
        cache_valid_ = false;
    }

    // Apply sort: ZERO-SORT when Name ASC & database is master-sorted!
    if (!(sort.column == SortColumn::Name && sort.ascending && db_.is_master_sorted())) {
        sort_results(res.entries, sort);
    }

    const auto t1 = std::chrono::steady_clock::now();
    res.elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    return res;
}

void QueryEngine::sort_results(std::vector<EntryRef>& entries, SortSpec sort) const {
    if (entries.size() <= 1) return;

    const bool asc = sort.ascending;
    switch (sort.column) {
        case SortColumn::Name: {
            if (db_.is_master_sorted()) {
                // Dirs are already ordered by index, files are already ordered by index!
                std::sort(entries.begin(), entries.end(), [&](EntryRef a, EntryRef b) {
                    if (a.is_dir() != b.is_dir()) return a.is_dir();
                    return asc ? (a.index() < b.index()) : (a.index() > b.index());
                });
            } else {
                std::sort(entries.begin(), entries.end(), [&](EntryRef a, EntryRef b) {
                    if (a.is_dir() != b.is_dir()) return a.is_dir();
                    const int c = compare_nocase_ascii(db_.get_name(a), db_.get_name(b));
                    return asc ? (c < 0) : (c > 0);
                });
            }
            break;
        }
        case SortColumn::Size: {
            std::sort(entries.begin(), entries.end(), [&](EntryRef a, EntryRef b) {
                if (a.is_dir() != b.is_dir()) return asc ? a.is_dir() : !a.is_dir();
                const u64 sa = db_.get_size(a);
                const u64 sb = db_.get_size(b);
                if (sa != sb) return asc ? (sa < sb) : (sa > sb);
                return a.index() < b.index();
            });
            break;
        }
        case SortColumn::DateModified: {
            std::sort(entries.begin(), entries.end(), [&](EntryRef a, EntryRef b) {
                const u64 ma = db_.get_mtime(a);
                const u64 mb = db_.get_mtime(b);
                if (ma != mb) return asc ? (ma < mb) : (ma > mb);
                return a.raw < b.raw;
            });
            break;
        }
        case SortColumn::DateCreated: {
            std::sort(entries.begin(), entries.end(), [&](EntryRef a, EntryRef b) {
                const u64 ca = db_.get_ctime(a);
                const u64 cb = db_.get_ctime(b);
                if (ca != cb) return asc ? (ca < cb) : (ca > cb);
                return a.raw < b.raw;
            });
            break;
        }
        case SortColumn::Extension: {
            std::sort(entries.begin(), entries.end(), [&](EntryRef a, EntryRef b) {
                if (a.is_dir() != b.is_dir()) return a.is_dir();
                const int c = compare_nocase_ascii(db_.get_ext_name(a), db_.get_ext_name(b));
                if (c != 0) return asc ? (c < 0) : (c > 0);
                return a.index() < b.index();
            });
            break;
        }
        case SortColumn::Path: {
            // Pre-compute parent dir rank once for O(N log N) without string allocations inside comparator!
            const u32 nd = db_.dirs().size();
            std::vector<u32> dir_rank(nd, 0);
            std::vector<std::pair<std::string, u32>> dpaths;
            dpaths.reserve(nd);
            std::string tmp;
            for (u32 d = 0; d < nd; ++d) {
                if (!db_.dirs().alive[d]) continue;
                db_.get_dir_path(d, tmp);
                dpaths.emplace_back(to_lower_ascii(tmp), d);
            }
            std::sort(dpaths.begin(), dpaths.end(),
                      [](const auto& x, const auto& y) { return x.first < y.first; });
            for (u32 r = 0; r < dpaths.size(); ++r) dir_rank[dpaths[r].second] = r + 1;

            std::sort(entries.begin(), entries.end(), [&](EntryRef a, EntryRef b) {
                const u32 pa = db_.get_parent_dir(a);
                const u32 pb = db_.get_parent_dir(b);
                const u32 ra = (pa < nd) ? dir_rank[pa] : 0;
                const u32 rb = (pb < nd) ? dir_rank[pb] : 0;
                if (ra != rb) return asc ? (ra < rb) : (ra > rb);
                return a.raw < b.raw;
            });
            break;
        }
    }
}

std::vector<MatchSpan> QueryEngine::compute_highlights(
    std::string_view filename,
    const std::vector<std::string>& literals,
    const std::vector<std::string>& pinyins,
    bool case_sensitive,
    bool use_pinyin) {

    std::vector<MatchSpan> spans;
    if (filename.empty()) return spans;

    for (const auto& lit : literals) {
        if (lit.empty()) continue;
        const size_t pos = case_sensitive
            ? find_case_simd(filename, lit)
            : find_nocase_simd(filename, to_lower_ascii(lit));
        if (pos != std::string_view::npos) {
            spans.push_back(MatchSpan{ static_cast<u16>(pos), static_cast<u16>(lit.size()) });
        }
    }

    if (spans.empty() && use_pinyin && !pinyins.empty()) {
        for (const auto& py : pinyins) {
            const MatchSpan sp = find_pinyin_highlight_span(filename, py);
            if (sp.length > 0) spans.push_back(sp);
        }
    }

    if (spans.size() > 1) {
        std::sort(spans.begin(), spans.end(),
                  [](const MatchSpan& a, const MatchSpan& b) { return a.start < b.start; });
        std::vector<MatchSpan> merged;
        merged.push_back(spans[0]);
        for (size_t i = 1; i < spans.size(); ++i) {
            auto& back = merged.back();
            if (spans[i].start <= back.start + back.length) {
                const u16 end = std::max<u16>(static_cast<u16>(back.start + back.length),
                                              static_cast<u16>(spans[i].start + spans[i].length));
                back.length = static_cast<u16>(end - back.start);
            } else {
                merged.push_back(spans[i]);
            }
        }
        spans.swap(merged);
    }
    return spans;
}

} // namespace hs

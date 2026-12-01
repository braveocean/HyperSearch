#include "query/query_engine.h"
#include "core/block_arena.h"
#include "core/pinyin.h"
#include "core/simd_search.h"
#include "core/thread_pool.h"
#include "core/utf8.h"

#include <windows.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <unordered_map>
#include <unordered_set>

namespace hs {

namespace {

// Compact bitset (2.56M dirs = 320 KB -> fits inside CPU L2/L3 Cache!)
struct Bitset {
    std::vector<u64> words;
    void resize(size_t n_bits, bool val = false) {
        words.assign((n_bits + 63) >> 6, val ? ~0ULL : 0ULL);
    }
    inline void set(u32 bit) noexcept { words[bit >> 6] |= (1ULL << (bit & 63)); }
    inline bool test(u32 bit) const noexcept { return (words[bit >> 6] & (1ULL << (bit & 63))) != 0; }
};

inline bool starts_with_nocase(std::string_view hay, std::string_view pref_lower) noexcept {
    if (pref_lower.size() > hay.size()) return false;
    for (size_t i = 0; i < pref_lower.size(); ++i) {
        if (ascii_lower(hay[i]) != pref_lower[i]) return false;
    }
    return true;
}

inline bool starts_with_case(std::string_view hay, std::string_view pref) noexcept {
    return hay.size() >= pref.size() && std::memcmp(hay.data(), pref.data(), pref.size()) == 0;
}

inline bool ends_with_nocase(std::string_view hay, std::string_view suf_lower) noexcept {
    if (suf_lower.size() > hay.size()) return false;
    const size_t off = hay.size() - suf_lower.size();
    for (size_t i = 0; i < suf_lower.size(); ++i) {
        if (ascii_lower(hay[off + i]) != suf_lower[i]) return false;
    }
    return true;
}

inline bool ends_with_case(std::string_view hay, std::string_view suf) noexcept {
    if (suf.size() > hay.size()) return false;
    return std::memcmp(hay.data() + (hay.size() - suf.size()), suf.data(), suf.size()) == 0;
}

// Resolve logical sorted index `k` skipping `dead` (sorted base IDs) and merging `delta` (sorted by rank)
inline u32 resolve_virtual_sorted_idx(u32 k, bool clean,
                                      const std::vector<u32>& dead,
                                      const std::vector<VirtualDeltaItem>& delta) noexcept {
    if (clean) return k;

    // 1. Check if logical position `k` lands on a delta/renamed item
    size_t j = 0;
    if (!delta.empty()) {
        size_t lo = 0, hi = delta.size();
        while (lo < hi) {
            const size_t mid = lo + ((hi - lo) >> 1);
            if (static_cast<size_t>(delta[mid].base_rank) + mid < k) lo = mid + 1;
            else hi = mid;
        }
        j = lo;
        if (j < delta.size() && static_cast<size_t>(delta[j].base_rank) + j == k) {
            return delta[j].entry_idx;
        }
    }

    // 2. Map live-base rank `b_rank = k - j` to physical base index skipping `dead`
    const u32 b_rank = k - static_cast<u32>(j);
    if (dead.empty()) return b_rank;

    size_t lo = 0, hi = dead.size();
    while (lo < hi) {
        const size_t mid = lo + ((hi - lo) >> 1);
        if (dead[mid] - static_cast<u32>(mid) <= b_rank) lo = mid + 1;
        else hi = mid;
    }
    return b_rank + static_cast<u32>(lo);
}

enum class DirFilterMode : u8 {
    ParentExact, // parent:D:\Foo -> exact pdir match only
    DirOnly,     // d:\engine\ (trailing '\') -> dir itself or pdir in allowed_dirs
    SplitSlash,  // d:\engine (contains '\', not trailing) -> allowed_dirs OR (tail_dirs + starts_with(name))
    PathOrName,  // path:engine (no '\') -> allowed_dirs OR contains(name)
};

struct CompiledClause {
    const AndClause* raw = nullptr;
    bool allow_dirs  = true;
    bool allow_files = true;
    bool has_ext_filter = false;
    u8   single_ext8 = CompactExtColumn::kRareSentinel; // < 255 if exactly 1 fast ext_id allowed
    bool rare_ext_only = false;                         // true if only ext_ids >= 255 allowed
    std::vector<u8> ext_mask; // indexed by ext_id (0..ext_count)

    // Pre-computed L1/L2-cache dir bitsets
    struct DirFilter {
        DirFilterMode mode = DirFilterMode::DirOnly;
        Bitset allowed_dirs;
        Bitset tail_dirs;       // Used only by SplitSlash
        bool   negated = false;
        std::string dir_suffix; // Lowercased if !case_sensitive
        std::string name_prefix;
        const QueryTerm* term = nullptr;
    };
    std::vector<DirFilter> dir_filters;

    // Pre-computed non-empty directory bitset for O(1) `empty:` queries!
    bool   has_empty_dir_filter = false;
    bool   empty_dir_negated = false;
    Bitset non_empty_dirs;

    // Fast metadata predicates (evaluated BEFORE decoding BlockNameArena!)
    std::vector<const QueryTerm*> meta_terms;
    // Name / content / remaining predicates (evaluated AFTER decoding name)
    std::vector<const QueryTerm*> name_terms;

    // Combined 256-bit bigram Bloom mask across ALL positive name terms (including pinyin terms!)
    Bloom256         bloom_mask{};
    bool             needs_name = false;
    bool             has_pinyin_term = false;
    u16              fuzzy_pinyin = kFuzzyDefault;
    const QueryTerm* primary_pinyin = nullptr;
    FuzzyCharFilter  primary_pinyin_filter{};
};

bool search_file_content_mmap(const FileDatabase& db, EntryRef ref, const QueryTerm& term) {
    if (ref.is_dir()) return false;
    const u64 fsz = db.get_size(ref);
    if (fsz == 0 || fsz > 128ULL * 1024ULL * 1024ULL) return false;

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

// Extract bigram bloom bits from all literal >=2-char runs inside a wildcard pattern (e.g. "vulkan_*.hlsl")
Bloom256 extract_wildcard_bloom(std::string_view pat) noexcept {
    Bloom256 mask{};
    size_t run_start = 0;
    for (size_t i = 0; i <= pat.size(); ++i) {
        if (i == pat.size() || pat[i] == '*' || pat[i] == '?') {
            if (i - run_start >= 2) {
                mask.add_bigrams_nocase(pat.substr(run_start, i - run_start));
            }
            run_start = i + 1;
        }
    }
    return mask;
}

CompiledClause compile_clause(const FileDatabase& db, const AndClause& clause,
                              QuickFilter qf, const std::vector<u8>& qf_ext_mask,
                              u16 fuzzy_pinyin,
                              const std::atomic<u64>* cancel_gen, u64 expected_gen) {
    CompiledClause cc;
    cc.raw = &clause;
    cc.fuzzy_pinyin = fuzzy_pinyin;

    auto is_cancelled = [&]() noexcept {
        return cancel_gen && cancel_gen->load(std::memory_order_relaxed) != expected_gen;
    };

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
        if (is_cancelled()) break;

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
        if (t.kind == TermKind::EmptyDir) {
            if (!t.negated) cc.allow_files = false;
            if (!cc.has_empty_dir_filter) {
                cc.has_empty_dir_filter = true;
                cc.empty_dir_negated = t.negated;
                cc.non_empty_dirs.resize(num_dirs, false);
                const auto& dirs = db.dirs();
                for (u32 i = 0; i < dirs.size(); ++i) {
                    if (dirs.is_alive(i) && dirs.parent_dir[i] < num_dirs) {
                        cc.non_empty_dirs.set(dirs.parent_dir[i]);
                    }
                }
                const auto& files = db.files();
                for (u32 i = 0; i < files.size(); ++i) {
                    if (files.is_alive(i)) {
                        const u32 pd = files.get_parent_dir(i);
                        if (pd < num_dirs) cc.non_empty_dirs.set(pd);
                    }
                }
            }
            continue;
        }
        if (t.kind == TermKind::ParentPath) {
            CompiledClause::DirFilter df;
            df.mode = DirFilterMode::ParentExact;
            df.allowed_dirs.resize(num_dirs, false);
            df.negated = t.negated;
            df.term = &t;

            auto& pool = ThreadPool::global();
            const u32 nthreads = pool.thread_count();
            std::vector<std::vector<u32>> hits(nthreads);
            pool.parallel_for(num_dirs, 8192, [&](u32 tid, size_t b, size_t e) {
                auto& local = hits[tid];
                std::string pbuf;
                pbuf.reserve(256);
                const auto& dirs = db.dirs();
                for (size_t d = b; d < e; ++d) {
                    if ((d & 4095u) == 0 && is_cancelled()) return;
                    if (!dirs.is_alive(static_cast<u32>(d))) continue;
                    db.get_dir_path(static_cast<u32>(d), pbuf);
                    if (compare_nocase_ascii(pbuf, t.text) == 0) {
                        local.push_back(static_cast<u32>(d));
                    }
                }
            });
            for (const auto& h : hits) {
                for (u32 d : h) df.allowed_dirs.set(d);
            }
            cc.dir_filters.push_back(std::move(df));
            continue;
        }
        if (t.kind == TermKind::PathSubstr) {
            CompiledClause::DirFilter df;
            df.allowed_dirs.resize(num_dirs, false);
            df.negated = t.negated;
            df.term = &t;

            const std::string& pat = t.case_sensitive ? t.text : t.text_lower;
            const bool trailing_slash = (!pat.empty() && pat.back() == '\\');
            const size_t last_slash = pat.rfind('\\');

            if (trailing_slash) {
                df.mode = DirFilterMode::DirOnly;
            } else if (last_slash != std::string::npos) {
                df.mode = DirFilterMode::SplitSlash;
                df.dir_suffix  = pat.substr(0, last_slash);
                df.name_prefix = pat.substr(last_slash + 1);
                df.tail_dirs.resize(num_dirs, false);
                cc.needs_name = true;
            } else {
                df.mode = DirFilterMode::PathOrName;
                cc.needs_name = true;
            }

            // Drive-letter prefix optimization: ':' is illegal in Windows filenames, so "<drive>:\"
            // can ONLY match directories on volumes whose root_path starts with "<drive>:"!
            // Skips 65%-85% of directories in 1 integer check with ZERO path reconstruction!
            bool vol_filter = false;
            bool vol_ok[128] = {};
            if (pat.size() >= 3 && pat[1] == ':' && pat[2] == '\\' &&
                ((pat[0] >= 'a' && pat[0] <= 'z') || (pat[0] >= 'A' && pat[0] <= 'Z'))) {
                vol_filter = true;
                const char drv_lo = ascii_lower(pat[0]);
                for (const auto& v : db.volumes()) {
                    if (v.volume_id < 128 && v.root_path.size() >= 2 &&
                        ascii_lower(v.root_path[0]) == drv_lo && v.root_path[1] == ':') {
                        vol_ok[v.volume_id] = true;
                    }
                }
            }

            // Lock-free parallel ancestor propagation:
            // state: 0=unknown, 1=not_allowed, 2=allowed (propagates O(1) to all descendants!), 3=tail_only
            std::unique_ptr<std::atomic<u8>[]> dir_state(new std::atomic<u8>[num_dirs]);
            for (u32 i = 0; i < num_dirs; ++i) dir_state[i].store(0, std::memory_order_relaxed);

            auto& pool = ThreadPool::global();
            const auto& dirs = db.dirs();

            pool.parallel_for(num_dirs, 4096, [&](u32, size_t b, size_t e) {
                std::string pbuf;
                pbuf.reserve(256);
                char seg_buf[1024];
                u32 chain[128];

                for (size_t di = b; di < e; ++di) {
                    if ((di & 4095u) == 0 && is_cancelled()) return;
                    const u32 d = static_cast<u32>(di);
                    if (dir_state[d].load(std::memory_order_relaxed) != 0) continue;
                    if (!dirs.is_alive(d)) {
                        dir_state[d].store(1, std::memory_order_relaxed);
                        continue;
                    }
                    if (vol_filter && !vol_ok[dirs.vol_id(d)]) {
                        dir_state[d].store(1, std::memory_order_relaxed);
                        continue;
                    }

                    // Walk up parent chain until root or already-classified ancestor!
                    u32 depth = 0;
                    u32 cur = d;
                    u8 anc_state = 0;
                    u32 known_anc = kInvalidId;
                    while (cur != kInvalidId && cur < num_dirs && depth < 128) {
                        const u8 st = dir_state[cur].load(std::memory_order_relaxed);
                        if (st != 0) {
                            anc_state = st;
                            known_anc = cur;
                            break;
                        }
                        chain[depth++] = cur;
                        cur = dirs.parent_dir[cur];
                    }

                    // Fast path: ancestor already matched -> ALL descendants automatically match (0 string ops!)
                    if (anc_state == 2) {
                        for (u32 k = 0; k < depth; ++k) {
                            dir_state[chain[k]].store(2, std::memory_order_relaxed);
                        }
                        continue;
                    }

                    // Build path incrementally top-down from known_anc (or root) and stop as soon as any ancestor matches!
                    pbuf.clear();
                    if (known_anc != kInvalidId) {
                        db.get_dir_path(known_anc, pbuf);
                    }
                    for (u32 k = depth; k-- > 0;) {
                        const u32 node = chain[k];
                        if (!pbuf.empty()) pbuf.push_back('\\');
                        const auto seg = dirs.get_name_buf(node, seg_buf, sizeof(seg_buf));
                        pbuf.append(seg.data(), seg.size());

                        if (trailing_slash) pbuf.push_back('\\');
                        const bool hit = t.case_sensitive
                            ? contains_case_simd(pbuf, pat)
                            : contains_nocase_simd(pbuf, pat);
                        if (trailing_slash) pbuf.pop_back();

                        if (hit) {
                            // Propagate match to node AND all remaining descendants in chain[]!
                            for (u32 rem = 0; rem <= k; ++rem) {
                                dir_state[chain[rem]].store(2, std::memory_order_relaxed);
                            }
                            break;
                        }
                        u8 st_val = 1;
                        if (df.mode == DirFilterMode::SplitSlash) {
                            const bool tail_ok = df.dir_suffix.empty() ||
                                (t.case_sensitive ? ends_with_case(pbuf, df.dir_suffix)
                                                  : ends_with_nocase(pbuf, df.dir_suffix));
                            if (tail_ok) st_val = 3;
                        }
                        dir_state[node].store(st_val, std::memory_order_relaxed);
                    }
                }
            });

            if (!is_cancelled()) {
                for (u32 d = 0; d < num_dirs; ++d) {
                    const u8 st = dir_state[d].load(std::memory_order_relaxed);
                    if (st == 2) df.allowed_dirs.set(d);
                    else if (st == 3 && df.mode == DirFilterMode::SplitSlash) df.tail_dirs.set(d);
                }
            }
            cc.dir_filters.push_back(std::move(df));
            continue;
        }

        // Classify cheap metadata-only terms vs name/content terms
        switch (t.kind) {
            case TermKind::SizeRange:
            case TermKind::DateModRange:
            case TermKind::DateCreRange:
            case TermKind::AttribMask:
            case TermKind::DepthRange:
            case TermKind::ExtList: // negated ext list
                cc.meta_terms.push_back(&t);
                break;

            default:
                cc.needs_name = true;
                cc.name_terms.push_back(&t);
                if (!t.negated) {
                    if ((t.kind == TermKind::Substring || t.kind == TermKind::ExactName) &&
                        t.text_lower.size() >= 2) {
                        cc.bloom_mask.add_bigrams_nocase(t.text_lower);
                        if (t.allow_pinyin) {
                            cc.has_pinyin_term = true;
                            if (!cc.primary_pinyin || t.text_lower.size() > cc.primary_pinyin->text_lower.size()) {
                                cc.primary_pinyin = &t;
                            }
                        }
                    } else if (t.kind == TermKind::Substring && t.allow_pinyin) {
                        cc.has_pinyin_term = true;
                        if (!cc.primary_pinyin) cc.primary_pinyin = &t;
                    } else if (t.kind == TermKind::Wildcard && !t.match_path) {
                        cc.bloom_mask.merge(extract_wildcard_bloom(t.text));
                    } else if (t.kind == TermKind::Regex && !t.match_path && t.regex &&
                               t.regex->literal_prefilter().size() >= 2) {
                        cc.bloom_mask.add_bigrams_nocase(t.regex->literal_prefilter());
                    }
                }
                break;
        }
    }

    if (cc.has_ext_filter) {
        u32 cnt_fast = 0;
        u32 cnt_rare = 0;
        u8  only_e8  = CompactExtColumn::kRareSentinel;
        const size_t lim_fast = std::min<size_t>(cc.ext_mask.size(), CompactExtColumn::kRareSentinel);
        for (size_t i = 0; i < lim_fast; ++i) {
            if (cc.ext_mask[i]) { ++cnt_fast; only_e8 = static_cast<u8>(i); }
        }
        for (size_t i = lim_fast; i < cc.ext_mask.size(); ++i) {
            if (cc.ext_mask[i]) ++cnt_rare;
        }
        if (cnt_fast == 1 && cnt_rare == 0) cc.single_ext8 = only_e8;
        else if (cnt_fast == 0 && cnt_rare > 0) cc.rare_ext_only = true;
        else if (cnt_fast == 0 && cnt_rare == 0) cc.allow_files = false;
    }

    if (cc.primary_pinyin) {
        cc.primary_pinyin_filter = build_fuzzy_char_filter(cc.primary_pinyin->text_lower, cc.fuzzy_pinyin);
    }

    return cc;
}

// Fast metadata-only filter check (ZERO filename decompression!)
inline bool eval_meta_on_entry(const FileDatabase& db, EntryRef ref, const CompiledClause& cc) noexcept {
    if (ref.is_dir()) {
        if (!cc.allow_dirs) return false;
        if (cc.has_empty_dir_filter) {
            const bool is_empty = !cc.non_empty_dirs.test(ref.index());
            if (cc.empty_dir_negated ? is_empty : !is_empty) return false;
        }
    } else {
        if (!cc.allow_files) return false;
        if (cc.has_empty_dir_filter && !cc.empty_dir_negated) return false;
        if (cc.has_ext_filter) {
            const u8 e8 = db.files().exts.ext_id8[ref.index()];
            const u16 eid = (e8 != CompactExtColumn::kRareSentinel)
                ? static_cast<u16>(e8)
                : db.files().get_ext_id(ref.index());
            if (eid >= cc.ext_mask.size() || !cc.ext_mask[eid]) return false;
        }
    }

    const u32 pdir = db.get_parent_dir(ref);
    for (const auto& df : cc.dir_filters) {
        if (df.mode == DirFilterMode::ParentExact) {
            bool hit = (pdir != kInvalidId) && df.allowed_dirs.test(pdir);
            if (df.negated) hit = !hit;
            if (!hit) return false;
        } else if (df.mode == DirFilterMode::DirOnly) {
            bool hit = ref.is_dir() ? df.allowed_dirs.test(ref.index())
                                    : (pdir != kInvalidId && df.allowed_dirs.test(pdir));
            if (df.negated) hit = !hit;
            if (!hit) return false;
        } else if (df.mode == DirFilterMode::SplitSlash) {
            if (ref.is_dir()) {
                bool hit = df.allowed_dirs.test(ref.index());
                if (df.negated) hit = !hit;
                if (!hit) return false;
            } else if (!df.negated) {
                // Can ONLY match if pdir is in allowed_dirs OR tail_dirs!
                if (pdir == kInvalidId || (!df.allowed_dirs.test(pdir) && !df.tail_dirs.test(pdir))) {
                    return false;
                }
            } else {
                // Negated: if pdir is already in allowed_dirs, guaranteed rejected!
                if (pdir != kInvalidId && df.allowed_dirs.test(pdir)) return false;
            }
        } else if (df.mode == DirFilterMode::PathOrName) {
            if (ref.is_dir()) {
                bool hit = df.allowed_dirs.test(ref.index());
                if (df.negated) hit = !hit;
                if (!hit) return false;
            } else if (df.negated && pdir != kInvalidId && df.allowed_dirs.test(pdir)) {
                return false;
            }
        }
    }

    for (const QueryTerm* tp : cc.meta_terms) {
        const QueryTerm& t = *tp;
        bool hit = false;
        switch (t.kind) {
            case TermKind::SizeRange: {
                if (!ref.is_dir()) {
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
            case TermKind::AttribMask: {
                hit = (db.get_attrs(ref) & t.attr_mask) == t.attr_mask;
                break;
            }
            case TermKind::DepthRange: {
                const u32 depth = (pdir == kInvalidId) ? 0u : (db.get_dir_depth(pdir) + 1u);
                hit = (depth >= t.min_u64 && depth <= t.max_u64);
                break;
            }
            case TermKind::ExtList: {
                if (!ref.is_dir()) {
                    const std::string_view ext = db.get_ext_name(ref);
                    for (const auto& e : t.ext_list) {
                        if (ext == e) { hit = true; break; }
                    }
                }
                break;
            }
            default: hit = true; break;
        }
        if (t.negated ? hit : !hit) return false;
    }

    return true;
}

// Name & remaining predicates check (given already-decoded `name`, ZERO extra decode!)
inline bool eval_name_on_entry(const FileDatabase& db, EntryRef ref, std::string_view name,
                               const CompiledClause& cc, bool check_pinyin,
                               std::string& scratch_path) {
    // Finish SplitSlash / PathOrName dir_filters that depend on `name` for files
    if (!ref.is_dir()) {
        const u32 pdir = db.files().get_parent_dir(ref.index());
        for (const auto& df : cc.dir_filters) {
            if (df.mode == DirFilterMode::SplitSlash) {
                bool hit = (pdir != kInvalidId && df.allowed_dirs.test(pdir));
                if (!hit && pdir != kInvalidId && df.tail_dirs.test(pdir)) {
                    hit = df.term->case_sensitive
                        ? starts_with_case(name, df.name_prefix)
                        : starts_with_nocase(name, df.name_prefix);
                }
                if (df.negated) hit = !hit;
                if (!hit) return false;
            } else if (df.mode == DirFilterMode::PathOrName) {
                bool hit = (pdir != kInvalidId && df.allowed_dirs.test(pdir));
                if (!hit) {
                    hit = df.term->case_sensitive
                        ? contains_case_simd(name, df.term->text)
                        : contains_nocase_simd(name, df.term->text_lower);
                }
                if (df.negated) hit = !hit;
                if (!hit) return false;
            }
        }
    }

    for (const QueryTerm* tp : cc.name_terms) {
        const QueryTerm& t = *tp;
        bool hit = false;
        switch (t.kind) {
            case TermKind::Substring: {
                if (t.whole_word) {
                    hit = contains_whole_word(name, t.case_sensitive ? t.text : t.text_lower, t.case_sensitive);
                } else if (t.case_sensitive) {
                    hit = contains_case_simd(name, t.text);
                } else {
                    hit = contains_nocase_simd(name, t.text_lower);
                    if (!hit && check_pinyin && t.allow_pinyin && has_non_ascii_fast(name)) {
                        hit = match_pinyin_fuzzy(name, t.text_lower, cc.fuzzy_pinyin);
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
            case TermKind::LenRange: {
                const u64 len = name.size();
                hit = (len >= t.min_u64 && len <= t.max_u64);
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
        if (t.negated ? hit : !hit) return false;
    }

    return true;
}

inline bool eval_clause_full(const FileDatabase& db, EntryRef ref, std::string_view name,
                             const CompiledClause& cc, bool check_pinyin, std::string& scratch) {
    return eval_meta_on_entry(db, ref, cc) &&
           (!cc.needs_name || eval_name_on_entry(db, ref, name, cc, check_pinyin, scratch));
}

// Parallel 32-bit LSD Radix Sort for (u32 key, EntryRef) pairs with cancellation support!
struct KeyedEntry {
    u32      key;
    EntryRef ref;
};

bool parallel_radix_sort_keyed(std::vector<KeyedEntry>& items,
                               const std::atomic<u64>* cancel_gen, u64 expected_gen) {
    const size_t n = items.size();
    if (n <= 1) return true;

    auto is_cancelled = [&]() noexcept {
        return cancel_gen && cancel_gen->load(std::memory_order_relaxed) != expected_gen;
    };

    auto& pool = ThreadPool::global();
    const u32 nthreads = (n >= 65536) ? pool.thread_count() : 1u;

    std::vector<KeyedEntry> tmp(n);
    std::vector<KeyedEntry>* src = &items;
    std::vector<KeyedEntry>* dst = &tmp;

    std::vector<size_t> cuts(nthreads + 1);
    for (u32 t = 0; t <= nthreads; ++t) cuts[t] = (n * t) / nthreads;

    std::vector<std::array<u32, 256>> local_counts(nthreads);
    std::vector<std::array<u32, 256>> local_offsets(nthreads);

    for (int pass = 0; pass < 4; ++pass) {
        if (is_cancelled()) return false;
        const int shift = pass * 8;
        const KeyedEntry* sdata = src->data();
        KeyedEntry* ddata = dst->data();

        if (nthreads == 1) {
            u32 counts[256] = {};
            for (size_t i = 0; i < n; ++i) ++counts[(sdata[i].key >> shift) & 0xFFu];
            bool trivial = false;
            for (int b = 0; b < 256; ++b) if (counts[b] == n) { trivial = true; break; }
            if (trivial) continue;

            u32 offsets[256];
            u32 sum = 0;
            for (int b = 0; b < 256; ++b) { offsets[b] = sum; sum += counts[b]; }
            for (size_t i = 0; i < n; ++i) {
                ddata[offsets[(sdata[i].key >> shift) & 0xFFu]++] = sdata[i];
            }
        } else {
            pool.parallel_for(nthreads, 1, [&](u32, size_t tb, size_t te) {
                for (size_t t = tb; t < te; ++t) {
                    auto& c = local_counts[t];
                    c.fill(0);
                    for (size_t i = cuts[t]; i < cuts[t + 1]; ++i) {
                        ++c[(sdata[i].key >> shift) & 0xFFu];
                    }
                }
            });
            if (is_cancelled()) return false;

            bool trivial = false;
            u32 sum = 0;
            for (int b = 0; b < 256; ++b) {
                u32 btot = 0;
                for (u32 t = 0; t < nthreads; ++t) {
                    local_offsets[t][b] = sum;
                    sum += local_counts[t][b];
                    btot += local_counts[t][b];
                }
                if (btot == n) { trivial = true; break; }
            }
            if (trivial) continue;

            pool.parallel_for(nthreads, 1, [&](u32, size_t tb, size_t te) {
                for (size_t t = tb; t < te; ++t) {
                    auto off = local_offsets[t];
                    for (size_t i = cuts[t]; i < cuts[t + 1]; ++i) {
                        const KeyedEntry ke = sdata[i];
                        ddata[off[(ke.key >> shift) & 0xFFu]++] = ke;
                    }
                }
            });
        }
        std::swap(src, dst);
    }

    if (src != &items) items.swap(*src);
    return true;
}

// Helper to build VirtualAll dead + delta overlay for a table (DirTable or FileTable)
template <typename Table>
void build_virtual_overlay(const Table& tbl, const ExtInterner& interner,
                           u32& out_live_count,
                           bool& out_clean,
                           std::vector<u32>& out_dead,
                           std::vector<VirtualDeltaItem>& out_delta) {
    const u32 bc = tbl.base_count();
    const u32 total = tbl.size();

    if (tbl.dead_base_ids.empty() && tbl.delta_count() == 0 && tbl.renamed_base.empty()) {
        out_live_count = bc;
        out_clean = true;
        return;
    }

    out_clean = false;
    // Dead list = dead_base_ids U renamed_base keys (sorted)
    out_dead = tbl.dead_base_ids;
    if (!tbl.renamed_base.empty()) {
        for (const auto& [idx, _] : tbl.renamed_base) {
            if (tbl.is_alive(idx)) out_dead.push_back(idx);
        }
        std::sort(out_dead.begin(), out_dead.end());
        out_dead.erase(std::unique(out_dead.begin(), out_dead.end()), out_dead.end());
    }

    // Collect live renamed base entries + live delta entries
    std::vector<std::pair<std::string, u32>> extras;
    extras.reserve(tbl.delta_count() + tbl.renamed_base.size());
    std::string tmp;
    for (const auto& [idx, _] : tbl.renamed_base) {
        if (tbl.is_alive(idx)) {
            tbl.get_name(idx, tmp, interner);
            extras.emplace_back(tmp, idx);
        }
    }
    for (u32 i = bc; i < total; ++i) {
        if (tbl.is_alive(i)) {
            tbl.get_name(i, tmp, interner);
            extras.emplace_back(tmp, i);
        }
    }
    std::sort(extras.begin(), extras.end(), [](const auto& a, const auto& b) {
        return compare_nocase_ascii(a.first, b.first) < 0;
    });

    const auto ext_lk = tbl.ext_lookup(interner);
    out_delta.reserve(extras.size());
    for (const auto& [nm, idx] : extras) {
        const u32 raw_lb = tbl.base_names.lower_bound_nocase(nm, ext_lk);
        const u32 dead_before = static_cast<u32>(
            std::lower_bound(out_dead.begin(), out_dead.end(), raw_lb) - out_dead.begin());
        out_delta.push_back(VirtualDeltaItem{ raw_lb - dead_before, idx });
    }

    const u32 live_base = bc - static_cast<u32>(out_dead.size());
    out_live_count = live_base + static_cast<u32>(out_delta.size());
}

} // namespace

// --- QueryResult::entry_at ---

EntryRef QueryResult::entry_at(const FileDatabase& db, size_t row) const noexcept {
    if (!virtual_all) {
        return (row < entries.size()) ? entries[row] : EntryRef{};
    }
    const size_t total = static_cast<size_t>(virtual_dir_count) + virtual_file_count;
    if (row >= total) return EntryRef{};

    if (virtual_sort.column == SortColumn::Name) {
        if (row < virtual_dir_count) {
            const u32 k = virtual_sort.ascending
                ? static_cast<u32>(row)
                : (virtual_dir_count - 1u - static_cast<u32>(row));
            return EntryRef::make_dir(resolve_virtual_sorted_idx(
                k, virtual_dirs_clean, virtual_dead_dirs, virtual_delta_dirs));
        }
        const u32 frow = static_cast<u32>(row - virtual_dir_count);
        const u32 k = virtual_sort.ascending
            ? frow
            : (virtual_file_count - 1u - frow);
        return EntryRef::make_file(resolve_virtual_sorted_idx(
            k, virtual_files_clean, virtual_dead_files, virtual_delta_files));
    }

    if (virtual_sort.column == SortColumn::Size) {
        const auto& perm = db.files().sort_by_size;
        if (virtual_sort.ascending) {
            if (row < virtual_dir_count) return EntryRef::make_dir(static_cast<u32>(row));
            const size_t frow = row - virtual_dir_count;
            return (frow < perm.size()) ? EntryRef::make_file(perm[frow]) : EntryRef{};
        } else {
            if (row < virtual_file_count) {
                const size_t idx = virtual_file_count - 1u - row;
                return (idx < perm.size()) ? EntryRef::make_file(perm[idx]) : EntryRef{};
            }
            const size_t drow = row - virtual_file_count;
            return (drow < virtual_dir_count) ? EntryRef::make_dir(static_cast<u32>(drow)) : EntryRef{};
        }
    }

    if (virtual_sort.column == SortColumn::DateModified) {
        const auto& perm = db.files().sort_by_mtime;
        if (row < virtual_dir_count) {
            return EntryRef::make_dir(static_cast<u32>(row));
        }
        const size_t frow = row - virtual_dir_count;
        if (frow >= virtual_file_count || perm.size() < virtual_file_count) return EntryRef{};
        const size_t idx = virtual_sort.ascending ? frow : (virtual_file_count - 1u - frow);
        return EntryRef::make_file(perm[idx]);
    }

    return EntryRef{};
}

// --- QueryEngine ---

QueryEngine::QueryEngine(const FileDatabase& db) : db_(db) {}

QueryResult QueryEngine::execute(
    std::string_view raw_query,
    const SearchOptions& opts,
    SortSpec sort,
    const std::atomic<u64>* cancel_gen,
    u64 expected_gen,
    bool allow_virtual_all) {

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

    // --- Path 0: Zero-Materialization Virtual View for Unfiltered Empty Queries! (0.01 ms, 0 MB!) ---
    if (allow_virtual_all && pq.or_clauses.empty() && opts.filter == QuickFilter::All &&
        !pq.has_dupe && !pq.has_sizedupe && db_.is_base_sorted()) {
        const auto& dirs  = db_.dirs();
        const auto& files = db_.files();
        const bool small_overlay =
            (dirs.dead_base_ids.size() + dirs.delta_count() + dirs.renamed_base.size() <= 8192) &&
            (files.dead_base_ids.size() + files.delta_count() + files.renamed_base.size() <= 8192);
        const bool clean_all =
            dirs.dead_base_ids.empty() && dirs.delta_count() == 0 && dirs.renamed_base.empty() &&
            files.dead_base_ids.empty() && files.delta_count() == 0 && files.renamed_base.empty();

        if (sort.column == SortColumn::Name && small_overlay) {
            res.virtual_all      = true;
            res.used_virtual_all = true;
            res.virtual_sort     = sort;
            res.virtual_db_epoch = db_epoch;
            build_virtual_overlay(dirs, db_.exts(), res.virtual_dir_count, res.virtual_dirs_clean,
                                  res.virtual_dead_dirs, res.virtual_delta_dirs);
            build_virtual_overlay(files, db_.exts(), res.virtual_file_count, res.virtual_files_clean,
                                  res.virtual_dead_files, res.virtual_delta_files);
            cache_valid_ = false;
            res.elapsed_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            return res;
        }
        if ((sort.column == SortColumn::Size || sort.column == SortColumn::DateModified) && clean_all) {
            if (sort.column == SortColumn::Size) db_.ensure_sort_by_size();
            else db_.ensure_sort_by_mtime();
            if (is_cancelled()) { res.cancelled = true; return res; }
            res.virtual_all         = true;
            res.used_virtual_all    = true;
            res.virtual_sort        = sort;
            res.virtual_db_epoch    = db_epoch;
            res.virtual_dir_count   = dirs.size();
            res.virtual_file_count  = files.size();
            res.virtual_dirs_clean  = true;
            res.virtual_files_clean = true;
            cache_valid_ = false;
            res.elapsed_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            return res;
        }
    }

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
        static const AndClause kEmptyClause{};
        clauses.push_back(compile_clause(db_, kEmptyClause, opts.filter, qf_ext_mask,
                                         opts.fuzzy_pinyin, cancel_gen, expected_gen));
    } else {
        clauses.reserve(pq.or_clauses.size());
        for (const auto& c : pq.or_clauses) {
            clauses.push_back(compile_clause(db_, c, opts.filter, qf_ext_mask,
                                             opts.fuzzy_pinyin, cancel_gen, expected_gen));
            if (is_cancelled()) { res.cancelled = true; return res; }
        }
    }
    if (is_cancelled()) { res.cancelled = true; return res; }

    auto matches_any_clause = [&](EntryRef ref, std::string_view name, bool check_py, std::string& scratch) -> bool {
        for (const auto& cc : clauses) {
            if (eval_clause_full(db_, ref, name, cc, check_py, scratch)) return true;
        }
        return false;
    };

    auto& pool = ThreadPool::global();
    const u32 nthreads = pool.thread_count();

    // --- Path 1: Parallel Incremental Narrowing Cache (< 0.1 - 1 ms when typing smoothly!) ---
    const bool same_opts =
        cache_opts_.match_case   == opts.match_case &&
        cache_opts_.match_word   == opts.match_word &&
        cache_opts_.match_path   == opts.match_path &&
        cache_opts_.use_regex    == opts.use_regex &&
        cache_opts_.use_pinyin   == opts.use_pinyin &&
        cache_opts_.fuzzy_pinyin == opts.fuzzy_pinyin &&
        cache_opts_.filter       == opts.filter;

    const bool can_narrow =
        cache_valid_ &&
        cache_db_epoch_ == db_epoch &&
        same_opts &&
        pq.is_simple_and_refinable &&
        !cache_query_.empty() &&
        raw_query.size() > cache_query_.size() &&
        raw_query.starts_with(cache_query_) &&
        cache_entries_.size() < (db_.total_live_count() / 2 + 1);

    bool base_output_is_sorted = db_.is_base_sorted();
    bool has_unsorted_extras = false;

    if (can_narrow) {
        res.used_narrowing = true;
        const size_t cn = cache_entries_.size();
        if (cn >= 32768 && nthreads > 1) {
            std::vector<std::vector<EntryRef>> shards(nthreads);
            pool.parallel_for(cn, 4096, [&](u32 tid, size_t b, size_t e) {
                auto& out = shards[tid];
                std::string scratch;
                char name_buf[1024];
                for (size_t i = b; i < e; ++i) {
                    if ((i & 2047u) == 0 && is_cancelled()) return;
                    const EntryRef ref = cache_entries_[i];
                    if (!db_.is_alive(ref)) continue;
                    const auto nm = db_.get_name_buf(ref, name_buf, sizeof(name_buf));
                    if (matches_any_clause(ref, nm, true, scratch)) out.push_back(ref);
                }
            });
            if (is_cancelled()) { res.cancelled = true; return res; }
            size_t tot = 0;
            for (const auto& s : shards) tot += s.size();
            res.entries.reserve(tot);
            for (const auto& s : shards) res.entries.insert(res.entries.end(), s.begin(), s.end());
        } else {
            res.entries.reserve(cn / 2 + 16);
            std::string scratch;
            char name_buf[1024];
            for (size_t i = 0; i < cn; ++i) {
                if ((i & 4095u) == 0 && is_cancelled()) { res.cancelled = true; return res; }
                const EntryRef ref = cache_entries_[i];
                if (!db_.is_alive(ref)) continue;
                const auto nm = db_.get_name_buf(ref, name_buf, sizeof(name_buf));
                if (matches_any_clause(ref, nm, true, scratch)) res.entries.push_back(ref);
            }
        }
        // cache_entries_ was already sorted in Name ASC!
        base_output_is_sorted = true;
        has_unsorted_extras = false;
    } else if (clauses.size() == 1 && !clauses[0].bloom_mask.empty() &&
               !pq.has_dupe && !pq.has_sizedupe) {
        // --- Path 2: AVX2 VPTEST 256-bit Bigram Bloom + 16-entry Front-Coded Block Scanner + Sparse Pinyin! ---
        res.used_arena_avx2 = true;
        const CompiledClause& cc = clauses[0];
        const Bloom256& q_mask = cc.bloom_mask;

        auto scan_table_bloom = [&](const auto& table, bool is_dir) {
            const u32 bc = table.base_count();
            const u32 nb = table.base_names.block_count();
            const u64* blooms_raw = reinterpret_cast<const u64*>(table.base_names.block_blooms());
            const bool has_renamed = !table.renamed_base.empty();
            const bool has_dead = !table.dead_base_ids.empty();
            const auto ext_lk = table.ext_lookup(db_.exts());

            std::vector<EntryRef> base_hits;
            if (nb > 0) {
                std::vector<std::vector<EntryRef>> shards(nthreads);
                pool.parallel_for(nb, 256, [&](u32 tid, size_t b_start, size_t b_end) {
                    auto& out = shards[tid];
                    std::string scratch;
                    u32 match_blocks[256];
                    size_t b = b_start;
                    while (b < b_end) {
                        if (is_cancelled()) return;
                        size_t next_b = b;
                        const size_t cnt = scan_bloom256_range_simd(
                            blooms_raw, b, b_end, q_mask.w, match_blocks, 256, next_b);
                        b = next_b;

                        for (size_t mi = 0; mi < cnt; ++mi) {
                            const u32 blk = match_blocks[mi];
                            const u32 i0 = blk << BlockNameArena::kBlockShift;
                            const u32 n = std::min<u32>(BlockNameArena::kBlockSize, bc - i0);

                            // Pre-filter block metadata BEFORE decoding front-coded names!
                            u16 cand_mask = 0;
                            for (u32 s = 0; s < n; ++s) {
                                const u32 idx = i0 + s;
                                if (has_dead && !table.is_alive(idx)) continue;
                                if (has_renamed && table.is_renamed_base(idx)) continue;
                                const EntryRef ref = is_dir ? EntryRef::make_dir(idx) : EntryRef::make_file(idx);
                                if (eval_meta_on_entry(db_, ref, cc)) {
                                    cand_mask |= static_cast<u16>(1u << s);
                                }
                            }
                            if (cand_mask == 0) continue;

                            table.base_names.for_each_in_block(blk, [&](u32 idx, std::string_view nm) {
                                if ((cand_mask & (1u << (idx & BlockNameArena::kBlockMask))) == 0) return;
                                const EntryRef ref = is_dir ? EntryRef::make_dir(idx) : EntryRef::make_file(idx);
                                // Non-CJK literal pass: skip pinyin lookup here (CJK handled in Pass B!)
                                if (eval_name_on_entry(db_, ref, nm, cc, false, scratch)) {
                                    out.push_back(ref);
                                }
                            }, ext_lk);
                        }
                    }
                });
                if (is_cancelled()) return;

                size_t add_sz = 0;
                for (const auto& s : shards) add_sz += s.size();
                base_hits.reserve(add_sz);
                for (const auto& s : shards) base_hits.insert(base_hits.end(), s.begin(), s.end());
            }

            // Pass B: Ultra-compact Sparse PinyinIndex side-scan (~0.02 ms char-mask prefilter + fuzzy DP!)
            std::vector<EntryRef> extra_hits;
            if (cc.has_pinyin_term && !table.pinyin.empty()) {
                std::vector<u32> cands;
                if (cc.primary_pinyin) {
                    cands.reserve(256);
                    table.pinyin.for_each_candidate(cc.primary_pinyin_filter, [&](u32 idx) {
                        cands.push_back(idx);
                    });
                } else {
                    cands = table.pinyin.entry_ids();
                }

                auto eval_cjk_id = [&](u32 idx, std::string& scratch, char* name_buf, size_t name_cap,
                                       std::vector<EntryRef>& out_vec) {
                    if (idx >= table.size() || !table.is_alive(idx)) return;
                    const EntryRef ref = is_dir ? EntryRef::make_dir(idx) : EntryRef::make_file(idx);
                    if (!eval_meta_on_entry(db_, ref, cc)) return;
                    const auto nm = table.get_name_buf(idx, name_buf, name_cap, db_.exts());
                    if (eval_name_on_entry(db_, ref, nm, cc, true, scratch)) {
                        // Avoid duplicating an entry already emitted by Pass A (base_hits is sorted by index!)
                        if (idx < bc && !table.is_renamed_base(idx)) {
                            if (std::binary_search(base_hits.begin(), base_hits.end(), ref,
                                                   [](EntryRef a, EntryRef b) { return a.index() < b.index(); })) {
                                return;
                            }
                        }
                        out_vec.push_back(ref);
                    }
                };

                if (cands.size() >= 1024 && nthreads > 1) {
                    std::vector<std::vector<EntryRef>> py_shards(nthreads);
                    pool.parallel_for(cands.size(), 256, [&](u32 tid, size_t b, size_t e) {
                        auto& out = py_shards[tid];
                        std::string scratch;
                        char name_buf[1024];
                        for (size_t k = b; k < e; ++k) {
                            if ((k & 255u) == 0 && is_cancelled()) return;
                            eval_cjk_id(cands[k], scratch, name_buf, sizeof(name_buf), out);
                        }
                    });
                    if (is_cancelled()) return;
                    size_t tot = 0;
                    for (const auto& s : py_shards) tot += s.size();
                    extra_hits.reserve(tot);
                    for (const auto& s : py_shards) extra_hits.insert(extra_hits.end(), s.begin(), s.end());
                } else {
                    std::string scratch;
                    char name_buf[1024];
                    for (u32 idx : cands) {
                        eval_cjk_id(idx, scratch, name_buf, sizeof(name_buf), extra_hits);
                    }
                }
            }

            // Pass C: Evaluate renamed base entries & delta tail (typically 0-50 entries!)
            if (has_renamed || table.delta_count() > 0) {
                std::string scratch;
                char name_buf[1024];
                for (const auto& [idx, _] : table.renamed_base) {
                    if (!table.is_alive(idx)) continue;
                    const EntryRef ref = is_dir ? EntryRef::make_dir(idx) : EntryRef::make_file(idx);
                    const auto nm = table.get_name_buf(idx, name_buf, sizeof(name_buf), db_.exts());
                    if (eval_clause_full(db_, ref, nm, cc, true, scratch)) {
                        extra_hits.push_back(ref);
                    }
                }
                for (u32 idx = bc; idx < table.size(); ++idx) {
                    if (!table.is_alive(idx)) continue;
                    const EntryRef ref = is_dir ? EntryRef::make_dir(idx) : EntryRef::make_file(idx);
                    const auto nm = table.get_name_buf(idx, name_buf, sizeof(name_buf), db_.exts());
                    if (eval_clause_full(db_, ref, nm, cc, true, scratch)) {
                        extra_hits.push_back(ref);
                    }
                }
            }

            // Merge base_hits + extra_hits cleanly (deduplicating extra_hits if Pinyin + Delta overlapped)
            if (!extra_hits.empty()) {
                std::sort(extra_hits.begin(), extra_hits.end(), [](EntryRef a, EntryRef b) { return a.raw < b.raw; });
                extra_hits.erase(std::unique(extra_hits.begin(), extra_hits.end()), extra_hits.end());

                if (sort.column == SortColumn::Name && sort.ascending && db_.is_base_sorted()) {
                    // Merge tiny extra_hits into sorted base_hits in exact alphabetical order!
                    std::string sa, sb;
                    std::sort(extra_hits.begin(), extra_hits.end(), [&](EntryRef a, EntryRef b) {
                        db_.get_name(a, sa);
                        db_.get_name(b, sb);
                        return compare_nocase_ascii(sa, sb) < 0;
                    });
                    const size_t start_out = res.entries.size();
                    res.entries.reserve(start_out + base_hits.size() + extra_hits.size());
                    size_t bi = 0;
                    char buf_a[1024];
                    for (EntryRef er : extra_hits) {
                        db_.get_name(er, sb);
                        while (bi < base_hits.size()) {
                            const auto na = db_.get_name_buf(base_hits[bi], buf_a, sizeof(buf_a));
                            if (compare_nocase_ascii(na, sb) <= 0) res.entries.push_back(base_hits[bi++]);
                            else break;
                        }
                        res.entries.push_back(er);
                    }
                    while (bi < base_hits.size()) res.entries.push_back(base_hits[bi++]);
                } else {
                    res.entries.reserve(res.entries.size() + base_hits.size() + extra_hits.size());
                    res.entries.insert(res.entries.end(), base_hits.begin(), base_hits.end());
                    res.entries.insert(res.entries.end(), extra_hits.begin(), extra_hits.end());
                    has_unsorted_extras = true;
                }
            } else if (!base_hits.empty()) {
                res.entries.reserve(res.entries.size() + base_hits.size());
                res.entries.insert(res.entries.end(), base_hits.begin(), base_hits.end());
            }
        };

        if (cc.allow_dirs) scan_table_bloom(db_.dirs(), true);
        if (!is_cancelled() && cc.allow_files) scan_table_bloom(db_.files(), false);
        if (is_cancelled()) { res.cancelled = true; return res; }
    } else {
        // --- Path 3: Parallel Block / Zero-Decode Metadata Scan (empty, 1-char, *.ext, size:, path:, OR) ---
        bool any_dir_allowed = false, any_file_allowed = false;
        bool any_needs_name = false;
        for (const auto& cc : clauses) {
            if (cc.allow_dirs) any_dir_allowed = true;
            if (cc.allow_files) any_file_allowed = true;
            if (cc.needs_name) any_needs_name = true;
        }

        // Fast-path: materialized unfiltered empty query with lazy Fast Sort (e.g. hs_bench / CLI)!
        if (pq.or_clauses.empty() && opts.filter == QuickFilter::All &&
            !pq.has_dupe && !pq.has_sizedupe &&
            (sort.column == SortColumn::Size || sort.column == SortColumn::DateModified)) {
            if (sort.column == SortColumn::Size) db_.ensure_sort_by_size();
            else db_.ensure_sort_by_mtime();
            if (is_cancelled()) { res.cancelled = true; return res; }

            const auto& dirs = db_.dirs();
            const auto& files = db_.files();
            const u32 nd = dirs.size();
            const u32 nf = files.size();
            const auto& perm = (sort.column == SortColumn::Size) ? files.sort_by_size : files.sort_by_mtime;
            res.entries.reserve(static_cast<size_t>(db_.live_dir_count()) + db_.live_file_count());

            auto emit_dirs = [&]() {
                for (u32 i = 0; i < nd; ++i) if (dirs.is_alive(i)) res.entries.push_back(EntryRef::make_dir(i));
            };
            auto emit_files = [&]() {
                if (sort.ascending) {
                    for (u32 i = 0; i < nf; ++i) if (files.is_alive(perm[i])) res.entries.push_back(EntryRef::make_file(perm[i]));
                } else {
                    for (u32 i = nf; i-- > 0;) if (files.is_alive(perm[i])) res.entries.push_back(EntryRef::make_file(perm[i]));
                }
            };

            if (sort.column == SortColumn::Size && !sort.ascending) {
                emit_files();
                emit_dirs();
            } else {
                emit_dirs();
                emit_files();
            }
            res.elapsed_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            return res;
        }

        auto merge_shards_parallel = [&](std::vector<std::vector<EntryRef>>& shards, std::vector<EntryRef>& dst) {
            std::vector<size_t> offs(shards.size() + 1, 0);
            for (size_t t = 0; t < shards.size(); ++t) offs[t + 1] = offs[t] + shards[t].size();
            const size_t total_sz = offs.back();
            if (total_sz == 0) return;
            const size_t base_pos = dst.size();
            dst.resize(base_pos + total_sz);
            if (total_sz >= 65536 && nthreads > 1) {
                pool.parallel_for(shards.size(), 1, [&](u32, size_t tb, size_t te) {
                    for (size_t t = tb; t < te; ++t) {
                        if (!shards[t].empty()) {
                            std::memcpy(dst.data() + base_pos + offs[t], shards[t].data(),
                                        shards[t].size() * sizeof(EntryRef));
                        }
                    }
                });
            } else {
                for (size_t t = 0; t < shards.size(); ++t) {
                    if (!shards[t].empty()) {
                        std::memcpy(dst.data() + base_pos + offs[t], shards[t].data(),
                                    shards[t].size() * sizeof(EntryRef));
                    }
                }
            }
        };

        auto scan_table_general = [&](const auto& table, bool is_dir) {
            const u32 bc = table.base_count();
            const u32 nb = table.base_names.block_count();
            const u32 total = table.size();
            const bool has_renamed = !table.renamed_base.empty();
            const bool has_dead = !table.dead_base_ids.empty();
            const auto ext_lk = table.ext_lookup(db_.exts());

            std::vector<EntryRef> base_hits;

            if (!any_needs_name) {
                // ZERO-DECODE METADATA-ONLY SCAN! Never touches BlockNameArena!
                if (bc > 0) {
                    bool handled_fast = false;

                    // Fast-path A: Single frequent extension (*.md, ext:cpp, *.png) via AVX2 _mm256_cmpeq_epi8!
                    if constexpr (std::is_same_v<std::decay_t<decltype(table)>, FileTable>) {
                        if (!is_dir && clauses.size() == 1 && clauses[0].has_ext_filter &&
                            clauses[0].dir_filters.empty() && clauses[0].meta_terms.empty() &&
                            !clauses[0].has_empty_dir_filter) {
                            const auto& cc = clauses[0];
                            if (cc.single_ext8 < CompactExtColumn::kRareSentinel) {
                                handled_fast = true;
                                const u8 target = cc.single_ext8;
                                const u8* e8_data = table.exts.ext_id8.data();
                                std::vector<std::vector<EntryRef>> shards(nthreads);
                                pool.parallel_for(bc, 32768, [&](u32 tid, size_t b, size_t e) {
                                    auto& out = shards[tid];
                                    u32 buf[512];
                                    size_t cur = b;
                                    while (cur < e) {
                                        if (is_cancelled()) return;
                                        size_t next = cur;
                                        const size_t cnt = scan_u8_eq_simd(e8_data, cur, e, target, buf, 512, next);
                                        cur = next;
                                        for (size_t k = 0; k < cnt; ++k) {
                                            const u32 idx = buf[k];
                                            if (has_dead && !table.is_alive(idx)) continue;
                                            if (has_renamed && table.is_renamed_base(idx)) continue;
                                            out.push_back(EntryRef::make_file(idx));
                                        }
                                    }
                                });
                                if (is_cancelled()) return;
                                merge_shards_parallel(shards, base_hits);
                            } else if (cc.rare_ext_only) {
                                // Fast-path B: Rare-only ext filter scans ONLY ~294K rare_ids instead of 26.75M!
                                handled_fast = true;
                                const auto& rids = table.exts.rare_ids;
                                const auto& rexts = table.exts.rare_exts;
                                for (size_t k = 0; k < rids.size(); ++k) {
                                    const u32 idx = rids[k];
                                    if (idx >= bc) break;
                                    const u16 eid = rexts[k];
                                    if (eid < cc.ext_mask.size() && cc.ext_mask[eid]) {
                                        if (has_dead && !table.is_alive(idx)) continue;
                                        if (has_renamed && table.is_renamed_base(idx)) continue;
                                        base_hits.push_back(EntryRef::make_file(idx));
                                    }
                                }
                            }
                        }
                        // Fast-path C: Pure DirOnly path filter (e.g. d:\engine\) reads ONLY 1 u32/file!
                        if (!handled_fast && !is_dir && clauses.size() == 1 && !clauses[0].has_ext_filter &&
                            clauses[0].meta_terms.empty() && !clauses[0].has_empty_dir_filter &&
                            clauses[0].dir_filters.size() == 1 &&
                            clauses[0].dir_filters[0].mode == DirFilterMode::DirOnly &&
                            !clauses[0].dir_filters[0].negated && table.parent_dir_hi.empty()) {
                            handled_fast = true;
                            const auto& allowed = clauses[0].dir_filters[0].allowed_dirs;
                            const u32* pf = table.parent_and_flags.data();
                            const u64* words = allowed.words.data();
                            const u32 nd_lim = db_.dirs().size();
                            std::vector<std::vector<EntryRef>> shards(nthreads);
                            pool.parallel_for(bc, 32768, [&](u32 tid, size_t b, size_t e) {
                                auto& out = shards[tid];
                                for (size_t i = b; i < e; ++i) {
                                    if ((i & 16383u) == 0 && is_cancelled()) return;
                                    const u32 v = pf[i];
                                    if (has_dead && (v & kFileAliveBit) == 0) continue;
                                    const u32 pd = v & kFileParentMask24;
                                    if (pd < nd_lim && ((words[pd >> 6] >> (pd & 63u)) & 1ULL) != 0) {
                                        if (has_renamed && table.is_renamed_base(static_cast<u32>(i))) continue;
                                        out.push_back(EntryRef::make_file(static_cast<u32>(i)));
                                    }
                                }
                            });
                            if (is_cancelled()) return;
                            merge_shards_parallel(shards, base_hits);
                        }
                    }

                    if (!handled_fast) {
                        std::vector<std::vector<EntryRef>> shards(nthreads);
                        pool.parallel_for(bc, 16384, [&](u32 tid, size_t b, size_t e) {
                            auto& out = shards[tid];
                            for (size_t i = b; i < e; ++i) {
                                if ((i & 4095u) == 0 && is_cancelled()) return;
                                const u32 idx = static_cast<u32>(i);
                                if (has_dead && !table.is_alive(idx)) continue;
                                if (has_renamed && table.is_renamed_base(idx)) continue;
                                const EntryRef ref = is_dir ? EntryRef::make_dir(idx) : EntryRef::make_file(idx);
                                bool hit = false;
                                for (const auto& cc : clauses) {
                                    if (eval_meta_on_entry(db_, ref, cc)) { hit = true; break; }
                                }
                                if (hit) out.push_back(ref);
                            }
                        });
                        if (is_cancelled()) return;
                        merge_shards_parallel(shards, base_hits);
                    }
                }
            } else {
                // BLOCK-STREAMING PARALLEL SCAN (pre-filters metadata per block BEFORE decoding!)
                if (nb > 0) {
                    const bool single_clause = (clauses.size() == 1);
                    const bool fast_single_char = single_clause &&
                        clauses[0].dir_filters.empty() &&
                        clauses[0].name_terms.size() == 1 &&
                        clauses[0].name_terms[0]->kind == TermKind::Substring &&
                        !clauses[0].name_terms[0]->negated &&
                        !clauses[0].name_terms[0]->case_sensitive &&
                        !clauses[0].name_terms[0]->whole_word &&
                        clauses[0].name_terms[0]->text_lower.size() == 1;
                    const bool no_meta_single = single_clause &&
                        !clauses[0].has_ext_filter && clauses[0].dir_filters.empty() &&
                        clauses[0].meta_terms.empty() && !clauses[0].has_empty_dir_filter &&
                        (is_dir ? clauses[0].allow_dirs : clauses[0].allow_files);

                    std::vector<std::vector<EntryRef>> shards(nthreads);
                    pool.parallel_for(nb, 256, [&](u32 tid, size_t b_start, size_t b_end) {
                        auto& out = shards[tid];
                        std::string scratch;
                        if (fast_single_char) {
                            const auto& cc = clauses[0];
                            const auto& t0 = *cc.name_terms[0];
                            const char ch0 = t0.text_lower[0];
                            const bool allow_py = t0.allow_pinyin;
                            const u16 fuzzy_py = cc.fuzzy_pinyin;
                            for (size_t blk = b_start; blk < b_end; ++blk) {
                                if ((blk & 255u) == 0 && is_cancelled()) return;
                                const u32 i0 = static_cast<u32>(blk) << BlockNameArena::kBlockShift;
                                const u32 n = std::min<u32>(BlockNameArena::kBlockSize, bc - i0);
                                u16 cand_mask = 0;
                                if (no_meta_single && !has_dead && !has_renamed) {
                                    cand_mask = 0xFFFFu;
                                } else {
                                    for (u32 s = 0; s < n; ++s) {
                                        const u32 idx = i0 + s;
                                        if (has_dead && !table.is_alive(idx)) continue;
                                        if (has_renamed && table.is_renamed_base(idx)) continue;
                                        const EntryRef ref = is_dir ? EntryRef::make_dir(idx) : EntryRef::make_file(idx);
                                        if (no_meta_single || eval_meta_on_entry(db_, ref, cc)) {
                                            cand_mask |= static_cast<u16>(1u << s);
                                        }
                                    }
                                    if (cand_mask == 0) continue;
                                }
                                table.base_names.for_each_in_block(static_cast<u32>(blk), [&](u32 idx, std::string_view nm) {
                                    if (cand_mask != 0xFFFFu && (cand_mask & (1u << (idx & BlockNameArena::kBlockMask))) == 0) return;
                                    if (contains_char_nocase_fast(nm, ch0) ||
                                        (allow_py && has_non_ascii_fast(nm) && match_pinyin_fuzzy(nm, t0.text_lower, fuzzy_py))) {
                                        out.push_back(is_dir ? EntryRef::make_dir(idx) : EntryRef::make_file(idx));
                                    }
                                }, ext_lk);
                            }
                            return;
                        }

                        for (size_t blk = b_start; blk < b_end; ++blk) {
                            if ((blk & 255u) == 0 && is_cancelled()) return;
                            const u32 i0 = static_cast<u32>(blk) << BlockNameArena::kBlockShift;
                            const u32 n = std::min<u32>(BlockNameArena::kBlockSize, bc - i0);

                            u16 cand_mask = 0;
                            if (no_meta_single && !has_dead && !has_renamed) {
                                cand_mask = 0xFFFFu;
                            } else {
                                for (u32 s = 0; s < n; ++s) {
                                    const u32 idx = i0 + s;
                                    if (has_dead && !table.is_alive(idx)) continue;
                                    if (has_renamed && table.is_renamed_base(idx)) continue;
                                    const EntryRef ref = is_dir ? EntryRef::make_dir(idx) : EntryRef::make_file(idx);
                                    for (const auto& cc : clauses) {
                                        if (eval_meta_on_entry(db_, ref, cc)) {
                                            cand_mask |= static_cast<u16>(1u << s);
                                            break;
                                        }
                                    }
                                }
                                if (cand_mask == 0) continue;
                            }

                            table.base_names.for_each_in_block(static_cast<u32>(blk), [&](u32 idx, std::string_view nm) {
                                if (cand_mask != 0xFFFFu && (cand_mask & (1u << (idx & BlockNameArena::kBlockMask))) == 0) return;
                                const EntryRef ref = is_dir ? EntryRef::make_dir(idx) : EntryRef::make_file(idx);
                                // Avoid re-evaluating eval_meta_on_entry when single_clause already passed cand_mask!
                                const bool ok_hit = single_clause
                                    ? eval_name_on_entry(db_, ref, nm, clauses[0], true, scratch)
                                    : matches_any_clause(ref, nm, true, scratch);
                                if (ok_hit) out.push_back(ref);
                            }, ext_lk);
                        }
                    });
                    if (is_cancelled()) return;
                    merge_shards_parallel(shards, base_hits);
                }
            }

            // Evaluate renamed base entries + delta tail
            std::vector<EntryRef> extra_hits;
            if (has_renamed || total > bc) {
                std::string scratch;
                char name_buf[1024];
                for (const auto& [idx, _] : table.renamed_base) {
                    if (!table.is_alive(idx)) continue;
                    const EntryRef ref = is_dir ? EntryRef::make_dir(idx) : EntryRef::make_file(idx);
                    const auto nm = table.get_name_buf(idx, name_buf, sizeof(name_buf), db_.exts());
                    if (matches_any_clause(ref, nm, true, scratch)) extra_hits.push_back(ref);
                }
                for (u32 idx = bc; idx < total; ++idx) {
                    if (!table.is_alive(idx)) continue;
                    const EntryRef ref = is_dir ? EntryRef::make_dir(idx) : EntryRef::make_file(idx);
                    const auto nm = table.get_name_buf(idx, name_buf, sizeof(name_buf), db_.exts());
                    if (matches_any_clause(ref, nm, true, scratch)) extra_hits.push_back(ref);
                }
            }

            if (!extra_hits.empty()) {
                if (sort.column == SortColumn::Name && sort.ascending && db_.is_base_sorted()) {
                    std::string sa, sb;
                    std::sort(extra_hits.begin(), extra_hits.end(), [&](EntryRef a, EntryRef b) {
                        db_.get_name(a, sa);
                        db_.get_name(b, sb);
                        return compare_nocase_ascii(sa, sb) < 0;
                    });
                    res.entries.reserve(res.entries.size() + base_hits.size() + extra_hits.size());
                    size_t bi = 0;
                    char buf_a[1024];
                    for (EntryRef er : extra_hits) {
                        db_.get_name(er, sb);
                        while (bi < base_hits.size()) {
                            const auto na = db_.get_name_buf(base_hits[bi], buf_a, sizeof(buf_a));
                            if (compare_nocase_ascii(na, sb) <= 0) res.entries.push_back(base_hits[bi++]);
                            else break;
                        }
                        res.entries.push_back(er);
                    }
                    while (bi < base_hits.size()) res.entries.push_back(base_hits[bi++]);
                } else {
                    res.entries.reserve(res.entries.size() + base_hits.size() + extra_hits.size());
                    res.entries.insert(res.entries.end(), base_hits.begin(), base_hits.end());
                    res.entries.insert(res.entries.end(), extra_hits.begin(), extra_hits.end());
                    has_unsorted_extras = true;
                }
            } else if (!base_hits.empty()) {
                if (res.entries.empty()) {
                    res.entries = std::move(base_hits);
                } else {
                    const size_t old_sz = res.entries.size();
                    res.entries.resize(old_sz + base_hits.size());
                    std::memcpy(res.entries.data() + old_sz, base_hits.data(), base_hits.size() * sizeof(EntryRef));
                }
            }
        };

        if (any_dir_allowed && db_.dirs().size() > 0) scan_table_general(db_.dirs(), true);
        if (!is_cancelled() && any_file_allowed && db_.files().size() > 0) scan_table_general(db_.files(), false);
        if (is_cancelled()) { res.cancelled = true; return res; }
    }

    // Optional dupe: / sizedupe: post-filter
    if (pq.has_dupe) {
        std::unordered_map<std::string, u32> counts;
        counts.reserve(res.entries.size());
        std::string tmp;
        for (EntryRef r : res.entries) {
            db_.get_name(r, tmp);
            ++counts[to_lower_ascii(tmp)];
        }
        std::erase_if(res.entries, [&](EntryRef r) {
            db_.get_name(r, tmp);
            return counts[to_lower_ascii(tmp)] < 2;
        });
    } else if (pq.has_sizedupe) {
        std::unordered_map<u64, u32> counts;
        counts.reserve(res.entries.size());
        for (EntryRef r : res.entries) if (!r.is_dir()) ++counts[db_.get_size(r)];
        std::erase_if(res.entries, [&](EntryRef r) { return r.is_dir() || counts[db_.get_size(r)] < 2; });
    }

    // Update narrowing cache (up to 1M entries = only 4 MB!)
    if (pq.is_simple_and_refinable && !res.cancelled && res.entries.size() <= 1000000) {
        cache_valid_    = true;
        cache_db_epoch_ = db_epoch;
        cache_query_    = std::string(raw_query);
        cache_opts_     = opts;
        cache_entries_  = res.entries;
    } else if (raw_query.empty()) {
        cache_valid_ = false;
    }

    // Apply sort: ZERO-SORT when Name ASC and output is already sorted!
    if (!(sort.column == SortColumn::Name && sort.ascending && base_output_is_sorted && !has_unsorted_extras)) {
        sort_results(res.entries, sort, cancel_gen, expected_gen);
        if (is_cancelled()) { res.cancelled = true; return res; }
    }

    res.elapsed_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    return res;
}

void QueryEngine::sort_results(std::vector<EntryRef>& entries, SortSpec sort,
                               const std::atomic<u64>* cancel_gen, u64 expected_gen) const {
    const size_t n = entries.size();
    if (n <= 1) return;

    auto is_cancelled = [&]() noexcept {
        return cancel_gen && cancel_gen->load(std::memory_order_relaxed) != expected_gen;
    };

    const bool asc = sort.ascending;
    auto& pool = ThreadPool::global();

    switch (sort.column) {
        case SortColumn::Name: {
            if (db_.is_master_sorted()) {
                // Fast O(N) radix or O(N log N) integer-only sort (ZERO string reads!)
                if (n >= 65536) {
                    // Partition dirs first, then files, sort each by u32 index via parallel radix!
                    std::vector<KeyedEntry> d_keys, f_keys;
                    for (EntryRef r : entries) {
                        const u32 k = asc ? r.index() : ~r.index();
                        if (r.is_dir()) d_keys.push_back(KeyedEntry{ k, r });
                        else f_keys.push_back(KeyedEntry{ k, r });
                    }
                    if (!parallel_radix_sort_keyed(d_keys, cancel_gen, expected_gen)) return;
                    if (!parallel_radix_sort_keyed(f_keys, cancel_gen, expected_gen)) return;
                    size_t p = 0;
                    for (const auto& ke : d_keys) entries[p++] = ke.ref;
                    for (const auto& ke : f_keys) entries[p++] = ke.ref;
                } else {
                    std::sort(entries.begin(), entries.end(), [&](EntryRef a, EntryRef b) {
                        if (a.is_dir() != b.is_dir()) return a.is_dir();
                        return asc ? (a.index() < b.index()) : (a.index() > b.index());
                    });
                }
            } else {
                // Cache lowercase prefix8 + handle small delta cleanly
                std::vector<std::pair<u64, EntryRef>> keyed(n);
                pool.parallel_for(n, 16384, [&](u32, size_t b, size_t e) {
                    char buf[1024];
                    for (size_t i = b; i < e; ++i) {
                        const EntryRef r = entries[i];
                        const auto nm = db_.get_name_buf(r, buf, sizeof(buf));
                        u64 p8 = 0;
                        const size_t lim = std::min<size_t>(nm.size(), 8u);
                        for (size_t k = 0; k < lim; ++k) {
                            p8 |= static_cast<u64>(static_cast<u8>(ascii_lower(nm[k]))) << (56 - k * 8);
                        }
                        keyed[i] = { p8, r };
                    }
                });
                if (is_cancelled()) return;
                std::sort(keyed.begin(), keyed.end(), [&](const auto& a, const auto& b) {
                    if (a.second.is_dir() != b.second.is_dir()) return a.second.is_dir();
                    if (a.first != b.first) return asc ? (a.first < b.first) : (a.first > b.first);
                    char ba[1024], bb[1024];
                    const int c = compare_nocase_ascii(
                        db_.get_name_buf(a.second, ba, sizeof(ba)),
                        db_.get_name_buf(b.second, bb, sizeof(bb)));
                    return asc ? (c < 0) : (c > 0);
                });
                for (size_t i = 0; i < n; ++i) entries[i] = keyed[i].second;
            }
            break;
        }
        case SortColumn::Size: {
            if (n >= 32768) {
                // Parallel O(N) 32-bit LSD radix sort on compact size32 (exact 64-bit tie-break on >=4GB!)
                std::vector<EntryRef> dirs_only;
                std::vector<KeyedEntry> f_keys;
                f_keys.reserve(n);
                const auto& files = db_.files();
                for (EntryRef r : entries) {
                    if (r.is_dir()) dirs_only.push_back(r);
                    else {
                        const u32 sz = files.get_size32(r.index());
                        f_keys.push_back(KeyedEntry{ asc ? sz : ~sz, r });
                    }
                }
                if (!parallel_radix_sort_keyed(f_keys, cancel_gen, expected_gen)) return;

                // Exact 64-bit sort on the tiny subrange of >=4GB files (key == 0xFFFFFFFF if asc, 0 if desc)
                if (files.sizes.has_overflow64() && !f_keys.empty()) {
                    if (asc) {
                        size_t tail = f_keys.size();
                        while (tail > 0 && f_keys[tail - 1].key == kCompactOverflow32) --tail;
                        if (tail < f_keys.size()) {
                            std::sort(f_keys.begin() + tail, f_keys.end(), [&](const KeyedEntry& a, const KeyedEntry& b) {
                                return db_.get_size(a.ref) < db_.get_size(b.ref);
                            });
                        }
                    } else {
                        size_t head = 0;
                        while (head < f_keys.size() && f_keys[head].key == 0u) ++head;
                        if (head > 0) {
                            std::sort(f_keys.begin(), f_keys.begin() + head, [&](const KeyedEntry& a, const KeyedEntry& b) {
                                return db_.get_size(a.ref) > db_.get_size(b.ref);
                            });
                        }
                    }
                }
                size_t p = 0;
                if (asc) {
                    for (EntryRef r : dirs_only) entries[p++] = r;
                    for (const auto& ke : f_keys) entries[p++] = ke.ref;
                } else {
                    for (const auto& ke : f_keys) entries[p++] = ke.ref;
                    for (EntryRef r : dirs_only) entries[p++] = r;
                }
            } else {
                std::sort(entries.begin(), entries.end(), [&](EntryRef a, EntryRef b) {
                    if (a.is_dir() != b.is_dir()) return asc ? a.is_dir() : !a.is_dir();
                    const u64 sa = db_.get_size(a);
                    const u64 sb = db_.get_size(b);
                    if (sa != sb) return asc ? (sa < sb) : (sa > sb);
                    return a.index() < b.index();
                });
            }
            break;
        }
        case SortColumn::DateModified:
        case SortColumn::DateCreated: {
            const bool is_mod = (sort.column == SortColumn::DateModified);
            if (n >= 32768) {
                std::vector<KeyedEntry> keys(n);
                const auto& dirs = db_.dirs();
                const auto& files = db_.files();
                pool.parallel_for(n, 16384, [&](u32, size_t b, size_t e) {
                    for (size_t i = b; i < e; ++i) {
                        const EntryRef r = entries[i];
                        const u32 t32 = is_mod
                            ? (r.is_dir() ? dirs.mtime32[r.index()] : files.mtime32[r.index()])
                            : (r.is_dir() ? dirs.get_ctime32(r.index()) : files.get_ctime32(r.index()));
                        keys[i] = KeyedEntry{ asc ? t32 : ~t32, r };
                    }
                });
                if (!parallel_radix_sort_keyed(keys, cancel_gen, expected_gen)) return;
                for (size_t i = 0; i < n; ++i) entries[i] = keys[i].ref;
            } else {
                std::sort(entries.begin(), entries.end(), [&](EntryRef a, EntryRef b) {
                    const u64 ta = is_mod ? db_.get_mtime(a) : db_.get_ctime(a);
                    const u64 tb = is_mod ? db_.get_mtime(b) : db_.get_ctime(b);
                    if (ta != tb) return asc ? (ta < tb) : (ta > tb);
                    return a.raw < b.raw;
                });
            }
            break;
        }
        case SortColumn::Extension: {
            // Pre-compute alphabetical rank of every interned extension ID (O(E log E), ~0.2 ms!)
            const u16 ext_cnt = db_.exts().count();
            std::vector<u16> ext_order(ext_cnt);
            for (u16 i = 0; i < ext_cnt; ++i) ext_order[i] = i;
            std::sort(ext_order.begin(), ext_order.end(), [&](u16 a, u16 b) {
                return db_.exts().name(a) < db_.exts().name(b);
            });
            std::vector<u16> ext_rank(ext_cnt, 0);
            for (u16 r = 0; r < ext_cnt; ++r) ext_rank[ext_order[r]] = r;

            if (n >= 32768) {
                std::vector<EntryRef> dirs_only;
                std::vector<KeyedEntry> f_keys;
                f_keys.reserve(n);
                const auto& files = db_.files();
                for (EntryRef r : entries) {
                    if (r.is_dir()) dirs_only.push_back(r);
                    else {
                        const u16 rk = ext_rank[files.get_ext_id(r.index())];
                        f_keys.push_back(KeyedEntry{ asc ? static_cast<u32>(rk) : static_cast<u32>(65535u - rk), r });
                    }
                }
                if (!parallel_radix_sort_keyed(f_keys, cancel_gen, expected_gen)) return;
                size_t p = 0;
                for (EntryRef r : dirs_only) entries[p++] = r;
                for (const auto& ke : f_keys) entries[p++] = ke.ref;
            } else {
                const auto& files = db_.files();
                std::sort(entries.begin(), entries.end(), [&](EntryRef a, EntryRef b) {
                    if (a.is_dir() != b.is_dir()) return a.is_dir();
                    const u16 ra = a.is_dir() ? 0 : ext_rank[files.get_ext_id(a.index())];
                    const u16 rb = b.is_dir() ? 0 : ext_rank[files.get_ext_id(b.index())];
                    if (ra != rb) return asc ? (ra < rb) : (ra > rb);
                    return a.index() < b.index();
                });
            }
            break;
        }
        case SortColumn::Path: {
            const u32 nd = db_.dirs().size();
            if (n < 200000) {
                // Fast local path ranking: ONLY rank unique parent_dir IDs referenced by `entries`!
                std::vector<u32> unique_dirs;
                unique_dirs.reserve(std::min<size_t>(n, nd));
                for (EntryRef r : entries) {
                    const u32 pd = db_.get_parent_dir(r);
                    if (pd < nd) unique_dirs.push_back(pd);
                }
                std::sort(unique_dirs.begin(), unique_dirs.end());
                unique_dirs.erase(std::unique(unique_dirs.begin(), unique_dirs.end()), unique_dirs.end());

                std::vector<std::pair<std::string, u32>> dpaths;
                dpaths.reserve(unique_dirs.size());
                std::string tmp;
                for (u32 d : unique_dirs) {
                    db_.get_dir_path(d, tmp);
                    dpaths.emplace_back(to_lower_ascii(tmp), d);
                }
                std::sort(dpaths.begin(), dpaths.end(),
                          [](const auto& x, const auto& y) { return x.first < y.first; });
                std::unordered_map<u32, u32> local_rank;
                local_rank.reserve(dpaths.size() * 2);
                for (u32 r = 0; r < dpaths.size(); ++r) local_rank.emplace(dpaths[r].second, r + 1);

                std::sort(entries.begin(), entries.end(), [&](EntryRef a, EntryRef b) {
                    const u32 pa = db_.get_parent_dir(a);
                    const u32 pb = db_.get_parent_dir(b);
                    auto ia = local_rank.find(pa);
                    auto ib = local_rank.find(pb);
                    const u32 ra = (ia != local_rank.end()) ? ia->second : 0;
                    const u32 rb = (ib != local_rank.end()) ? ib->second : 0;
                    if (ra != rb) return asc ? (ra < rb) : (ra > rb);
                    return a.raw < b.raw;
                });
            } else {
                // Large result set: parallel full dir path rank + parallel radix sort!
                std::vector<u32> dir_rank(nd, 0);
                std::vector<std::pair<std::string, u32>> dpaths;
                dpaths.reserve(db_.live_dir_count());
                std::string tmp;
                for (u32 d = 0; d < nd; ++d) {
                    if ((d & 8191u) == 0 && is_cancelled()) return;
                    if (!db_.dirs().is_alive(d)) continue;
                    db_.get_dir_path(d, tmp);
                    dpaths.emplace_back(to_lower_ascii(tmp), d);
                }
                if (is_cancelled()) return;
                std::sort(dpaths.begin(), dpaths.end(),
                          [](const auto& x, const auto& y) { return x.first < y.first; });
                for (u32 r = 0; r < dpaths.size(); ++r) dir_rank[dpaths[r].second] = r + 1;
                std::vector<std::pair<std::string, u32>>().swap(dpaths);

                std::vector<KeyedEntry> keys(n);
                pool.parallel_for(n, 16384, [&](u32, size_t b, size_t e) {
                    for (size_t i = b; i < e; ++i) {
                        const EntryRef r = entries[i];
                        const u32 pd = db_.get_parent_dir(r);
                        const u32 rk = (pd < nd) ? dir_rank[pd] : 0u;
                        keys[i] = KeyedEntry{ asc ? rk : ~rk, r };
                    }
                });
                if (!parallel_radix_sort_keyed(keys, cancel_gen, expected_gen)) return;
                for (size_t i = 0; i < n; ++i) entries[i] = keys[i].ref;
            }
            break;
        }
    }
}

std::vector<MatchSpan> QueryEngine::compute_highlights(
    std::string_view filename,
    const std::vector<std::string>& literals,
    const std::vector<std::string>& pinyins,
    bool case_sensitive,
    bool use_pinyin,
    u16 fuzzy_pinyin) {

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

    if (use_pinyin && !pinyins.empty()) {
        for (const auto& py : pinyins) {
            if (py.empty()) continue;
            // Only highlight pinyin span if this token wasn't already matched literally
            if (find_nocase_simd(filename, py) == std::string_view::npos) {
                const MatchSpan sp = find_pinyin_highlight_span(filename, py, fuzzy_pinyin);
                if (sp.length > 0) spans.push_back(sp);
            }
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

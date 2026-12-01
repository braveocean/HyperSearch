#include "index/file_database.h"
#include "core/pinyin.h"
#include "core/utf8.h"
#include "core/thread_pool.h"

#include <windows.h>
#include <algorithm>
#include <array>
#include <cstring>
#include <numeric>

namespace hs {

// --- ExtInterner ---

ExtInterner::ExtInterner() {
    clear();
}

void ExtInterner::clear() {
    id_to_ext_.clear();
    ext_to_id_.clear();
    id_to_ext_.emplace_back(""); // ID 0 = no extension
    ext_to_id_.emplace("", kNoExtId);
}

u16 ExtInterner::intern(std::string_view ext) {
    if (ext.empty() || ext.size() > 32) return kNoExtId;
    std::string low = to_lower_ascii(ext);
    auto it = ext_to_id_.find(low);
    if (it != ext_to_id_.end()) return it->second;
    if (id_to_ext_.size() >= 65535) return kNoExtId;
    const u16 id = static_cast<u16>(id_to_ext_.size());
    id_to_ext_.push_back(low);
    ext_to_id_.emplace(std::move(low), id);
    return id;
}

u16 ExtInterner::find(std::string_view ext_lower) const noexcept {
    if (ext_lower.empty()) return kNoExtId;
    auto it = ext_to_id_.find(std::string(ext_lower));
    return it != ext_to_id_.end() ? it->second : kNoExtId;
}

std::string_view ExtInterner::name(u16 id) const noexcept {
    return (id < id_to_ext_.size()) ? std::string_view(id_to_ext_[id]) : std::string_view{};
}

void ExtInterner::restore(std::vector<std::string> exts) {
    id_to_ext_ = std::move(exts);
    ext_to_id_.clear();
    if (id_to_ext_.empty()) {
        clear();
        return;
    }
    ext_to_id_.reserve(id_to_ext_.size() * 2);
    for (size_t i = 0; i < id_to_ext_.size(); ++i) {
        ext_to_id_.emplace(id_to_ext_[i], static_cast<u16>(i));
    }
}

// --- DirTable ---

void DirTable::mark_dead(u32 i) {
    if (i >= flags.size() || !unpack_entry_alive(flags[i])) return;
    flags[i] = set_entry_alive(flags[i], false);
    if (i < base_count()) {
        auto it = std::lower_bound(dead_base_ids.begin(), dead_base_ids.end(), i);
        if (it == dead_base_ids.end() || *it != i) {
            dead_base_ids.insert(it, i);
        }
        renamed_base.erase(i);
    }
}

void DirTable::clear() {
    base_names.clear();
    delta_names.clear();
    delta_name_off.clear();
    delta_name_len.clear();
    renamed_base.clear();
    pinyin.clear();
    parent_dir.clear();
    mtime32.clear();
    ctime.clear();
    flags.clear();
    frn32.clear();
    mtime_overflow.clear();
    frn_overflow.clear();
    dead_base_ids.clear();
}

void DirTable::shrink_to_fit() {
    base_names.shrink_to_fit();
    pinyin.shrink_to_fit();
    ctime.shrink_to_fit();
    // Keep small headroom (4096 slots = ~56 KB) on fixed columns so live creates NEVER trigger 1.5x reallocation!
}

size_t DirTable::memory_bytes() const noexcept {
    size_t b = base_names.memory_bytes() + pinyin.memory_bytes() + ctime.memory_bytes();
    b += delta_names.capacity_bytes();
    b += delta_name_off.capacity() * sizeof(u32) + delta_name_len.capacity() * sizeof(u16);
    b += parent_dir.capacity() * sizeof(u32);
    b += mtime32.capacity() * sizeof(u32);
    b += flags.capacity() * sizeof(u16);
    b += frn32.capacity() * sizeof(u32);
    b += dead_base_ids.capacity() * sizeof(u32);
    b += (mtime_overflow.size() + frn_overflow.size() + renamed_base.size()) * 32;
    return b;
}

// --- FileTable ---

void FileTable::mark_dead(u32 i) {
    if (i >= parent_and_flags.size() || !unpack_file_alive(parent_and_flags[i])) return;
    parent_and_flags[i] = set_file_alive(parent_and_flags[i], false);
    if (i < base_count()) {
        auto it = std::lower_bound(dead_base_ids.begin(), dead_base_ids.end(), i);
        if (it == dead_base_ids.end() || *it != i) {
            dead_base_ids.insert(it, i);
        }
        renamed_base.erase(i);
    }
}

void FileTable::clear() {
    base_names.clear();
    delta_names.clear();
    delta_name_off.clear();
    delta_name_len.clear();
    renamed_base.clear();
    pinyin.clear();
    parent_and_flags.clear();
    parent_dir_hi.clear();
    exts.clear();
    sizes.clear();
    mtime32.clear();
    ctime.clear();
    frn32.clear();
    mtime_overflow.clear();
    frn_overflow.clear();
    dead_base_ids.clear();
    clear_sort_caches();
}

void FileTable::shrink_to_fit() {
    base_names.shrink_to_fit();
    pinyin.shrink_to_fit();
    exts.shrink_to_fit();
    sizes.shrink_to_fit();
    ctime.shrink_to_fit();
    // Keep small headroom (4096/8192 slots) on fixed columns so live creates NEVER trigger 1.5x reallocation!
}

void FileTable::clear_sort_caches() const {
    std::vector<u32>().swap(sort_by_size);
    std::vector<u32>().swap(sort_by_mtime);
    sort_size_epoch = 0;
    sort_mtime_epoch = 0;
}

size_t FileTable::memory_bytes() const noexcept {
    size_t b = base_names.memory_bytes() + pinyin.memory_bytes() +
               exts.memory_bytes() + sizes.memory_bytes() + ctime.memory_bytes();
    b += delta_names.capacity_bytes();
    b += delta_name_off.capacity() * sizeof(u32) + delta_name_len.capacity() * sizeof(u16);
    b += parent_and_flags.capacity() * sizeof(u32);
    b += parent_dir_hi.capacity() * sizeof(u8);
    b += mtime32.capacity() * sizeof(u32);
    b += frn32.capacity() * sizeof(u32);
    b += dead_base_ids.capacity() * sizeof(u32);
    b += (mtime_overflow.size() + frn_overflow.size() + renamed_base.size()) * 32;
    b += (sort_by_size.capacity() + sort_by_mtime.capacity()) * sizeof(u32);
    return b;
}

// --- Parallel Sorting Helpers ---

namespace {

inline u64 make_prefix8_nocase(std::string_view s) noexcept {
    u64 k = 0;
    const size_t n = std::min<size_t>(s.size(), 8u);
    for (size_t i = 0; i < n; ++i) {
        k |= static_cast<u64>(static_cast<u8>(ascii_lower(s[i]))) << (56 - i * 8);
    }
    return k;
}

struct NameSortKey {
    u64 prefix8;
    u32 idx;
};

// Parallel 2-way merge using ThreadPool (divides larger range evenly and binary-searches split in smaller)
template <typename T, typename Less>
void parallel_merge_pair(const T* a, size_t na, const T* b, size_t nb, T* out, const Less& less) {
    const size_t total = na + nb;
    if (total < 131072 || na == 0 || nb == 0) {
        std::merge(a, a + na, b, b + nb, out, less);
        return;
    }

    auto& pool = ThreadPool::global();
    const u32 nthreads = pool.thread_count();
    if (nthreads <= 1) {
        std::merge(a, a + na, b, b + nb, out, less);
        return;
    }

    // Partition A into `nthreads` chunks and find matching split points in B via lower_bound
    std::vector<size_t> a_cuts(nthreads + 1);
    std::vector<size_t> b_cuts(nthreads + 1);
    a_cuts[0] = 0;
    b_cuts[0] = 0;
    for (u32 t = 1; t < nthreads; ++t) {
        const size_t ac = (na * t) / nthreads;
        a_cuts[t] = ac;
        b_cuts[t] = static_cast<size_t>(std::lower_bound(b, b + nb, a[ac], less) - b);
    }
    a_cuts[nthreads] = na;
    b_cuts[nthreads] = nb;

    pool.parallel_for(nthreads, 1, [&](u32, size_t tb, size_t te) {
        for (size_t t = tb; t < te; ++t) {
            const size_t a0 = a_cuts[t], a1 = a_cuts[t + 1];
            const size_t b0 = b_cuts[t], b1 = b_cuts[t + 1];
            std::merge(a + a0, a + a1, b + b0, b + b1, out + a0 + b0, less);
        }
    });
}

template <typename T, typename Less>
void parallel_merge_sort(std::vector<T>& items, const Less& less) {
    const size_t n = items.size();
    if (n <= 1) return;

    auto& pool = ThreadPool::global();
    const u32 nthreads = pool.thread_count();
    if (nthreads <= 1 || n < 65536) {
        std::sort(items.begin(), items.end(), less);
        return;
    }

    // Step 1: Sort `nthreads` equal chunks in parallel
    std::vector<size_t> bounds(nthreads + 1);
    for (u32 t = 0; t <= nthreads; ++t) {
        bounds[t] = (n * t) / nthreads;
    }

    pool.parallel_for(nthreads, 1, [&](u32, size_t tb, size_t te) {
        for (size_t t = tb; t < te; ++t) {
            std::sort(items.begin() + bounds[t], items.begin() + bounds[t + 1], less);
        }
    });

    // Step 2: Bottom-up merge tree (ping-pong with single auxiliary buffer)
    std::vector<T> tmp(n);
    std::vector<T>* src = &items;
    std::vector<T>* dst = &tmp;
    std::vector<size_t> cur_bounds = std::move(bounds);

    while (cur_bounds.size() > 2) {
        const size_t num_runs = cur_bounds.size() - 1;
        std::vector<size_t> next_bounds;
        next_bounds.reserve((num_runs + 1) / 2 + 1);
        next_bounds.push_back(0);

        for (size_t r = 0; r < num_runs; r += 2) {
            if (r + 1 < num_runs) {
                const size_t s0 = cur_bounds[r];
                const size_t s1 = cur_bounds[r + 1];
                const size_t s2 = cur_bounds[r + 2];
                parallel_merge_pair(src->data() + s0, s1 - s0,
                                    src->data() + s1, s2 - s1,
                                    dst->data() + s0, less);
                next_bounds.push_back(s2);
            } else {
                const size_t s0 = cur_bounds[r];
                const size_t s1 = cur_bounds[r + 1];
                std::memcpy(dst->data() + s0, src->data() + s0, (s1 - s0) * sizeof(T));
                next_bounds.push_back(s1);
            }
        }
        std::swap(src, dst);
        cur_bounds.swap(next_bounds);
    }

    if (src != &items) {
        items.swap(*src);
    }
}

// Ultra-fast Parallel Stable 8-bit LSD Radix Sort for u32 keys -> u32 permutation indices!
// Skips constant bytes automatically and finishes 26.75M files in ~50 ms across cores!
void parallel_radix_sort_u32_indices(const std::vector<u32>& keys, std::vector<u32>& out_indices) {
    const u32 n = static_cast<u32>(keys.size());
    out_indices.resize(n);
    if (n == 0) return;

    auto& pool = ThreadPool::global();
    const u32 nthreads = (n >= 131072) ? pool.thread_count() : 1u;

    // Parallel iota
    if (nthreads > 1) {
        pool.parallel_for(n, 32768, [&](u32, size_t b, size_t e) {
            u32* d = out_indices.data();
            for (size_t i = b; i < e; ++i) d[i] = static_cast<u32>(i);
        });
    } else {
        std::iota(out_indices.begin(), out_indices.end(), 0u);
    }
    if (n <= 1) return;

    // Check which of the 4 bytes actually have entropy (parallel single pass)
    std::vector<std::array<std::array<u32, 256>, 4>> init_hist(nthreads);
    for (auto& h : init_hist) {
        for (auto& p : h) p.fill(0);
    }
    const u32* kdata = keys.data();
    if (nthreads > 1) {
        pool.parallel_for(n, 32768, [&](u32 tid, size_t b, size_t e) {
            auto& h = init_hist[tid];
            for (size_t i = b; i < e; ++i) {
                const u32 k = kdata[i];
                ++h[0][(k >>  0) & 0xFFu];
                ++h[1][(k >>  8) & 0xFFu];
                ++h[2][(k >> 16) & 0xFFu];
                ++h[3][(k >> 24) & 0xFFu];
            }
        });
    } else {
        auto& h = init_hist[0];
        for (u32 i = 0; i < n; ++i) {
            const u32 k = kdata[i];
            ++h[0][(k >>  0) & 0xFFu];
            ++h[1][(k >>  8) & 0xFFu];
            ++h[2][(k >> 16) & 0xFFu];
            ++h[3][(k >> 24) & 0xFFu];
        }
    }

    bool active_pass[4] = {};
    for (int pass = 0; pass < 4; ++pass) {
        bool trivial = false;
        for (int b = 0; b < 256; ++b) {
            u32 total = 0;
            for (u32 t = 0; t < nthreads; ++t) total += init_hist[t][pass][b];
            if (total == n) { trivial = true; break; }
        }
        active_pass[pass] = !trivial;
    }

    std::vector<u32> tmp(n);
    std::vector<u32>* src = &out_indices;
    std::vector<u32>* dst = &tmp;

    std::vector<std::array<u32, 256>> local_counts(nthreads);
    std::vector<std::array<u32, 256>> local_offsets(nthreads);

    std::vector<size_t> cuts(nthreads + 1);
    for (u32 t = 0; t <= nthreads; ++t) cuts[t] = (static_cast<size_t>(n) * t) / nthreads;

    for (int pass = 0; pass < 4; ++pass) {
        if (!active_pass[pass]) continue;
        const int shift = pass * 8;
        const u32* sdata = src->data();
        u32* ddata = dst->data();

        if (nthreads == 1) {
            u32 counts[256] = {};
            for (u32 i = 0; i < n; ++i) ++counts[(kdata[sdata[i]] >> shift) & 0xFFu];
            u32 offsets[256];
            u32 sum = 0;
            for (int b = 0; b < 256; ++b) { offsets[b] = sum; sum += counts[b]; }
            for (u32 i = 0; i < n; ++i) {
                const u32 idx = sdata[i];
                ddata[offsets[(kdata[idx] >> shift) & 0xFFu]++] = idx;
            }
        } else {
            // 1. Parallel per-chunk histogram
            pool.parallel_for(nthreads, 1, [&](u32, size_t tb, size_t te) {
                for (size_t t = tb; t < te; ++t) {
                    auto& c = local_counts[t];
                    c.fill(0);
                    const size_t b = cuts[t], e = cuts[t + 1];
                    for (size_t i = b; i < e; ++i) {
                        ++c[(kdata[sdata[i]] >> shift) & 0xFFu];
                    }
                }
            });

            // 2. Stable cross-thread prefix sum (256 * nthreads)
            u32 sum = 0;
            for (int b = 0; b < 256; ++b) {
                for (u32 t = 0; t < nthreads; ++t) {
                    local_offsets[t][b] = sum;
                    sum += local_counts[t][b];
                }
            }

            // 3. Parallel lock-free scatter
            pool.parallel_for(nthreads, 1, [&](u32, size_t tb, size_t te) {
                for (size_t t = tb; t < te; ++t) {
                    auto off = local_offsets[t];
                    const size_t b = cuts[t], e = cuts[t + 1];
                    for (size_t i = b; i < e; ++i) {
                        const u32 idx = sdata[i];
                        const u8 bucket = static_cast<u8>((kdata[idx] >> shift) & 0xFFu);
                        ddata[off[bucket]++] = idx;
                    }
                }
            });
        }
        std::swap(src, dst);
    }

    if (src != &out_indices) {
        out_indices.swap(*src);
    }
}

// Helper: build BlockNameArena + PinyinIndex in parallel from an ordered sequence of names!
template <typename NameGetter, typename ExtGetter>
void build_block_arena_and_pinyin_parallel(u32 count, NameGetter&& get_name, ExtGetter&& get_ext,
                                           BlockNameArena& out_arena,
                                           PinyinIndex& out_pinyin) {
    out_arena.clear();
    out_pinyin.clear();
    if (count == 0) return;

    init_pinyin_table();

    auto& pool = ThreadPool::global();
    const u32 total_blocks = (count + BlockNameArena::kBlockSize - 1u) >> BlockNameArena::kBlockShift;
    const u32 nthreads = (total_blocks >= 512) ? std::min<u32>(pool.thread_count(), total_blocks / 256) : 1u;

    if (nthreads <= 1) {
        BlockNameArena::Builder b;
        b.reserve(count);
        for (u32 i = 0; i < count; ++i) {
            const std::string_view nm = get_name(i);
            b.append(nm, get_ext(i));
            if (const u32 mask = compute_pinyin_char_mask(nm); mask != 0) {
                out_pinyin.append_sorted(i, mask);
            }
        }
        b.finish(out_arena);
        out_arena.shrink_to_fit();
        out_pinyin.shrink_to_fit();
        return;
    }

    struct PyChunk {
        std::vector<u32> ids;
        std::vector<u32> masks;
    };

    std::vector<BlockNameArena::Builder> builders(nthreads);
    std::vector<PyChunk> py_chunks(nthreads);

    pool.parallel_for(nthreads, 1, [&](u32, size_t tb, size_t te) {
        for (size_t t = tb; t < te; ++t) {
            const u32 b0 = static_cast<u32>((static_cast<u64>(total_blocks) * t) / nthreads);
            const u32 b1 = static_cast<u32>((static_cast<u64>(total_blocks) * (t + 1)) / nthreads);
            const u32 i0 = b0 << BlockNameArena::kBlockShift;
            const u32 i1 = std::min<u32>(count, b1 << BlockNameArena::kBlockShift);
            if (i0 >= i1) continue;

            auto& bld = builders[t];
            auto& pyc = py_chunks[t];
            bld.reserve(i1 - i0);
            for (u32 i = i0; i < i1; ++i) {
                const std::string_view nm = get_name(i);
                bld.append(nm, get_ext(i));
                if (const u32 mask = compute_pinyin_char_mask(nm); mask != 0) {
                    pyc.ids.push_back(i);
                    pyc.masks.push_back(mask);
                }
            }
        }
    });

    BlockNameArena::merge_builders(builders, out_arena);
    out_arena.shrink_to_fit();

    for (auto& pyc : py_chunks) {
        for (size_t k = 0; k < pyc.ids.size(); ++k) {
            out_pinyin.append_sorted(pyc.ids[k], pyc.masks[k]);
        }
        std::vector<u32>().swap(pyc.ids);
        std::vector<u32>().swap(pyc.masks);
    }
    out_pinyin.shrink_to_fit();
}

} // namespace

// --- FileDatabase ---

std::string_view FileDatabase::extract_ext(std::string_view filename) noexcept {
    const size_t dot = filename.rfind('.');
    if (dot == std::string_view::npos || dot == 0 || dot + 1 >= filename.size()) {
        return {};
    }
    return filename.substr(dot + 1);
}

std::vector<u16> FileDatabase::reorder_exts_by_frequency(ExtInterner& exts, const std::vector<u32>& counts) {
    const u16 n = exts.count();
    std::vector<u16> remap(n, 0);
    if (n <= 1) return remap;

    const auto& old_names = exts.all();
    std::vector<u16> order;
    order.reserve(n - 1);
    for (u16 id = 1; id < n; ++id) order.push_back(id);

    std::sort(order.begin(), order.end(), [&](u16 a, u16 b) {
        const u32 ca = (a < counts.size()) ? counts[a] : 0u;
        const u32 cb = (b < counts.size()) ? counts[b] : 0u;
        if (ca != cb) return ca > cb;
        return old_names[a] < old_names[b];
    });

    std::vector<std::string> new_names;
    new_names.reserve(n);
    new_names.emplace_back("");
    for (size_t k = 0; k < order.size(); ++k) {
        const u16 old_id = order[k];
        const u16 new_id = static_cast<u16>(k + 1);
        remap[old_id] = new_id;
        new_names.push_back(old_names[old_id]);
    }
    exts.restore(std::move(new_names));
    return remap;
}

void FileDatabase::parallel_sort_by_name(std::vector<u32>& order,
                                         const StringArena& arena,
                                         const std::vector<u32>& offs,
                                         const std::vector<u16>& lens) {
    const size_t n = order.size();
    if (n <= 1) return;

    std::vector<NameSortKey> keys(n);
    auto& pool = ThreadPool::global();
    pool.parallel_for(n, 32768, [&](u32, size_t b, size_t e) {
        for (size_t i = b; i < e; ++i) {
            const u32 id = order[i];
            keys[i] = NameSortKey{ make_prefix8_nocase(arena.get(offs[id], lens[id])), id };
        }
    });

    auto less = [&](const NameSortKey& a, const NameSortKey& b) noexcept {
        if (a.prefix8 != b.prefix8) return a.prefix8 < b.prefix8;
        return compare_nocase_ascii(arena.get(offs[a.idx], lens[a.idx]),
                                    arena.get(offs[b.idx], lens[b.idx])) < 0;
    };

    parallel_merge_sort(keys, less);

    pool.parallel_for(n, 32768, [&](u32, size_t b, size_t e) {
        for (size_t i = b; i < e; ++i) order[i] = keys[i].idx;
    });
}

void FileDatabase::build_from_scans(std::vector<RawScanResult>&& scans) {
    init_pinyin_table();

    std::vector<VolumeInfo> new_vols;
    std::vector<u32> new_vol_roots;
    ExtInterner new_exts;

    // Count totals and check if any volume needs real FRNs (USN / MFT or small synthetic DB)
    size_t est_dirs = 0, est_files = 0, est_name_bytes = 0;
    bool keep_frns = false;
    for (const auto& sc : scans) {
        if (!sc.success) continue;
        if (sc.volume.usn_journal_id != 0 || sc.volume.used_raw_mft) keep_frns = true;
        est_name_bytes += sc.names.size_bytes();
        for (const auto& rr : sc.records) {
            if (rr.is_dir) ++est_dirs;
            else ++est_files;
        }
    }
    if (est_dirs + est_files < 100000) keep_frns = true;

    // Temporary flat staging arrays
    StringArena      stage_dir_names;
    std::vector<u32> stage_dir_off;
    std::vector<u16> stage_dir_len;
    std::vector<u32> stage_dir_parent;
    std::vector<u64> stage_dir_mtime;
    std::vector<u64> stage_dir_ctime;
    std::vector<u16> stage_dir_flags;
    std::vector<u64> stage_dir_frn;
    std::vector<u64> temp_dir_pfrn;

    stage_dir_off.reserve(est_dirs + 16);
    stage_dir_len.reserve(est_dirs + 16);
    stage_dir_parent.reserve(est_dirs + 16);
    stage_dir_mtime.reserve(est_dirs + 16);
    stage_dir_ctime.reserve(est_dirs + 16);
    stage_dir_flags.reserve(est_dirs + 16);
    stage_dir_frn.reserve(est_dirs + 16);
    temp_dir_pfrn.reserve(est_dirs + 16);
    stage_dir_names.reserve(est_name_bytes / 8 + 65536);

    StringArena      stage_file_names;
    std::vector<u32> stage_file_off;
    std::vector<u16> stage_file_len;
    std::vector<u32> stage_file_parent;
    std::vector<u16> stage_file_ext;
    std::vector<u64> stage_file_size;
    std::vector<u64> stage_file_mtime;
    std::vector<u64> stage_file_ctime;
    std::vector<u16> stage_file_flags;
    std::vector<u64> stage_file_frn;
    std::vector<u64> temp_file_pfrn;

    stage_file_off.reserve(est_files + 16);
    stage_file_len.reserve(est_files + 16);
    stage_file_parent.reserve(est_files + 16);
    stage_file_ext.reserve(est_files + 16);
    stage_file_size.reserve(est_files + 16);
    stage_file_mtime.reserve(est_files + 16);
    stage_file_ctime.reserve(est_files + 16);
    stage_file_flags.reserve(est_files + 16);
    if (keep_frns) stage_file_frn.reserve(est_files + 16);
    temp_file_pfrn.reserve(est_files + 16);
    stage_file_names.reserve(est_name_bytes + 65536);

    FlatU64Map dir_frn_to_idx(est_dirs + 64);

    // Pass 1: Ingest volumes and immediately release each RawScanResult to minimize peak RAM
    u8 vol_idx = 0;
    for (auto& sc : scans) {
        if (!sc.success) continue;
        VolumeInfo v = sc.volume;
        v.volume_id = vol_idx;
        new_vols.push_back(v);
        new_vol_roots.push_back(kInvalidId);

        bool has_root = false;
        for (const auto& rr : sc.records) {
            if (rr.is_dir && rr.frn == sc.root_frn) {
                has_root = true;
                break;
            }
        }
        if (!has_root) {
            const u32 d_idx = static_cast<u32>(stage_dir_off.size());
            stage_dir_off.push_back(stage_dir_names.append(v.root_path));
            stage_dir_len.push_back(static_cast<u16>(v.root_path.size()));
            stage_dir_parent.push_back(kInvalidId);
            stage_dir_mtime.push_back(0);
            stage_dir_ctime.push_back(0);
            stage_dir_flags.push_back(pack_entry_flags(true, vol_idx, FILE_ATTRIBUTE_DIRECTORY));
            stage_dir_frn.push_back(sc.root_frn);
            temp_dir_pfrn.push_back(sc.root_frn);
            dir_frn_to_idx.insert_or_assign(make_frn_key(vol_idx, sc.root_frn), d_idx);
            new_vol_roots[vol_idx] = d_idx;
        }

        for (const auto& rr : sc.records) {
            const std::string_view nm = sc.names.get(rr.name_off, rr.name_len);
            if (nm.empty()) continue;

            if (rr.is_dir) {
                const u32 d_idx = static_cast<u32>(stage_dir_off.size());
                stage_dir_off.push_back(stage_dir_names.append(nm));
                stage_dir_len.push_back(static_cast<u16>(nm.size()));
                stage_dir_parent.push_back(kInvalidId);
                stage_dir_mtime.push_back(rr.date_modified);
                stage_dir_ctime.push_back(rr.date_created);
                stage_dir_flags.push_back(pack_entry_flags(true, vol_idx, rr.attrs));
                stage_dir_frn.push_back(rr.frn);
                temp_dir_pfrn.push_back(rr.parent_frn);
                dir_frn_to_idx.insert_or_assign(make_frn_key(vol_idx, rr.frn), d_idx);
                if (rr.frn == sc.root_frn) {
                    new_vol_roots[vol_idx] = d_idx;
                }
            } else {
                stage_file_off.push_back(stage_file_names.append(nm));
                stage_file_len.push_back(static_cast<u16>(nm.size()));
                stage_file_parent.push_back(kInvalidId);
                stage_file_ext.push_back(new_exts.intern(extract_ext(nm)));
                stage_file_size.push_back(rr.file_size);
                stage_file_mtime.push_back(rr.date_modified);
                stage_file_ctime.push_back(rr.date_created);
                stage_file_flags.push_back(pack_entry_flags(true, vol_idx, rr.attrs));
                if (keep_frns) stage_file_frn.push_back(rr.frn);
                temp_file_pfrn.push_back(rr.parent_frn);
            }
        }
        // Release raw scan buffers immediately
        std::vector<RawRecord>().swap(sc.records);
        sc.names.clear();
        ++vol_idx;
    }

    // Pass 2: Link parent_dir IDs and prune orphaned records
    const u32 num_dirs = static_cast<u32>(stage_dir_off.size());
    for (u32 i = 0; i < num_dirs; ++i) {
        const u8 vid = unpack_entry_vol(stage_dir_flags[i]);
        if (i == new_vol_roots[vid]) {
            stage_dir_parent[i] = kInvalidId;
            continue;
        }
        const u64 pkey = make_frn_key(vid, temp_dir_pfrn[i]);
        if (const u32* pid = dir_frn_to_idx.find(pkey)) {
            if (*pid != i) stage_dir_parent[i] = *pid;
        } else {
            stage_dir_flags[i] = set_entry_alive(stage_dir_flags[i], false);
        }
    }
    std::vector<u64>().swap(temp_dir_pfrn);

    // Cycle & ancestor validity verification
    std::vector<u8> dir_valid(num_dirs, 0); // 0=unknown, 1=visiting, 2=valid, 3=orphan
    std::vector<u32> chain;
    chain.reserve(64);
    for (u32 i = 0; i < num_dirs; ++i) {
        if (!unpack_entry_alive(stage_dir_flags[i])) { dir_valid[i] = 3; continue; }
        if (dir_valid[i] != 0) continue;
        chain.clear();
        u32 cur = i;
        u8 status = 3;
        while (cur != kInvalidId) {
            if (dir_valid[cur] == 2) { status = 2; break; }
            if (dir_valid[cur] == 3 || dir_valid[cur] == 1 || !unpack_entry_alive(stage_dir_flags[cur])) {
                status = 3;
                break;
            }
            dir_valid[cur] = 1;
            chain.push_back(cur);
            const u32 p = stage_dir_parent[cur];
            if (p == kInvalidId) { status = 2; break; }
            cur = p;
        }
        for (u32 c : chain) {
            dir_valid[c] = status;
            if (status == 3) stage_dir_flags[c] = set_entry_alive(stage_dir_flags[c], false);
        }
    }

    const u32 num_files = static_cast<u32>(stage_file_off.size());
    for (u32 i = 0; i < num_files; ++i) {
        const u8 vid = unpack_entry_vol(stage_file_flags[i]);
        const u64 pkey = make_frn_key(vid, temp_file_pfrn[i]);
        if (const u32* pid = dir_frn_to_idx.find(pkey)) {
            if (dir_valid[*pid] == 2) {
                stage_file_parent[i] = *pid;
            } else {
                stage_file_flags[i] = set_entry_alive(stage_file_flags[i], false);
            }
        } else {
            stage_file_flags[i] = set_entry_alive(stage_file_flags[i], false);
        }
    }
    dir_frn_to_idx.clear();
    std::vector<u64>().swap(temp_file_pfrn);
    std::vector<u8>().swap(dir_valid);

    // Pass 3: Parallel Sort & Build Compact DirTable
    std::vector<u32> dir_order;
    dir_order.reserve(num_dirs);
    for (u32 i = 0; i < num_dirs; ++i) {
        if (unpack_entry_alive(stage_dir_flags[i])) dir_order.push_back(i);
    }
    parallel_sort_by_name(dir_order, stage_dir_names, stage_dir_off, stage_dir_len);

    std::vector<u32> old_dir_to_new(num_dirs, kInvalidId);
    const u32 final_dirs = static_cast<u32>(dir_order.size());
    for (u32 ni = 0; ni < final_dirs; ++ni) old_dir_to_new[dir_order[ni]] = ni;

    DirTable sorted_dirs;
    build_block_arena_and_pinyin_parallel(
        final_dirs,
        [&](u32 ni) -> std::string_view {
            const u32 oi = dir_order[ni];
            return stage_dir_names.get(stage_dir_off[oi], stage_dir_len[oi]);
        },
        NoExtLookup{},
        sorted_dirs.base_names, sorted_dirs.pinyin);

    stage_dir_names.clear();
    std::vector<u32>().swap(stage_dir_off);
    std::vector<u16>().swap(stage_dir_len);

    sorted_dirs.parent_dir.reserve(final_dirs + 4096);
    sorted_dirs.mtime32.reserve(final_dirs + 4096);
    sorted_dirs.flags.reserve(final_dirs + 4096);
    if (keep_frns) sorted_dirs.frn32.reserve(final_dirs + 4096);
    sorted_dirs.parent_dir.resize(final_dirs);
    sorted_dirs.mtime32.resize(final_dirs);
    sorted_dirs.flags.resize(final_dirs);
    if (keep_frns) sorted_dirs.frn32.resize(final_dirs);

    for (u32 ni = 0; ni < final_dirs; ++ni) {
        const u32 oi = dir_order[ni];
        const u32 old_p = stage_dir_parent[oi];
        sorted_dirs.parent_dir[ni] = (old_p == kInvalidId) ? kInvalidId : old_dir_to_new[old_p];
        sorted_dirs.flags[ni]      = stage_dir_flags[oi];

        const u32 mt = pack_filetime32(stage_dir_mtime[oi]);
        sorted_dirs.mtime32[ni] = mt;
        if (mt == kCompactOverflow32) sorted_dirs.mtime_overflow[ni] = stage_dir_mtime[oi];

        if (keep_frns) {
            const u64 f = stage_dir_frn[oi];
            if (f < kCompactOverflow32) {
                sorted_dirs.frn32[ni] = static_cast<u32>(f);
            } else {
                sorted_dirs.frn32[ni] = kCompactOverflow32;
                sorted_dirs.frn_overflow[ni] = f;
            }
        }
    }
    sorted_dirs.ctime.build_from_getters(
        final_dirs,
        [&](u32 ni) noexcept { return pack_filetime32(stage_dir_ctime[dir_order[ni]]); },
        [&](u32 ni) noexcept { return stage_dir_ctime[dir_order[ni]]; },
        sorted_dirs.mtime32.data());
    for (auto& root_id : new_vol_roots) {
        if (root_id != kInvalidId && root_id < num_dirs) root_id = old_dir_to_new[root_id];
    }
    std::vector<u32>().swap(dir_order);
    std::vector<u32>().swap(stage_dir_parent);
    std::vector<u64>().swap(stage_dir_mtime);
    std::vector<u64>().swap(stage_dir_ctime);
    std::vector<u16>().swap(stage_dir_flags);
    std::vector<u64>().swap(stage_dir_frn);

    // Pass 4: Parallel Sort & Build Ultra-Compact FileTable
    std::vector<u32> file_order;
    file_order.reserve(num_files);
    for (u32 i = 0; i < num_files; ++i) {
        if (unpack_entry_alive(stage_file_flags[i])) file_order.push_back(i);
    }
    parallel_sort_by_name(file_order, stage_file_names, stage_file_off, stage_file_len);

    const u32 final_files = static_cast<u32>(file_order.size());

    // Frequency-sort extensions so IDs 1..254 cover ~99% of all files in 1-byte ext_id8!
    std::vector<u32> ext_counts(new_exts.count(), 0u);
    for (u32 oi : file_order) {
        const u16 eid = stage_file_ext[oi];
        if (eid < ext_counts.size()) ++ext_counts[eid];
    }
    const std::vector<u16> ext_remap = reorder_exts_by_frequency(new_exts, ext_counts);
    std::vector<u32>().swap(ext_counts);

    FileTable sorted_files;
    build_block_arena_and_pinyin_parallel(
        final_files,
        [&](u32 ni) -> std::string_view {
            const u32 oi = file_order[ni];
            return stage_file_names.get(stage_file_off[oi], stage_file_len[oi]);
        },
        [&](u32 ni) -> std::string_view {
            const u16 eid = ext_remap[stage_file_ext[file_order[ni]]];
            return new_exts.name(eid);
        },
        sorted_files.base_names, sorted_files.pinyin);

    stage_file_names.clear();
    std::vector<u32>().swap(stage_file_off);
    std::vector<u16>().swap(stage_file_len);

    const bool need_parent_hi = (final_dirs >= kFileParentInvalid24);
    sorted_files.parent_and_flags.reserve(final_files + 8192);
    sorted_files.mtime32.reserve(final_files + 8192);
    if (need_parent_hi) sorted_files.parent_dir_hi.reserve(final_files + 8192);
    if (keep_frns) sorted_files.frn32.reserve(final_files + 8192);
    sorted_files.parent_and_flags.resize(final_files);
    sorted_files.mtime32.resize(final_files);
    if (need_parent_hi) sorted_files.parent_dir_hi.resize(final_files);
    if (keep_frns) sorted_files.frn32.resize(final_files);

    for (u32 ni = 0; ni < final_files; ++ni) {
        const u32 oi = file_order[ni];
        const u32 pdir = old_dir_to_new[stage_file_parent[oi]];
        const u16 fl = stage_file_flags[oi];
        sorted_files.parent_and_flags[ni] = pack_file_pf(pdir, unpack_entry_alive(fl), unpack_entry_attrs(fl));
        if (need_parent_hi) {
            sorted_files.parent_dir_hi[ni] = (pdir == kInvalidId) ? 0xFFu : static_cast<u8>(pdir >> 24);
        }

        const u32 mt = pack_filetime32(stage_file_mtime[oi]);
        sorted_files.mtime32[ni] = mt;
        if (mt == kCompactOverflow32) sorted_files.mtime_overflow[ni] = stage_file_mtime[oi];

        if (keep_frns) {
            const u64 f = stage_file_frn[oi];
            if (f < kCompactOverflow32) {
                sorted_files.frn32[ni] = static_cast<u32>(f);
            } else {
                sorted_files.frn32[ni] = kCompactOverflow32;
                sorted_files.frn_overflow[ni] = f;
            }
        }
    }

    sorted_files.exts.build_from_getter(
        final_files,
        [&](u32 ni) noexcept { return ext_remap[stage_file_ext[file_order[ni]]]; },
        8192);
    sorted_files.sizes.build_from_getter(
        final_files,
        [&](u32 ni) noexcept { return stage_file_size[file_order[ni]]; },
        8192);
    sorted_files.ctime.build_from_getters(
        final_files,
        [&](u32 ni) noexcept { return pack_filetime32(stage_file_ctime[file_order[ni]]); },
        [&](u32 ni) noexcept { return stage_file_ctime[file_order[ni]]; },
        sorted_files.mtime32.data());

    // Commit atomically under exclusive lock (FRN index & Fast Sort are built LAZILY!)
    {
        std::unique_lock<std::shared_mutex> lk(mtx_);
        volumes_      = std::move(new_vols);
        vol_root_dir_ = std::move(new_vol_roots);
        dirs_         = std::move(sorted_dirs);
        files_        = std::move(sorted_files);
        exts_         = std::move(new_exts);
        frn_index_.clear();
        frn_index_built_ = false;
        base_sorted_  = true;
        live_dirs_.store(final_dirs, std::memory_order_relaxed);
        live_files_.store(final_files, std::memory_order_relaxed);
        mutation_epoch_.fetch_add(1, std::memory_order_release);
    }
}

void FileDatabase::ensure_sort_by_size() const {
    const u64 ep = mutation_epoch_.load(std::memory_order_acquire);
    std::lock_guard<std::mutex> lk(sort_cache_mtx_);
    const u32 nf = files_.size();
    if (files_.sort_size_epoch == ep && files_.sort_by_size.size() == nf) return;

    std::vector<u32> size_keys(nf);
    if (nf >= 131072) {
        ThreadPool::global().parallel_for(nf, 32768, [&](u32, size_t b, size_t e) {
            u32* dst = size_keys.data();
            for (size_t i = b; i < e; ++i) dst[i] = files_.get_size32(static_cast<u32>(i));
        });
    } else {
        for (u32 i = 0; i < nf; ++i) size_keys[i] = files_.get_size32(i);
    }

    parallel_radix_sort_u32_indices(size_keys, files_.sort_by_size);
    // Exact 64-bit tie-break for the tiny tail of files >= 4 GB
    if (files_.sizes.has_overflow64() && !files_.sort_by_size.empty()) {
        size_t tail = files_.sort_by_size.size();
        while (tail > 0 && size_keys[files_.sort_by_size[tail - 1]] == kCompactOverflow32) {
            --tail;
        }
        if (tail < files_.sort_by_size.size()) {
            std::sort(files_.sort_by_size.begin() + tail, files_.sort_by_size.end(),
                      [&](u32 a, u32 b) {
                          const u64 sa = files_.get_size(a);
                          const u64 sb = files_.get_size(b);
                          return sa != sb ? (sa < sb) : (a < b);
                      });
        }
    }
    files_.sort_size_epoch = ep;
}

void FileDatabase::ensure_sort_by_mtime() const {
    const u64 ep = mutation_epoch_.load(std::memory_order_acquire);
    std::lock_guard<std::mutex> lk(sort_cache_mtx_);
    if (files_.sort_mtime_epoch == ep && files_.sort_by_mtime.size() == files_.size()) return;

    parallel_radix_sort_u32_indices(files_.mtime32, files_.sort_by_mtime);
    if (!files_.mtime_overflow.empty() && !files_.sort_by_mtime.empty()) {
        size_t tail = files_.sort_by_mtime.size();
        while (tail > 0 && files_.mtime32[files_.sort_by_mtime[tail - 1]] == kCompactOverflow32) {
            --tail;
        }
        if (tail < files_.sort_by_mtime.size()) {
            std::sort(files_.sort_by_mtime.begin() + tail, files_.sort_by_mtime.end(),
                      [&](u32 a, u32 b) {
                          const u64 ma = files_.get_mtime(a);
                          const u64 mb = files_.get_mtime(b);
                          return ma != mb ? (ma < mb) : (a < b);
                      });
        }
    }
    files_.sort_mtime_epoch = ep;
}

void FileDatabase::finalize_after_load(u32 live_dirs, u32 live_files, bool base_sorted) {
    vol_root_dir_.assign(volumes_.size(), kInvalidId);
    for (u32 i = 0; i < dirs_.size(); ++i) {
        if (!dirs_.is_alive(i)) continue;
        if (dirs_.parent_dir[i] == kInvalidId) {
            const u8 vid = dirs_.vol_id(i);
            if (vid < vol_root_dir_.size()) vol_root_dir_[vid] = i;
        }
    }
    frn_index_.clear();
    frn_index_built_ = false;
    files_.clear_sort_caches();
    live_dirs_.store(live_dirs, std::memory_order_relaxed);
    live_files_.store(live_files, std::memory_order_relaxed);
    base_sorted_ = base_sorted;
    mutation_epoch_.fetch_add(1, std::memory_order_release);
}

void FileDatabase::ensure_frn_index_locked() {
    if (frn_index_built_) return;
    frn_index_built_ = true;

    const size_t nv = volumes_.size();
    frn_index_.clear();
    frn_index_.resize(nv);
    if (nv == 0 || (!dirs_.has_frn() && !files_.has_frn())) return;

    std::vector<u64> max_frn(nv, 0);
    std::vector<u64> counts(nv, 0);

    if (dirs_.has_frn()) {
        for (u32 i = 0; i < dirs_.size(); ++i) {
            if (!dirs_.is_alive(i)) continue;
            const u8 v = dirs_.vol_id(i);
            if (v >= nv) continue;
            const u64 f = dirs_.get_frn(i);
            if (f > max_frn[v]) max_frn[v] = f;
            ++counts[v];
        }
    }
    if (files_.has_frn()) {
        for (u32 i = 0; i < files_.size(); ++i) {
            if (!files_.is_alive(i)) continue;
            const u32 pd = files_.get_parent_dir(i);
            if (pd >= dirs_.size()) continue;
            const u8 v = dirs_.vol_id(pd);
            if (v >= nv) continue;
            const u64 f = files_.get_frn(i);
            if (f > max_frn[v]) max_frn[v] = f;
            ++counts[v];
        }
    }

    for (size_t v = 0; v < nv; ++v) {
        if (counts[v] == 0) continue;
        const u64 dense_limit = std::max<u64>(counts[v] * 2ULL + 1024ULL, 65536ULL);
        if (max_frn[v] <= dense_limit && max_frn[v] < 250000000ULL) {
            frn_index_[v].direct.assign(static_cast<size_t>(max_frn[v] + 1), kInvalidId);
        } else {
            frn_index_[v].overflow.reserve(static_cast<size_t>(counts[v] + 64));
        }
    }

    if (dirs_.has_frn()) {
        for (u32 i = 0; i < dirs_.size(); ++i) {
            if (!dirs_.is_alive(i)) continue;
            const u8 v = dirs_.vol_id(i);
            if (v < nv) frn_index_[v].set(dirs_.get_frn(i), EntryRef::make_dir(i).raw);
        }
    }
    if (files_.has_frn()) {
        for (u32 i = 0; i < files_.size(); ++i) {
            if (!files_.is_alive(i)) continue;
            const u32 pd = files_.get_parent_dir(i);
            if (pd >= dirs_.size()) continue;
            const u8 v = dirs_.vol_id(pd);
            if (v < nv) frn_index_[v].set(files_.get_frn(i), EntryRef::make_file(i).raw);
        }
    }
}

bool FileDatabase::needs_compaction() const noexcept {
    return !base_sorted_ ||
           dirs_.delta_count() > 0 || !dirs_.renamed_base.empty() || !dirs_.dead_base_ids.empty() ||
           files_.delta_count() > 0 || !files_.renamed_base.empty() || !files_.dead_base_ids.empty();
}

void FileDatabase::compact() {
    std::unique_lock<std::shared_mutex> lk(mtx_);
    if (!needs_compaction()) return;

    const u32 old_nd = dirs_.size();
    const u32 old_nf = files_.size();
    const bool keep_frns = dirs_.has_frn() || files_.has_frn();

    // 1. Rebuild DirTable in exact sorted order
    std::vector<u32> dir_order;
    dir_order.reserve(live_dirs_.load(std::memory_order_relaxed));
    for (u32 i = 0; i < old_nd; ++i) {
        if (dirs_.is_alive(i)) dir_order.push_back(i);
    }

    // Fast path: if base was sorted, only sort delta+renamed and merge with already-sorted base!
    if (base_sorted_) {
        const u32 bc = dirs_.base_count();
        std::vector<u32> base_live;
        std::vector<u32> extra;
        base_live.reserve(dir_order.size());
        for (u32 i : dir_order) {
            if (i < bc && !dirs_.is_renamed_base(i)) base_live.push_back(i);
            else extra.push_back(i);
        }
        std::string sa, sb;
        std::sort(extra.begin(), extra.end(), [&](u32 a, u32 b) {
            dirs_.get_name(a, sa);
            dirs_.get_name(b, sb);
            return compare_nocase_ascii(sa, sb) < 0;
        });
        dir_order.clear();
        dir_order.reserve(base_live.size() + extra.size());
        size_t bi = 0, ei = 0;
        char buf_a[1024];
        while (bi < base_live.size() && ei < extra.size()) {
            const auto na = dirs_.get_name_buf(base_live[bi], buf_a, sizeof(buf_a));
            dirs_.get_name(extra[ei], sb);
            if (compare_nocase_ascii(na, sb) <= 0) dir_order.push_back(base_live[bi++]);
            else dir_order.push_back(extra[ei++]);
        }
        while (bi < base_live.size()) dir_order.push_back(base_live[bi++]);
        while (ei < extra.size()) dir_order.push_back(extra[ei++]);
    } else {
        StringArena tmp_names;
        std::vector<u32> tmp_off(old_nd, 0);
        std::vector<u16> tmp_len(old_nd, 0);
        std::string s;
        for (u32 i : dir_order) {
            dirs_.get_name(i, s);
            tmp_off[i] = tmp_names.append(s);
            tmp_len[i] = static_cast<u16>(s.size());
        }
        parallel_sort_by_name(dir_order, tmp_names, tmp_off, tmp_len);
    }

    const u32 new_nd = static_cast<u32>(dir_order.size());
    std::vector<u32> old_dir_to_new(old_nd, kInvalidId);
    for (u32 ni = 0; ni < new_nd; ++ni) old_dir_to_new[dir_order[ni]] = ni;

    DirTable new_dirs;
    {
        BlockNameArena::Builder b;
        b.reserve(new_nd);
        std::string nm;
        for (u32 ni = 0; ni < new_nd; ++ni) {
            dirs_.get_name(dir_order[ni], nm);
            b.append(nm);
            if (const u32 mask = compute_pinyin_char_mask(nm); mask != 0) {
                new_dirs.pinyin.append_sorted(ni, mask);
            }
        }
        b.finish(new_dirs.base_names);
    }
    new_dirs.parent_dir.reserve(new_nd + 4096);
    new_dirs.mtime32.reserve(new_nd + 4096);
    new_dirs.flags.reserve(new_nd + 4096);
    if (keep_frns) new_dirs.frn32.reserve(new_nd + 4096);
    new_dirs.parent_dir.resize(new_nd);
    new_dirs.mtime32.resize(new_nd);
    new_dirs.flags.resize(new_nd);
    if (keep_frns) new_dirs.frn32.resize(new_nd);

    for (u32 ni = 0; ni < new_nd; ++ni) {
        const u32 oi = dir_order[ni];
        const u32 op = dirs_.parent_dir[oi];
        new_dirs.parent_dir[ni] = (op == kInvalidId) ? kInvalidId : old_dir_to_new[op];
        new_dirs.mtime32[ni]    = dirs_.mtime32[oi];
        new_dirs.flags[ni]      = dirs_.flags[oi];
        if (dirs_.mtime32[oi] == kCompactOverflow32) new_dirs.mtime_overflow[ni] = dirs_.get_mtime(oi);
        if (keep_frns) {
            new_dirs.frn32[ni] = oi < dirs_.frn32.size() ? dirs_.frn32[oi] : 0u;
            if (new_dirs.frn32[ni] == kCompactOverflow32) new_dirs.frn_overflow[ni] = dirs_.get_frn(oi);
        }
    }
    new_dirs.ctime.build_from_getters(
        new_nd,
        [&](u32 ni) noexcept { return dirs_.get_ctime32(dir_order[ni]); },
        [&](u32 ni) noexcept { return dirs_.get_ctime(dir_order[ni]); },
        new_dirs.mtime32.data());
    for (auto& r : vol_root_dir_) {
        if (r != kInvalidId && r < old_nd) r = old_dir_to_new[r];
    }
    dirs_ = std::move(new_dirs);
    dirs_.shrink_to_fit();

    // 2. Rebuild FileTable in exact sorted order
    std::vector<u32> file_order;
    file_order.reserve(live_files_.load(std::memory_order_relaxed));
    for (u32 i = 0; i < old_nf; ++i) {
        if (!files_.is_alive(i)) continue;
        const u32 op = files_.get_parent_dir(i);
        if (op == kInvalidId || op >= old_nd || old_dir_to_new[op] == kInvalidId) continue;
        file_order.push_back(i);
    }

    const auto old_ext_lookup = files_.ext_lookup(exts_);
    if (base_sorted_) {
        const u32 bc = files_.base_count();
        std::vector<u32> base_live;
        std::vector<u32> extra;
        base_live.reserve(file_order.size());
        for (u32 i : file_order) {
            if (i < bc && !files_.is_renamed_base(i)) base_live.push_back(i);
            else extra.push_back(i);
        }
        if (extra.empty()) {
            file_order.swap(base_live);
        } else if (extra.size() <= 8192) {
            std::string sa, sb;
            std::sort(extra.begin(), extra.end(), [&](u32 a, u32 b) {
                files_.get_name(a, sa, exts_);
                files_.get_name(b, sb, exts_);
                return compare_nocase_ascii(sa, sb) < 0;
            });
            // Find exact merge positions using O(log N) lower_bound on base_names!
            file_order.clear();
            file_order.reserve(base_live.size() + extra.size());
            size_t bi = 0;
            for (u32 ei : extra) {
                files_.get_name(ei, sb, exts_);
                const u32 lb = files_.base_names.lower_bound_nocase(sb, old_ext_lookup);
                while (bi < base_live.size() && base_live[bi] < lb) {
                    file_order.push_back(base_live[bi++]);
                }
                file_order.push_back(ei);
            }
            while (bi < base_live.size()) file_order.push_back(base_live[bi++]);
        } else {
            // Large unsorted tail: fall back to full parallel 8-byte-prefix sort
            std::vector<u32>().swap(base_live);
            std::vector<u32>().swap(extra);
            StringArena tmp_names;
            std::vector<u32> tmp_off(old_nf, 0);
            std::vector<u16> tmp_len(old_nf, 0);
            std::string s;
            for (u32 i : file_order) {
                files_.get_name(i, s, exts_);
                tmp_off[i] = tmp_names.append(s);
                tmp_len[i] = static_cast<u16>(s.size());
            }
            parallel_sort_by_name(file_order, tmp_names, tmp_off, tmp_len);
        }
    } else {
        StringArena tmp_names;
        std::vector<u32> tmp_off(old_nf, 0);
        std::vector<u16> tmp_len(old_nf, 0);
        std::string s;
        for (u32 i : file_order) {
            files_.get_name(i, s, exts_);
            tmp_off[i] = tmp_names.append(s);
            tmp_len[i] = static_cast<u16>(s.size());
        }
        parallel_sort_by_name(file_order, tmp_names, tmp_off, tmp_len);
    }

    const u32 new_nf = static_cast<u32>(file_order.size());

    // Frequency-sort extensions into a fresh interner so top 254 always fit in u8 ext_id8!
    ExtInterner new_exts = exts_;
    std::vector<u32> ext_counts(new_exts.count(), 0u);
    for (u32 oi : file_order) {
        const u16 eid = files_.get_ext_id(oi);
        if (eid < ext_counts.size()) ++ext_counts[eid];
    }
    const std::vector<u16> ext_remap = reorder_exts_by_frequency(new_exts, ext_counts);
    std::vector<u32>().swap(ext_counts);

    FileTable new_files;
    {
        build_block_arena_and_pinyin_parallel(
            new_nf,
            [&](u32 ni) -> std::string_view {
                thread_local std::string tl_nm;
                files_.get_name(file_order[ni], tl_nm, exts_);
                return tl_nm;
            },
            [&](u32 ni) -> std::string_view {
                return new_exts.name(ext_remap[files_.get_ext_id(file_order[ni])]);
            },
            new_files.base_names, new_files.pinyin);
    }
    const bool need_parent_hi = (new_nd >= kFileParentInvalid24);
    new_files.parent_and_flags.reserve(new_nf + 8192);
    new_files.mtime32.reserve(new_nf + 8192);
    if (need_parent_hi) new_files.parent_dir_hi.reserve(new_nf + 8192);
    if (keep_frns) new_files.frn32.reserve(new_nf + 8192);
    new_files.parent_and_flags.resize(new_nf);
    new_files.mtime32.resize(new_nf);
    if (need_parent_hi) new_files.parent_dir_hi.resize(new_nf);
    if (keep_frns) new_files.frn32.resize(new_nf);

    for (u32 ni = 0; ni < new_nf; ++ni) {
        const u32 oi = file_order[ni];
        const u32 new_p = old_dir_to_new[files_.get_parent_dir(oi)];
        new_files.parent_and_flags[ni] = pack_file_pf(new_p, true, files_.attrs(oi));
        if (need_parent_hi) {
            new_files.parent_dir_hi[ni] = (new_p == kInvalidId) ? 0xFFu : static_cast<u8>(new_p >> 24);
        }
        new_files.mtime32[ni] = files_.mtime32[oi];
        if (files_.mtime32[oi] == kCompactOverflow32) new_files.mtime_overflow[ni] = files_.get_mtime(oi);
        if (keep_frns) {
            new_files.frn32[ni] = oi < files_.frn32.size() ? files_.frn32[oi] : 0u;
            if (new_files.frn32[ni] == kCompactOverflow32) new_files.frn_overflow[ni] = files_.get_frn(oi);
        }
    }
    new_files.exts.build_from_getter(
        new_nf,
        [&](u32 ni) noexcept { return ext_remap[files_.get_ext_id(file_order[ni])]; },
        8192);
    new_files.sizes.build_from_getter(
        new_nf,
        [&](u32 ni) noexcept { return files_.get_size(file_order[ni]); },
        8192);
    new_files.ctime.build_from_getters(
        new_nf,
        [&](u32 ni) noexcept { return files_.get_ctime32(file_order[ni]); },
        [&](u32 ni) noexcept { return files_.get_ctime(file_order[ni]); },
        new_files.mtime32.data());

    exts_  = std::move(new_exts);
    files_ = std::move(new_files);
    files_.shrink_to_fit();
    frn_index_.clear();
    frn_index_built_ = false;
    base_sorted_ = true;
    live_dirs_.store(new_nd, std::memory_order_relaxed);
    live_files_.store(new_nf, std::memory_order_relaxed);
    mutation_epoch_.fetch_add(1, std::memory_order_release);
}

void FileDatabase::build_synthetic(u32 num_dirs, u32 num_files) {
    RawScanResult sc;
    sc.volume.volume_id = 0;
    sc.volume.drive_letter = L'D';
    sc.volume.root_path = "D:";
    sc.volume.fs_name = "NTFS";
    sc.volume.is_ntfs = true;
    sc.root_frn = 5;
    sc.success = true;

    sc.records.reserve(static_cast<size_t>(num_dirs) + num_files + 16);
    sc.names.reserve((static_cast<size_t>(num_dirs) + num_files) * 24 + 65536);

    {
        RawRecord root{};
        root.frn = 5;
        root.parent_frn = 5;
        root.attrs = FILE_ATTRIBUTE_DIRECTORY;
        root.is_dir = 1;
        root.name_off = sc.names.append("D:");
        root.name_len = 2;
        sc.records.push_back(root);
    }

    static const char* kDirNames[] = {
        "Engine", "src", "render", "vulkan", "ntfs", "core", "query", "ui",
        "assets", "shaders", "textures", "models", "audio", "build", "Release", "Documents"
    };
    static const char* kPrefixes[] = {
        "vulkan", "shader", "mft", "usn", "avx2", "simd", "render", "mesh", "texture",
        "physics", "audio", "memory", "arena", "query", "index", "window", "dialog",
        "config", "cache", "pipeline", "shadow", "particle", "camera", "network"
    };
    static const char* kSuffixes[] = {
        "manager", "parser", "reader", "writer", "engine", "system", "pool", "buffer",
        "utils", "helper", "impl", "test", "bench", "view", "node", "graph", "pass"
    };
    static const char* kExts[] = {
        "cpp", "h", "hpp", "hlsl", "png", "jpg", "dds", "mp4", "mkv", "wav", "flac",
        "pdf", "docx", "xlsx", "md", "json", "exe", "dll", "zip", "7z", "pak", "bin", "tmp"
    };

    u64 frn = 100;
    std::vector<u64> dir_frns;
    dir_frns.reserve(num_dirs + 1);
    dir_frns.push_back(5);

    char name_buf[128];
    for (u32 i = 0; i < num_dirs; ++i) {
        const u64 pfrn = dir_frns[i % std::min<size_t>(dir_frns.size(), 64u)];
        const int len = std::snprintf(name_buf, sizeof(name_buf), "%s_%u", kDirNames[i % 16], i);
        RawRecord rr{};
        rr.frn = frn;
        rr.parent_frn = pfrn;
        rr.attrs = FILE_ATTRIBUTE_DIRECTORY;
        rr.is_dir = 1;
        rr.date_modified = 134000000000000000ULL + static_cast<u64>(i) * 10000000ULL;
        rr.date_created  = rr.date_modified;
        rr.name_off = sc.names.append_raw(name_buf, static_cast<size_t>(len));
        rr.name_len = static_cast<u16>(len);
        sc.records.push_back(rr);
        dir_frns.push_back(frn++);
    }

    const char* cn_files[] = {
        "文件管理方案.docx", "项目架构设计.pdf", "性能优化笔记.md", "财务报表_2026.xlsx", "vulkan_renderer.cpp"
    };
    for (int k = 0; k < 5; ++k) {
        RawRecord rr{};
        rr.frn = frn++;
        rr.parent_frn = dir_frns[std::min<size_t>(1 + k, dir_frns.size() - 1)];
        rr.file_size = 1024ULL * (50 + k * 200);
        rr.date_modified = 134100000000000000ULL + static_cast<u64>(k) * 10000000ULL;
        rr.date_created = rr.date_modified;
        rr.attrs = FILE_ATTRIBUTE_ARCHIVE;
        rr.is_dir = 0;
        const size_t nlen = std::strlen(cn_files[k]);
        rr.name_off = sc.names.append_raw(cn_files[k], nlen);
        rr.name_len = static_cast<u16>(nlen);
        sc.records.push_back(rr);
    }

    u32 rng = 0x12345678u;
    for (u32 i = 0; i < num_files; ++i) {
        rng = rng * 1664525u + 1013904223u;
        const int len = std::snprintf(
            name_buf, sizeof(name_buf), "%s_%s_%05u.%s",
            kPrefixes[i % 24],
            kSuffixes[(i / 24) % 17],
            i % 100000,
            kExts[(rng >> 16) % 23]);
        RawRecord rr{};
        rr.frn = frn++;
        rr.parent_frn = dir_frns[1 + (i % (dir_frns.size() - 1 ? dir_frns.size() - 1 : 1))];
        rr.file_size = static_cast<u64>((rng & 0xFFFFu) + 1) * ((i % 97 == 0) ? 4096ULL : 32ULL);
        rr.date_modified = 133900000000000000ULL + static_cast<u64>(rng) * 100000ULL;
        rr.date_created  = rr.date_modified;
        rr.attrs = FILE_ATTRIBUTE_ARCHIVE;
        rr.is_dir = 0;
        rr.name_off = sc.names.append_raw(name_buf, static_cast<size_t>(len));
        rr.name_len = static_cast<u16>(len);
        sc.records.push_back(rr);
    }

    std::vector<RawScanResult> list;
    list.push_back(std::move(sc));
    build_from_scans(std::move(list));
}

// O(log N) lookup using sorted BlockNameArena (0 extra RAM, ~2 microseconds instead of 14 ms!)
u32 FileDatabase::find_dir_by_rel_path(u8 vol_id, std::string_view rel_dir) const {
    if (vol_id >= vol_root_dir_.size()) return kInvalidId;
    u32 cur = vol_root_dir_[vol_id];
    if (cur == kInvalidId || rel_dir.empty()) return cur;

    const u32 bc = dirs_.base_count();
    const u32 nb = dirs_.base_names.block_count();

    size_t pos = 0;
    while (pos < rel_dir.size()) {
        size_t sep = rel_dir.find('\\', pos);
        if (sep == std::string_view::npos) sep = rel_dir.size();
        const std::string_view seg = rel_dir.substr(pos, sep - pos);
        if (!seg.empty()) {
            u32 found = kInvalidId;

            // 1. Check sorted base via O(log N) binary search!
            if (base_sorted_ && bc > 0) {
                const u32 start_idx = dirs_.base_names.lower_bound_nocase(seg);
                u32 b = start_idx >> BlockNameArena::kBlockShift;
                char b0_buf[1024];
                while (b < nb && found == kInvalidId) {
                    // Stop as soon as block's first entry > seg
                    if (b > (start_idx >> BlockNameArena::kBlockShift) &&
                        compare_nocase_ascii(dirs_.base_names.block_first_entry_buf(b, b0_buf, sizeof(b0_buf)), seg) > 0) {
                        break;
                    }
                    bool past_seg = false;
                    dirs_.base_names.for_each_in_block(b, [&](u32 idx, std::string_view nm) {
                        if (idx < start_idx || found != kInvalidId || past_seg) return;
                        const int c = compare_nocase_ascii(nm, seg);
                        if (c > 0) { past_seg = true; return; }
                        if (c == 0 && dirs_.parent_dir[idx] == cur && dirs_.is_alive(idx) &&
                            !dirs_.is_renamed_base(idx)) {
                            found = idx;
                        }
                    });
                    if (past_seg) break;
                    ++b;
                }
            }

            // 2. Check renamed base dirs (typically 0 entries)
            if (found == kInvalidId && !dirs_.renamed_base.empty()) {
                for (const auto& [idx, span] : dirs_.renamed_base) {
                    if (dirs_.parent_dir[idx] == cur && dirs_.is_alive(idx) &&
                        compare_nocase_ascii(dirs_.delta_names.get(span.first, span.second), seg) == 0) {
                        found = idx;
                        break;
                    }
                }
            }

            // 3. Check tiny delta tail
            if (found == kInvalidId) {
                for (u32 i = bc; i < dirs_.size(); ++i) {
                    if (dirs_.parent_dir[i] == cur && dirs_.is_alive(i)) {
                        const u32 di = i - bc;
                        if (compare_nocase_ascii(dirs_.delta_names.get(dirs_.delta_name_off[di], dirs_.delta_name_len[di]), seg) == 0) {
                            found = i;
                            break;
                        }
                    }
                }
            }

            if (found == kInvalidId) return kInvalidId;
            cur = found;
        }
        pos = sep + 1;
    }
    return cur;
}

EntryRef FileDatabase::find_entry_by_rel_path(u8 vol_id, std::string_view rel_path) const {
    const size_t sep = rel_path.rfind('\\');
    const std::string_view dir_part = (sep == std::string_view::npos) ? std::string_view{} : rel_path.substr(0, sep);
    const std::string_view name_part = (sep == std::string_view::npos) ? rel_path : rel_path.substr(sep + 1);
    const u32 pdir = find_dir_by_rel_path(vol_id, dir_part);
    if (pdir == kInvalidId || name_part.empty()) return EntryRef{};

    // 1. Search FileTable base via O(log N) binary search!
    {
        const u32 bc = files_.base_count();
        const u32 nb = files_.base_names.block_count();
        const auto ext_lk = files_.ext_lookup(exts_);
        if (base_sorted_ && bc > 0) {
            const u32 start_idx = files_.base_names.lower_bound_nocase(name_part, ext_lk);
            u32 b = start_idx >> BlockNameArena::kBlockShift;
            u32 found = kInvalidId;
            char b0_buf[1024];
            while (b < nb && found == kInvalidId) {
                if (b > (start_idx >> BlockNameArena::kBlockShift) &&
                    compare_nocase_ascii(files_.base_names.block_first_entry_buf(b, b0_buf, sizeof(b0_buf), ext_lk), name_part) > 0) {
                    break;
                }
                bool past = false;
                files_.base_names.for_each_in_block(b, [&](u32 idx, std::string_view nm) {
                    if (idx < start_idx || found != kInvalidId || past) return;
                    const int c = compare_nocase_ascii(nm, name_part);
                    if (c > 0) { past = true; return; }
                    if (c == 0 && files_.get_parent_dir(idx) == pdir && files_.is_alive(idx) &&
                        !files_.is_renamed_base(idx)) {
                        found = idx;
                    }
                }, ext_lk);
                if (past) break;
                ++b;
            }
            if (found != kInvalidId) return EntryRef::make_file(found);
        }
        if (!files_.renamed_base.empty()) {
            for (const auto& [idx, span] : files_.renamed_base) {
                if (files_.get_parent_dir(idx) == pdir && files_.is_alive(idx) &&
                    compare_nocase_ascii(files_.delta_names.get(span.off, span.len), name_part) == 0) {
                    return EntryRef::make_file(idx);
                }
            }
        }
        for (u32 i = bc; i < files_.size(); ++i) {
            if (files_.get_parent_dir(i) == pdir && files_.is_alive(i)) {
                const u32 di = i - bc;
                if (compare_nocase_ascii(files_.delta_names.get(files_.delta_name_off[di], files_.delta_name_len[di]), name_part) == 0) {
                    return EntryRef::make_file(i);
                }
            }
        }
    }

    // 2. Search DirTable via O(log N) binary search!
    {
        const u32 bc = dirs_.base_count();
        const u32 nb = dirs_.base_names.block_count();
        if (base_sorted_ && bc > 0) {
            const u32 start_idx = dirs_.base_names.lower_bound_nocase(name_part);
            u32 b = start_idx >> BlockNameArena::kBlockShift;
            u32 found = kInvalidId;
            char b0_buf[1024];
            while (b < nb && found == kInvalidId) {
                if (b > (start_idx >> BlockNameArena::kBlockShift) &&
                    compare_nocase_ascii(dirs_.base_names.block_first_entry_buf(b, b0_buf, sizeof(b0_buf)), name_part) > 0) {
                    break;
                }
                bool past = false;
                dirs_.base_names.for_each_in_block(b, [&](u32 idx, std::string_view nm) {
                    if (idx < start_idx || found != kInvalidId || past) return;
                    const int c = compare_nocase_ascii(nm, name_part);
                    if (c > 0) { past = true; return; }
                    if (c == 0 && dirs_.parent_dir[idx] == pdir && dirs_.is_alive(idx) &&
                        !dirs_.is_renamed_base(idx)) {
                        found = idx;
                    }
                });
                if (past) break;
                ++b;
            }
            if (found != kInvalidId) return EntryRef::make_dir(found);
        }
        if (!dirs_.renamed_base.empty()) {
            for (const auto& [idx, span] : dirs_.renamed_base) {
                if (dirs_.parent_dir[idx] == pdir && dirs_.is_alive(idx) &&
                    compare_nocase_ascii(dirs_.delta_names.get(span.first, span.second), name_part) == 0) {
                    return EntryRef::make_dir(idx);
                }
            }
        }
        for (u32 i = bc; i < dirs_.size(); ++i) {
            if (dirs_.parent_dir[i] == pdir && dirs_.is_alive(i)) {
                const u32 di = i - bc;
                if (compare_nocase_ascii(dirs_.delta_names.get(dirs_.delta_name_off[di], dirs_.delta_name_len[di]), name_part) == 0) {
                    return EntryRef::make_dir(i);
                }
            }
        }
    }

    return EntryRef{};
}

u32 FileDatabase::apply_changes(const std::vector<FsChangeEvent>& batch, u8 vol_id, i64 latest_usn) {
    if (batch.empty()) return 0;

    // Phase 0: Pre-fetch filesystem metadata OUTSIDE the exclusive lock so UI WM_PAINT NEVER stalls!
    struct PrefetchInfo {
        bool valid = false;
        WIN32_FILE_ATTRIBUTE_DATA fad{};
    };
    std::vector<PrefetchInfo> prefetched(batch.size());
    bool has_usn_events = false;
    bool has_usn_modify = false;
    std::vector<std::string> vol_roots;
    {
        std::shared_lock<std::shared_mutex> slk(mtx_);
        vol_roots.reserve(volumes_.size());
        for (const auto& v : volumes_) vol_roots.push_back(v.root_path);
    }

    for (size_t idx = 0; idx < batch.size(); ++idx) {
        const auto& ev = batch[idx];
        if (ev.is_rel_path) {
            if ((ev.kind == FsChangeKind::Create || ev.kind == FsChangeKind::Rename ||
                 ev.kind == FsChangeKind::Modify) &&
                ev.volume_id < vol_roots.size()) {
                const std::string full = vol_roots[ev.volume_id] + "\\" + ev.name;
                if (GetFileAttributesExW(utf8_to_utf16(full).c_str(), GetFileExInfoStandard, &prefetched[idx].fad)) {
                    prefetched[idx].valid = true;
                }
            }
        } else {
            has_usn_events = true;
            if (ev.kind == FsChangeKind::Modify) has_usn_modify = true;
        }
    }

    // If there are USN events and FRN index wasn't built yet, build it now (once!)
    if (has_usn_events && !frn_index_built_) {
        std::unique_lock<std::shared_mutex> lk(mtx_);
        ensure_frn_index_locked();
    }

    // If there are USN Modify events, resolve their full paths under brief shared_lock and stat OUTSIDE lock!
    if (has_usn_modify) {
        std::vector<std::pair<size_t, std::string>> to_stat;
        {
            std::shared_lock<std::shared_mutex> slk(mtx_);
            std::string full;
            for (size_t idx = 0; idx < batch.size(); ++idx) {
                const auto& ev = batch[idx];
                if (!ev.is_rel_path && ev.kind == FsChangeKind::Modify && ev.volume_id < frn_index_.size()) {
                    const u32 raw = frn_index_[ev.volume_id].find(ev.frn);
                    if (raw != kInvalidId) {
                        const EntryRef ref{ raw };
                        if (!ref.is_dir() && is_alive(ref)) {
                            get_entry_full_path(ref, full);
                            if (!full.empty()) to_stat.emplace_back(idx, full);
                        }
                    }
                }
            }
        }
        for (const auto& [idx, full] : to_stat) {
            if (GetFileAttributesExW(utf8_to_utf16(full).c_str(), GetFileExInfoStandard, &prefetched[idx].fad)) {
                prefetched[idx].valid = true;
            }
        }
    }

    // Phase 1: Pure in-memory update under ultra-brief exclusive lock (< 0.05 ms!)
    std::unique_lock<std::shared_mutex> lk(mtx_);

    if (vol_id < volumes_.size() && latest_usn > 0) {
        volumes_[vol_id].next_usn = latest_usn;
    }

    u32 applied = 0;
    const bool keep_dir_frn  = dirs_.has_frn();
    const bool keep_file_frn = files_.has_frn();

    auto append_dir_delta = [&](std::string_view name, u32 pdir, u64 mt, u64 ct, u32 attrs, u8 vid, u64 frn) -> u32 {
        const u32 idx = dirs_.size();
        if (dirs_.parent_dir.size() == dirs_.parent_dir.capacity()) {
            const size_t next_cap = dirs_.parent_dir.size() + 4096;
            dirs_.parent_dir.reserve(next_cap);
            dirs_.mtime32.reserve(next_cap);
            dirs_.flags.reserve(next_cap);
            if (keep_dir_frn) dirs_.frn32.reserve(next_cap);
        }
        dirs_.delta_name_off.push_back(dirs_.delta_names.append(name));
        dirs_.delta_name_len.push_back(static_cast<u16>(name.size()));
        if (const u32 mask = compute_pinyin_char_mask(name); mask != 0) {
            dirs_.pinyin.set_dynamic(idx, mask);
        }
        dirs_.parent_dir.push_back(pdir);
        const u32 mt32 = pack_filetime32(mt);
        dirs_.mtime32.push_back(mt32);
        if (mt32 == kCompactOverflow32) dirs_.mtime_overflow[idx] = mt;
        dirs_.ctime.push_delta(idx, ct);
        dirs_.flags.push_back(pack_entry_flags(true, vid, attrs | FILE_ATTRIBUTE_DIRECTORY));
        if (keep_dir_frn) {
            if (frn < kCompactOverflow32) dirs_.frn32.push_back(static_cast<u32>(frn));
            else { dirs_.frn32.push_back(kCompactOverflow32); dirs_.frn_overflow[idx] = frn; }
        }
        live_dirs_.fetch_add(1, std::memory_order_relaxed);
        return idx;
    };

    auto append_file_delta = [&](std::string_view name, u32 pdir, u64 fsz, u64 mt, u64 ct, u32 attrs, u8, u64 frn) -> u32 {
        const u32 idx = files_.size();
        if (files_.parent_and_flags.size() == files_.parent_and_flags.capacity()) {
            const size_t next_cap = files_.parent_and_flags.size() + 8192;
            files_.parent_and_flags.reserve(next_cap);
            if (!files_.parent_dir_hi.empty()) files_.parent_dir_hi.reserve(next_cap);
            files_.exts.ext_id8.reserve(next_cap);
            files_.sizes.size16.reserve(next_cap);
            files_.mtime32.reserve(next_cap);
            if (keep_file_frn) files_.frn32.reserve(next_cap);
        }
        files_.delta_name_off.push_back(files_.delta_names.append(name));
        files_.delta_name_len.push_back(static_cast<u16>(name.size()));
        if (const u32 mask = compute_pinyin_char_mask(name); mask != 0) {
            files_.pinyin.set_dynamic(idx, mask);
        }
        files_.parent_and_flags.push_back(pack_file_pf(pdir, true, attrs));
        if (!files_.parent_dir_hi.empty() || (pdir != kInvalidId && pdir >= kFileParentInvalid24)) [[unlikely]] {
            if (files_.parent_dir_hi.empty()) files_.parent_dir_hi.assign(idx, 0);
            files_.parent_dir_hi.push_back((pdir == kInvalidId) ? 0xFFu : static_cast<u8>(pdir >> 24));
        }
        files_.exts.push_delta(idx, exts_.intern(extract_ext(name)));
        files_.sizes.push_delta(idx, fsz);
        const u32 mt32 = pack_filetime32(mt);
        files_.mtime32.push_back(mt32);
        if (mt32 == kCompactOverflow32) files_.mtime_overflow[idx] = mt;
        files_.ctime.push_delta(idx, ct);
        if (keep_file_frn) {
            if (frn < kCompactOverflow32) files_.frn32.push_back(static_cast<u32>(frn));
            else { files_.frn32.push_back(kCompactOverflow32); files_.frn_overflow[idx] = frn; }
        }
        live_files_.fetch_add(1, std::memory_order_relaxed);
        return idx;
    };

    for (size_t eidx = 0; eidx < batch.size(); ++eidx) {
        const auto& ev = batch[eidx];
        if (ev.is_rel_path) {
            if (ev.kind == FsChangeKind::Delete) {
                const EntryRef ref = find_entry_by_rel_path(ev.volume_id, ev.name);
                if (ref.is_valid()) {
                    if (ref.is_dir() && dirs_.is_alive(ref.index())) {
                        dirs_.mark_dead(ref.index());
                        live_dirs_.fetch_sub(1, std::memory_order_relaxed);
                        ++applied;
                    } else if (!ref.is_dir() && files_.is_alive(ref.index())) {
                        files_.mark_dead(ref.index());
                        live_files_.fetch_sub(1, std::memory_order_relaxed);
                        ++applied;
                    }
                }
            } else if (ev.kind == FsChangeKind::Modify) {
                if (!prefetched[eidx].valid) continue;
                const EntryRef ref = find_entry_by_rel_path(ev.volume_id, ev.name);
                if (ref.is_valid() && !ref.is_dir() && files_.is_alive(ref.index())) {
                    const u32 i = ref.index();
                    const auto& fad = prefetched[eidx].fad;
                    const u64 fsz = (static_cast<u64>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
                    const u64 mt  = (static_cast<u64>(fad.ftLastWriteTime.dwHighDateTime) << 32) | fad.ftLastWriteTime.dwLowDateTime;
                    files_.sizes.update_live(i, fsz);
                    const u32 mt32 = pack_filetime32(mt);
                    files_.mtime32[i] = mt32;
                    if (mt32 == kCompactOverflow32) files_.mtime_overflow[i] = mt;
                    else files_.mtime_overflow.erase(i);
                    ++applied;
                }
            } else if (ev.kind == FsChangeKind::Create || ev.kind == FsChangeKind::Rename) {
                if (ev.kind == FsChangeKind::Rename && !ev.old_path.empty()) {
                    const EntryRef old_ref = find_entry_by_rel_path(ev.volume_id, ev.old_path);
                    if (old_ref.is_valid()) {
                        if (old_ref.is_dir() && dirs_.is_alive(old_ref.index())) {
                            dirs_.mark_dead(old_ref.index());
                            live_dirs_.fetch_sub(1, std::memory_order_relaxed);
                        } else if (!old_ref.is_dir() && files_.is_alive(old_ref.index())) {
                            files_.mark_dead(old_ref.index());
                            live_files_.fetch_sub(1, std::memory_order_relaxed);
                        }
                    }
                }
                if (!prefetched[eidx].valid || ev.volume_id >= volumes_.size()) continue;
                // Avoid duplicate create if entry already exists
                if (find_entry_by_rel_path(ev.volume_id, ev.name).is_valid()) continue;

                const size_t sep = ev.name.rfind('\\');
                const std::string_view dir_part  = (sep == std::string_view::npos) ? std::string_view{} : std::string_view(ev.name).substr(0, sep);
                const std::string_view name_part = (sep == std::string_view::npos) ? std::string_view(ev.name) : std::string_view(ev.name).substr(sep + 1);
                const u32 pdir = find_dir_by_rel_path(ev.volume_id, dir_part);
                if (pdir == kInvalidId || name_part.empty()) continue;

                const auto& fad = prefetched[eidx].fad;
                const bool is_dir = (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                const u64 fsz = is_dir ? 0 : ((static_cast<u64>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow);
                const u64 mt  = (static_cast<u64>(fad.ftLastWriteTime.dwHighDateTime) << 32) | fad.ftLastWriteTime.dwLowDateTime;
                const u64 ct  = (static_cast<u64>(fad.ftCreationTime.dwHighDateTime) << 32) | fad.ftCreationTime.dwLowDateTime;

                if (is_dir) {
                    append_dir_delta(name_part, pdir, mt, ct, fad.dwFileAttributes, ev.volume_id, 0);
                } else {
                    append_file_delta(name_part, pdir, fsz, mt, ct, fad.dwFileAttributes, ev.volume_id, 0);
                }
                ++applied;
            }
            continue;
        }

        // NTFS USN FRN-based O(1) update
        if (ev.volume_id >= frn_index_.size()) continue;
        auto& vfrn = frn_index_[ev.volume_id];

        if (ev.kind == FsChangeKind::Delete) {
            const u32 raw = vfrn.find(ev.frn);
            if (raw != kInvalidId) {
                const EntryRef ref{ raw };
                if (ref.is_dir() && ref.index() < dirs_.size() && dirs_.is_alive(ref.index())) {
                    dirs_.mark_dead(ref.index());
                    live_dirs_.fetch_sub(1, std::memory_order_relaxed);
                    ++applied;
                } else if (!ref.is_dir() && ref.index() < files_.size() && files_.is_alive(ref.index())) {
                    files_.mark_dead(ref.index());
                    live_files_.fetch_sub(1, std::memory_order_relaxed);
                    ++applied;
                }
                vfrn.erase(ev.frn);
            }
            continue;
        }

        u32 pdir = kInvalidId;
        const u32 praw = vfrn.find(ev.parent_frn);
        if (praw != kInvalidId) {
            const EntryRef pref{ praw };
            if (pref.is_dir()) pdir = pref.index();
        }
        if (pdir == kInvalidId) continue;

        const u32 raw = vfrn.find(ev.frn);
        if (raw != kInvalidId) {
            const EntryRef ref{ raw };
            if (ev.kind == FsChangeKind::Rename) {
                if (ref.is_dir()) {
                    const u32 i = ref.index();
                    const u32 off = dirs_.delta_names.append(ev.name);
                    const u16 len = static_cast<u16>(ev.name.size());
                    if (i < dirs_.base_count()) {
                        dirs_.renamed_base[i] = { off, len };
                    } else {
                        const u32 di = i - dirs_.base_count();
                        dirs_.delta_name_off[di] = off;
                        dirs_.delta_name_len[di] = len;
                    }
                    dirs_.parent_dir[i] = pdir;
                    dirs_.pinyin.set_dynamic(i, compute_pinyin_char_mask(ev.name));
                } else {
                    const u32 i = ref.index();
                    const u32 off = files_.delta_names.append(ev.name);
                    const u16 len = static_cast<u16>(ev.name.size());
                    if (i < files_.base_count()) {
                        auto it = files_.renamed_base.find(i);
                        const u16 orig_ext = (it != files_.renamed_base.end()) ? it->second.orig_ext_id : files_.get_ext_id(i);
                        files_.renamed_base[i] = FileTable::RenamedBaseEntry{ off, len, orig_ext };
                    } else {
                        const u32 di = i - files_.base_count();
                        files_.delta_name_off[di] = off;
                        files_.delta_name_len[di] = len;
                    }
                    files_.set_parent_dir(i, pdir);
                    files_.exts.update_live(i, exts_.intern(extract_ext(ev.name)));
                    files_.pinyin.set_dynamic(i, compute_pinyin_char_mask(ev.name));
                }
                ++applied;
            } else if (ev.kind == FsChangeKind::Modify && !ref.is_dir()) {
                const u32 i = ref.index();
                u64 mt = ev.date_modified;
                if (prefetched[eidx].valid) {
                    const auto& fad = prefetched[eidx].fad;
                    const u64 fsz = (static_cast<u64>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
                    mt = (static_cast<u64>(fad.ftLastWriteTime.dwHighDateTime) << 32) | fad.ftLastWriteTime.dwLowDateTime;
                    files_.sizes.update_live(i, fsz);
                }
                const u32 mt32 = pack_filetime32(mt);
                files_.mtime32[i] = mt32;
                if (mt32 == kCompactOverflow32) files_.mtime_overflow[i] = mt;
                else files_.mtime_overflow.erase(i);
                ++applied;
            }
        } else if (ev.kind == FsChangeKind::Create || ev.kind == FsChangeKind::Rename) {
            if (ev.is_dir) {
                const u32 i = append_dir_delta(ev.name, pdir, ev.date_modified, ev.date_modified, ev.attrs, ev.volume_id, ev.frn);
                vfrn.set(ev.frn, EntryRef::make_dir(i).raw);
                ++applied;
            } else {
                const u32 i = append_file_delta(ev.name, pdir, ev.file_size, ev.date_modified, ev.date_modified, ev.attrs, ev.volume_id, ev.frn);
                vfrn.set(ev.frn, EntryRef::make_file(i).raw);
                ++applied;
            }
        }
    }

    if (applied > 0) {
        mutation_epoch_.fetch_add(1, std::memory_order_release);
    }
    return applied;
}

bool FileDatabase::update_entry_name(EntryRef ref, std::string_view new_name) {
    if (!ref.is_valid() || new_name.empty()) return false;
    std::unique_lock<std::shared_mutex> lk(mtx_);
    if (ref.is_dir()) {
        const u32 i = ref.index();
        if (i >= dirs_.size()) return false;
        const u32 off = dirs_.delta_names.append(new_name);
        const u16 len = static_cast<u16>(new_name.size());
        if (i < dirs_.base_count()) {
            dirs_.renamed_base[i] = { off, len };
        } else {
            const u32 di = i - dirs_.base_count();
            dirs_.delta_name_off[di] = off;
            dirs_.delta_name_len[di] = len;
        }
        dirs_.pinyin.set_dynamic(i, compute_pinyin_char_mask(new_name));
    } else {
        const u32 i = ref.index();
        if (i >= files_.size()) return false;
        const u32 off = files_.delta_names.append(new_name);
        const u16 len = static_cast<u16>(new_name.size());
        if (i < files_.base_count()) {
            auto it = files_.renamed_base.find(i);
            const u16 orig_ext = (it != files_.renamed_base.end()) ? it->second.orig_ext_id : files_.get_ext_id(i);
            files_.renamed_base[i] = FileTable::RenamedBaseEntry{ off, len, orig_ext };
        } else {
            const u32 di = i - files_.base_count();
            files_.delta_name_off[di] = off;
            files_.delta_name_len[di] = len;
        }
        files_.exts.update_live(i, exts_.intern(extract_ext(new_name)));
        files_.pinyin.set_dynamic(i, compute_pinyin_char_mask(new_name));
    }
    mutation_epoch_.fetch_add(1, std::memory_order_release);
    return true;
}

bool FileDatabase::mark_entry_deleted(EntryRef ref) {
    if (!ref.is_valid()) return false;
    std::unique_lock<std::shared_mutex> lk(mtx_);
    if (ref.is_dir()) {
        const u32 i = ref.index();
        if (i >= dirs_.size() || !dirs_.is_alive(i)) return false;
        dirs_.mark_dead(i);
        live_dirs_.fetch_sub(1, std::memory_order_relaxed);
    } else {
        const u32 i = ref.index();
        if (i >= files_.size() || !files_.is_alive(i)) return false;
        files_.mark_dead(i);
        live_files_.fetch_sub(1, std::memory_order_relaxed);
    }
    mutation_epoch_.fetch_add(1, std::memory_order_release);
    return true;
}

void FileDatabase::get_dir_path(u32 dir_id, std::string& out) const {
    out.clear();
    if (dir_id == kInvalidId || dir_id >= dirs_.size()) return;

    u32 chain[128];
    u32 depth = 0;
    u32 cur = dir_id;
    while (cur != kInvalidId && cur < dirs_.size() && depth < 128) {
        chain[depth++] = cur;
        cur = dirs_.parent_dir[cur];
    }

    char seg_buf[1024];
    for (u32 i = depth; i-- > 0;) {
        const std::string_view seg = dirs_.get_name_buf(chain[i], seg_buf, sizeof(seg_buf));
        out.append(seg.data(), seg.size());
        if (i > 0) out.push_back('\\');
    }
}

void FileDatabase::get_entry_parent_path(EntryRef ref, std::string& out) const {
    if (!ref.is_valid()) { out.clear(); return; }
    const u32 pdir = ref.is_dir() ? dirs_.parent_dir[ref.index()] : files_.get_parent_dir(ref.index());
    if (pdir == kInvalidId) {
        out.clear();
        return;
    }
    get_dir_path(pdir, out);
}

void FileDatabase::get_entry_full_path(EntryRef ref, std::string& out) const {
    if (!ref.is_valid()) { out.clear(); return; }
    if (ref.is_dir()) {
        get_dir_path(ref.index(), out);
        return;
    }
    get_dir_path(files_.get_parent_dir(ref.index()), out);
    if (!out.empty() && out.back() != '\\') out.push_back('\\');
    char name_buf[1024];
    const std::string_view nm = files_.get_name_buf(ref.index(), name_buf, sizeof(name_buf), exts_);
    out.append(nm.data(), nm.size());
}

u32 FileDatabase::get_dir_depth(u32 dir_id) const noexcept {
    u32 d = 0;
    u32 cur = dir_id;
    while (cur != kInvalidId && cur < dirs_.size() && d < 128) {
        cur = dirs_.parent_dir[cur];
        if (cur != kInvalidId) ++d;
    }
    return d;
}

std::string_view FileDatabase::get_name_buf(EntryRef ref, char* buf, size_t cap) const noexcept {
    return ref.is_dir() ? dirs_.get_name_buf(ref.index(), buf, cap)
                        : files_.get_name_buf(ref.index(), buf, cap, exts_);
}

void FileDatabase::get_name(EntryRef ref, std::string& out) const {
    if (ref.is_dir()) dirs_.get_name(ref.index(), out);
    else files_.get_name(ref.index(), out, exts_);
}

std::string FileDatabase::get_name_str(EntryRef ref) const {
    std::string s;
    get_name(ref, s);
    return s;
}

u32 FileDatabase::get_pinyin_mask(EntryRef ref) const noexcept {
    return ref.is_dir() ? dirs_.pinyin_mask(ref.index()) : files_.pinyin_mask(ref.index());
}

u32 FileDatabase::get_parent_dir(EntryRef ref) const noexcept {
    return ref.is_dir() ? dirs_.parent_dir[ref.index()] : files_.get_parent_dir(ref.index());
}

u64 FileDatabase::get_size(EntryRef ref) const noexcept {
    return ref.is_dir() ? 0ULL : files_.get_size(ref.index());
}

u64 FileDatabase::get_mtime(EntryRef ref) const noexcept {
    return ref.is_dir() ? dirs_.get_mtime(ref.index()) : files_.get_mtime(ref.index());
}

u64 FileDatabase::get_ctime(EntryRef ref) const noexcept {
    return ref.is_dir() ? dirs_.get_ctime(ref.index()) : files_.get_ctime(ref.index());
}

u32 FileDatabase::get_attrs(EntryRef ref) const noexcept {
    return ref.is_dir() ? dirs_.attrs(ref.index()) : files_.attrs(ref.index());
}

u64 FileDatabase::get_frn(EntryRef ref) const noexcept {
    return ref.is_dir() ? dirs_.get_frn(ref.index()) : files_.get_frn(ref.index());
}

u16 FileDatabase::get_ext_id(EntryRef ref) const noexcept {
    return ref.is_dir() ? kNoExtId : files_.get_ext_id(ref.index());
}

std::string_view FileDatabase::get_ext_name(EntryRef ref) const noexcept {
    return ref.is_dir() ? std::string_view{} : exts_.name(files_.get_ext_id(ref.index()));
}

bool FileDatabase::is_alive(EntryRef ref) const noexcept {
    if (!ref.is_valid()) return false;
    return ref.is_dir()
        ? (ref.index() < dirs_.size() && dirs_.is_alive(ref.index()))
        : (ref.index() < files_.size() && files_.is_alive(ref.index()));
}

size_t FileDatabase::estimated_memory_bytes() const noexcept {
    size_t bytes = dirs_.memory_bytes() + files_.memory_bytes();
    for (const auto& vf : frn_index_) bytes += vf.memory_bytes();
    return bytes;
}

} // namespace hs

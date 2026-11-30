#include "index/file_database.h"
#include "core/pinyin.h"
#include "core/utf8.h"
#include "core/thread_pool.h"

#include <windows.h>
#include <algorithm>
#include <numeric>
#include <cstring>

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

// --- DirTable & FileTable Page Index ---

void DirTable::clear() {
    names.clear();
    pinyin.clear();
    name_off.clear();
    name_len.clear();
    pinyin_off.clear();
    pinyin_len.clear();
    parent_dir.clear();
    date_modified.clear();
    date_created.clear();
    attrs_vol.clear();
    frn.clear();
    alive.clear();
    arena_page_to_entry.clear();
}

void DirTable::rebuild_page_index() {
    const size_t pages = (names.size_bytes() >> FileDatabase::kArenaPageShift) + 2;
    arena_page_to_entry.assign(pages, size());
    const u32 n = size();
    for (u32 i = 0; i < n; ++i) {
        const u32 p0 = name_off[i] >> FileDatabase::kArenaPageShift;
        const u32 p1 = (name_off[i] + name_len[i]) >> FileDatabase::kArenaPageShift;
        for (u32 p = p0; p <= p1 && p < pages; ++p) {
            if (arena_page_to_entry[p] == n) arena_page_to_entry[p] = i;
        }
    }
    // Backfill any empty pages with next valid index
    u32 cur = n;
    for (size_t p = pages; p-- > 0;) {
        if (arena_page_to_entry[p] == n) arena_page_to_entry[p] = cur;
        else cur = arena_page_to_entry[p];
    }
}

u32 DirTable::find_entry_by_arena_offset(u32 byte_off) const noexcept {
    const u32 n = size();
    if (n == 0 || arena_page_to_entry.empty()) return kInvalidId;
    const u32 page = byte_off >> FileDatabase::kArenaPageShift;
    u32 idx = (page < arena_page_to_entry.size()) ? arena_page_to_entry[page] : 0;
    while (idx < n && name_off[idx] + name_len[idx] < byte_off) {
        ++idx;
    }
    if (idx < n && byte_off >= name_off[idx] && byte_off < name_off[idx] + name_len[idx]) {
        return idx;
    }
    return kInvalidId;
}

void FileTable::clear() {
    names.clear();
    pinyin.clear();
    name_off.clear();
    name_len.clear();
    pinyin_off.clear();
    pinyin_len.clear();
    parent_dir.clear();
    ext_id.clear();
    file_size.clear();
    date_modified.clear();
    date_created.clear();
    attrs_vol.clear();
    frn.clear();
    alive.clear();
    arena_page_to_entry.clear();
    sort_by_size.clear();
    sort_by_mtime.clear();
}

void FileTable::rebuild_page_index() {
    const size_t pages = (names.size_bytes() >> FileDatabase::kArenaPageShift) + 2;
    arena_page_to_entry.assign(pages, size());
    const u32 n = size();
    for (u32 i = 0; i < n; ++i) {
        const u32 p0 = name_off[i] >> FileDatabase::kArenaPageShift;
        const u32 p1 = (name_off[i] + name_len[i]) >> FileDatabase::kArenaPageShift;
        for (u32 p = p0; p <= p1 && p < pages; ++p) {
            if (arena_page_to_entry[p] == n) arena_page_to_entry[p] = i;
        }
    }
    u32 cur = n;
    for (size_t p = pages; p-- > 0;) {
        if (arena_page_to_entry[p] == n) arena_page_to_entry[p] = cur;
        else cur = arena_page_to_entry[p];
    }
}

u32 FileTable::find_entry_by_arena_offset(u32 byte_off) const noexcept {
    const u32 n = size();
    if (n == 0 || arena_page_to_entry.empty()) return kInvalidId;
    const u32 page = byte_off >> FileDatabase::kArenaPageShift;
    u32 idx = (page < arena_page_to_entry.size()) ? arena_page_to_entry[page] : 0;
    while (idx < n && name_off[idx] + name_len[idx] < byte_off) {
        ++idx;
    }
    if (idx < n && byte_off >= name_off[idx] && byte_off < name_off[idx] + name_len[idx]) {
        return idx;
    }
    return kInvalidId;
}

// --- FileDatabase ---

std::string_view FileDatabase::extract_ext(std::string_view filename) noexcept {
    const size_t dot = filename.rfind('.');
    if (dot == std::string_view::npos || dot == 0 || dot + 1 >= filename.size()) {
        return {};
    }
    return filename.substr(dot + 1);
}

void FileDatabase::build_from_scans(std::vector<RawScanResult>&& scans) {
    init_pinyin_table();

    DirTable    new_dirs;
    FileTable   new_files;
    ExtInterner new_exts;
    std::vector<VolumeInfo> new_vols;
    std::vector<u32> new_vol_roots;

    // Count totals for single-shot exact reservations
    size_t est_dirs = 0, est_files = 0, est_name_bytes = 0;
    for (const auto& sc : scans) {
        if (!sc.success) continue;
        est_name_bytes += sc.names.size_bytes();
        for (const auto& rr : sc.records) {
            if (rr.is_dir) ++est_dirs;
            else ++est_files;
        }
    }

    new_dirs.name_off.reserve(est_dirs + 16);
    new_dirs.name_len.reserve(est_dirs + 16);
    new_dirs.pinyin_off.reserve(est_dirs + 16);
    new_dirs.pinyin_len.reserve(est_dirs + 16);
    new_dirs.parent_dir.reserve(est_dirs + 16);
    new_dirs.date_modified.reserve(est_dirs + 16);
    new_dirs.date_created.reserve(est_dirs + 16);
    new_dirs.attrs_vol.reserve(est_dirs + 16);
    new_dirs.frn.reserve(est_dirs + 16);
    new_dirs.alive.reserve(est_dirs + 16);
    new_dirs.names.reserve(est_name_bytes / 8 + 65536);

    new_files.name_off.reserve(est_files + 16);
    new_files.name_len.reserve(est_files + 16);
    new_files.pinyin_off.reserve(est_files + 16);
    new_files.pinyin_len.reserve(est_files + 16);
    new_files.parent_dir.reserve(est_files + 16);
    new_files.ext_id.reserve(est_files + 16);
    new_files.file_size.reserve(est_files + 16);
    new_files.date_modified.reserve(est_files + 16);
    new_files.date_created.reserve(est_files + 16);
    new_files.attrs_vol.reserve(est_files + 16);
    new_files.frn.reserve(est_files + 16);
    new_files.alive.reserve(est_files + 16);
    new_files.names.reserve(est_name_bytes + 65536);

    // Temporary staging: map (vol_id, dir_frn) -> temporary dir index
    FlatU64Map dir_frn_to_idx(est_dirs + 64);
    std::vector<u64> temp_dir_parent_frn;
    temp_dir_parent_frn.reserve(est_dirs + 16);
    std::vector<u8> temp_dir_vol;
    temp_dir_vol.reserve(est_dirs + 16);

    std::vector<u64> temp_file_parent_frn;
    temp_file_parent_frn.reserve(est_files + 16);
    std::vector<u8> temp_file_vol;
    temp_file_vol.reserve(est_files + 16);

    // Pass 1: ingest directories and files
    u8 vol_idx = 0;
    for (auto& sc : scans) {
        if (!sc.success) continue;
        VolumeInfo v = sc.volume;
        v.volume_id = vol_idx;
        new_vols.push_back(v);
        new_vol_roots.push_back(kInvalidId);

        // Ensure root directory exists
        bool has_root = false;
        for (const auto& rr : sc.records) {
            if (rr.is_dir && rr.frn == sc.root_frn) {
                has_root = true;
                break;
            }
        }
        if (!has_root) {
            const u32 d_idx = new_dirs.size();
            const u32 off = new_dirs.names.append(v.root_path);
            new_dirs.name_off.push_back(off);
            new_dirs.name_len.push_back(static_cast<u16>(v.root_path.size()));
            new_dirs.pinyin_off.push_back(0);
            new_dirs.pinyin_len.push_back(0);
            new_dirs.parent_dir.push_back(kInvalidId);
            new_dirs.date_modified.push_back(0);
            new_dirs.date_created.push_back(0);
            new_dirs.attrs_vol.push_back(pack_attr_vol(FILE_ATTRIBUTE_DIRECTORY, vol_idx));
            new_dirs.frn.push_back(sc.root_frn);
            new_dirs.alive.push_back(1);
            temp_dir_parent_frn.push_back(sc.root_frn);
            temp_dir_vol.push_back(vol_idx);
            dir_frn_to_idx.insert_or_assign(make_frn_key(vol_idx, sc.root_frn), d_idx);
            new_vol_roots[vol_idx] = d_idx;
        }

        for (const auto& rr : sc.records) {
            const std::string_view nm = sc.names.get(rr.name_off, rr.name_len);
            if (nm.empty()) continue;

            if (rr.is_dir) {
                const u32 d_idx = new_dirs.size();
                const u32 off = new_dirs.names.append(nm);
                new_dirs.name_off.push_back(off);
                new_dirs.name_len.push_back(static_cast<u16>(nm.size()));
                new_dirs.pinyin_off.push_back(0);
                new_dirs.pinyin_len.push_back(0);
                new_dirs.parent_dir.push_back(kInvalidId);
                new_dirs.date_modified.push_back(rr.date_modified);
                new_dirs.date_created.push_back(rr.date_created);
                new_dirs.attrs_vol.push_back(pack_attr_vol(rr.attrs, vol_idx));
                new_dirs.frn.push_back(rr.frn);
                new_dirs.alive.push_back(1);
                temp_dir_parent_frn.push_back(rr.parent_frn);
                temp_dir_vol.push_back(vol_idx);
                dir_frn_to_idx.insert_or_assign(make_frn_key(vol_idx, rr.frn), d_idx);
                if (rr.frn == sc.root_frn) {
                    new_vol_roots[vol_idx] = d_idx;
                }
            } else {
                const u32 off = new_files.names.append(nm);
                new_files.name_off.push_back(off);
                new_files.name_len.push_back(static_cast<u16>(nm.size()));
                new_files.pinyin_off.push_back(0);
                new_files.pinyin_len.push_back(0);
                new_files.parent_dir.push_back(kInvalidId);
                new_files.ext_id.push_back(new_exts.intern(extract_ext(nm)));
                new_files.file_size.push_back(rr.file_size);
                new_files.date_modified.push_back(rr.date_modified);
                new_files.date_created.push_back(rr.date_created);
                new_files.attrs_vol.push_back(pack_attr_vol(rr.attrs, vol_idx));
                new_files.frn.push_back(rr.frn);
                new_files.alive.push_back(1);
                temp_file_parent_frn.push_back(rr.parent_frn);
                temp_file_vol.push_back(vol_idx);
            }
        }
        ++vol_idx;
    }

    // Pass 2: link parent_dir IDs and detect orphaned entries (unlinked MFT records whose ancestor was deleted)
    const u32 num_dirs = new_dirs.size();
    for (u32 i = 0; i < num_dirs; ++i) {
        const u8 vid = temp_dir_vol[i];
        if (i == new_vol_roots[vid]) {
            new_dirs.parent_dir[i] = kInvalidId;
            continue;
        }
        const u64 pkey = make_frn_key(vid, temp_dir_parent_frn[i]);
        if (const u32* pid = dir_frn_to_idx.find(pkey)) {
            if (*pid != i) new_dirs.parent_dir[i] = *pid;
        } else {
            // Orphaned directory (deleted parent in MFT) -> mark dead
            new_dirs.alive[i] = 0;
        }
    }

    // Verify every live dir reaches a volume root (breaks any orphan cycles)
    std::vector<u8> dir_valid(num_dirs, 0); // 0=unknown, 1=visiting, 2=valid, 3=orphan
    for (u32 i = 0; i < num_dirs; ++i) {
        if (!new_dirs.alive[i]) { dir_valid[i] = 3; continue; }
        if (dir_valid[i] != 0) continue;
        std::vector<u32> chain;
        u32 cur = i;
        u8 status = 3;
        while (cur != kInvalidId) {
            if (dir_valid[cur] == 2) { status = 2; break; }
            if (dir_valid[cur] == 3 || dir_valid[cur] == 1 || !new_dirs.alive[cur]) { status = 3; break; }
            dir_valid[cur] = 1;
            chain.push_back(cur);
            const u32 p = new_dirs.parent_dir[cur];
            if (p == kInvalidId) { status = 2; break; }
            cur = p;
        }
        for (u32 c : chain) {
            dir_valid[c] = status;
            if (status == 3) new_dirs.alive[c] = 0;
        }
    }

    const u32 num_files = new_files.size();
    for (u32 i = 0; i < num_files; ++i) {
        const u8 vid = temp_file_vol[i];
        const u64 pkey = make_frn_key(vid, temp_file_parent_frn[i]);
        if (const u32* pid = dir_frn_to_idx.find(pkey)) {
            if (dir_valid[*pid] == 2) {
                new_files.parent_dir[i] = *pid;
            } else {
                new_files.alive[i] = 0;
            }
        } else {
            new_files.alive[i] = 0;
        }
    }

    // Pass 3: Compact & Pre-Sort DirTable by Name (case-insensitive)
    std::vector<u32> dir_order;
    dir_order.reserve(num_dirs);
    for (u32 i = 0; i < num_dirs; ++i) {
        if (new_dirs.alive[i]) dir_order.push_back(i);
    }
    std::sort(dir_order.begin(), dir_order.end(), [&](u32 a, u32 b) {
        return compare_nocase_ascii(new_dirs.name_sv(a), new_dirs.name_sv(b)) < 0;
    });

    std::vector<u32> old_dir_to_new(num_dirs, kInvalidId);
    for (u32 ni = 0; ni < dir_order.size(); ++ni) {
        old_dir_to_new[dir_order[ni]] = ni;
    }

    DirTable sorted_dirs;
    const u32 final_dirs = static_cast<u32>(dir_order.size());
    sorted_dirs.names.reserve(new_dirs.names.size_bytes());
    sorted_dirs.name_off.resize(final_dirs);
    sorted_dirs.name_len.resize(final_dirs);
    sorted_dirs.pinyin_off.resize(final_dirs, 0);
    sorted_dirs.pinyin_len.resize(final_dirs, 0);
    sorted_dirs.parent_dir.resize(final_dirs);
    sorted_dirs.date_modified.resize(final_dirs);
    sorted_dirs.date_created.resize(final_dirs);
    sorted_dirs.attrs_vol.resize(final_dirs);
    sorted_dirs.frn.resize(final_dirs);
    sorted_dirs.alive.assign(final_dirs, 1);

    for (u32 ni = 0; ni < final_dirs; ++ni) {
        const u32 oi = dir_order[ni];
        const std::string_view nm = new_dirs.name_sv(oi);
        sorted_dirs.name_off[ni] = sorted_dirs.names.append(nm);
        sorted_dirs.name_len[ni] = static_cast<u16>(nm.size());
        if (contains_cjk_utf8(nm)) {
            const std::string py = extract_pinyin_initials(nm);
            sorted_dirs.pinyin_off[ni] = sorted_dirs.pinyin.append(py);
            sorted_dirs.pinyin_len[ni] = static_cast<u16>(py.size());
        }
        const u32 old_p = new_dirs.parent_dir[oi];
        sorted_dirs.parent_dir[ni]    = (old_p == kInvalidId) ? kInvalidId : old_dir_to_new[old_p];
        sorted_dirs.date_modified[ni] = new_dirs.date_modified[oi];
        sorted_dirs.date_created[ni]  = new_dirs.date_created[oi];
        sorted_dirs.attrs_vol[ni]     = new_dirs.attrs_vol[oi];
        sorted_dirs.frn[ni]           = new_dirs.frn[oi];
    }
    for (auto& root_id : new_vol_roots) {
        if (root_id != kInvalidId && root_id < num_dirs) root_id = old_dir_to_new[root_id];
    }
    sorted_dirs.rebuild_page_index();

    // Pass 4: Compact & Pre-Sort FileTable by Name (case-insensitive)
    std::vector<u32> file_order;
    file_order.reserve(num_files);
    for (u32 i = 0; i < num_files; ++i) {
        if (new_files.alive[i]) file_order.push_back(i);
    }
    std::sort(file_order.begin(), file_order.end(), [&](u32 a, u32 b) {
        return compare_nocase_ascii(new_files.name_sv(a), new_files.name_sv(b)) < 0;
    });

    FileTable sorted_files;
    const u32 final_files = static_cast<u32>(file_order.size());
    sorted_files.names.reserve(new_files.names.size_bytes());
    sorted_files.name_off.resize(final_files);
    sorted_files.name_len.resize(final_files);
    sorted_files.pinyin_off.resize(final_files, 0);
    sorted_files.pinyin_len.resize(final_files, 0);
    sorted_files.parent_dir.resize(final_files);
    sorted_files.ext_id.resize(final_files);
    sorted_files.file_size.resize(final_files);
    sorted_files.date_modified.resize(final_files);
    sorted_files.date_created.resize(final_files);
    sorted_files.attrs_vol.resize(final_files);
    sorted_files.frn.resize(final_files);
    sorted_files.alive.assign(final_files, 1);

    for (u32 ni = 0; ni < final_files; ++ni) {
        const u32 oi = file_order[ni];
        const std::string_view nm = new_files.name_sv(oi);
        sorted_files.name_off[ni] = sorted_files.names.append(nm);
        sorted_files.name_len[ni] = static_cast<u16>(nm.size());
        if (contains_cjk_utf8(nm)) {
            const std::string py = extract_pinyin_initials(nm);
            sorted_files.pinyin_off[ni] = sorted_files.pinyin.append(py);
            sorted_files.pinyin_len[ni] = static_cast<u16>(py.size());
        }
        sorted_files.parent_dir[ni]    = old_dir_to_new[new_files.parent_dir[oi]];
        sorted_files.ext_id[ni]        = new_files.ext_id[oi];
        sorted_files.file_size[ni]     = new_files.file_size[oi];
        sorted_files.date_modified[ni] = new_files.date_modified[oi];
        sorted_files.date_created[ni]  = new_files.date_created[oi];
        sorted_files.attrs_vol[ni]     = new_files.attrs_vol[oi];
        sorted_files.frn[ni]           = new_files.frn[oi];
    }
    sorted_files.rebuild_page_index();

    // Commit atomically under exclusive lock
    {
        std::unique_lock<std::shared_mutex> lk(mtx_);
        volumes_      = std::move(new_vols);
        vol_root_dir_ = std::move(new_vol_roots);
        dirs_         = std::move(sorted_dirs);
        files_        = std::move(sorted_files);
        exts_         = std::move(new_exts);
        master_sorted_ = true;
        live_dirs_.store(final_dirs, std::memory_order_relaxed);
        live_files_.store(final_files, std::memory_order_relaxed);
        rebuild_frn_map();
        build_fast_sort_indices();
        mutation_epoch_.fetch_add(1, std::memory_order_release);
    }
}

namespace {

// Linear-time O(N) 8-bit LSD Radix Sort for uint64 keys -> uint32 permutation indices.
// Skips zero-entropy bytes automatically (e.g. upper bytes of file sizes & FILETIME timestamps!),
// making 1,000,000-entry Fast Sort ~5-8x faster than std::sort!
void radix_sort_u64_indices(const std::vector<u64>& keys, std::vector<u32>& out_indices) {
    const u32 n = static_cast<u32>(keys.size());
    out_indices.resize(n);
    std::iota(out_indices.begin(), out_indices.end(), 0u);
    if (n <= 1) return;

    std::vector<u32> tmp(n);
    u32 counts[8][256] = {};
    for (u32 i = 0; i < n; ++i) {
        const u64 k = keys[i];
        ++counts[0][(k >>  0) & 0xFFu];
        ++counts[1][(k >>  8) & 0xFFu];
        ++counts[2][(k >> 16) & 0xFFu];
        ++counts[3][(k >> 24) & 0xFFu];
        ++counts[4][(k >> 32) & 0xFFu];
        ++counts[5][(k >> 40) & 0xFFu];
        ++counts[6][(k >> 48) & 0xFFu];
        ++counts[7][(k >> 56) & 0xFFu];
    }

    std::vector<u32>* src = &out_indices;
    std::vector<u32>* dst = &tmp;
    for (int pass = 0; pass < 8; ++pass) {
        // Skip pass if all keys share the same byte at this shift!
        bool trivial = false;
        for (int b = 0; b < 256; ++b) {
            if (counts[pass][b] == n) { trivial = true; break; }
        }
        if (trivial) continue;

        u32 offsets[256];
        u32 sum = 0;
        for (int b = 0; b < 256; ++b) {
            offsets[b] = sum;
            sum += counts[pass][b];
        }

        const int shift = pass * 8;
        const u32* sdata = src->data();
        u32* ddata = dst->data();
        const u64* kdata = keys.data();
        for (u32 i = 0; i < n; ++i) {
            const u32 idx = sdata[i];
            const u8 bucket = static_cast<u8>((kdata[idx] >> shift) & 0xFFu);
            ddata[offsets[bucket]++] = idx;
        }
        std::swap(src, dst);
    }

    if (src != &out_indices) {
        out_indices.swap(*src);
    }
}

} // namespace

void FileDatabase::build_fast_sort_indices() {
    // Build sort_by_size and sort_by_mtime concurrently on 2 threads with O(N) Radix Sort!
    std::thread t_mtime([this]() {
        radix_sort_u64_indices(files_.date_modified, files_.sort_by_mtime);
    });
    radix_sort_u64_indices(files_.file_size, files_.sort_by_size);
    t_mtime.join();
}

void FileDatabase::rebuild_frn_map() {
    frn_map_.clear();
    frn_map_.reserve(static_cast<size_t>(dirs_.size()) + files_.size() + 1024);
    vol_root_dir_.assign(volumes_.size(), kInvalidId);
    for (u32 i = 0; i < dirs_.size(); ++i) {
        if (!dirs_.alive[i]) continue;
        const u8 vid = unpack_vol(dirs_.attrs_vol[i]);
        if (dirs_.parent_dir[i] == kInvalidId && vid < vol_root_dir_.size()) {
            vol_root_dir_[vid] = i;
        }
        frn_map_.insert_or_assign(make_frn_key(vid, dirs_.frn[i]), EntryRef::make_dir(i).raw);
    }
    for (u32 i = 0; i < files_.size(); ++i) {
        if (!files_.alive[i]) continue;
        const u8 vid = unpack_vol(files_.attrs_vol[i]);
        frn_map_.insert_or_assign(make_frn_key(vid, files_.frn[i]), EntryRef::make_file(i).raw);
    }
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

    // Root dir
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

    // Inject a few Chinese hero files for Pinyin benchmark/tests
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

u32 FileDatabase::find_dir_by_rel_path(u8 vol_id, std::string_view rel_dir) const {
    if (vol_id >= vol_root_dir_.size()) return kInvalidId;
    u32 cur = vol_root_dir_[vol_id];
    if (rel_dir.empty()) return cur;

    size_t pos = 0;
    while (pos < rel_dir.size()) {
        size_t sep = rel_dir.find('\\', pos);
        if (sep == std::string_view::npos) sep = rel_dir.size();
        const std::string_view seg = rel_dir.substr(pos, sep - pos);
        if (!seg.empty()) {
            u32 found = kInvalidId;
            for (u32 i = 0; i < dirs_.size(); ++i) {
                if (dirs_.alive[i] && dirs_.parent_dir[i] == cur &&
                    compare_nocase_ascii(dirs_.name_sv(i), seg) == 0) {
                    found = i;
                    break;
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
    if (pdir == kInvalidId) return EntryRef{};

    for (u32 i = 0; i < files_.size(); ++i) {
        if (files_.alive[i] && files_.parent_dir[i] == pdir &&
            compare_nocase_ascii(files_.name_sv(i), name_part) == 0) {
            return EntryRef::make_file(i);
        }
    }
    for (u32 i = 0; i < dirs_.size(); ++i) {
        if (dirs_.alive[i] && dirs_.parent_dir[i] == pdir &&
            compare_nocase_ascii(dirs_.name_sv(i), name_part) == 0) {
            return EntryRef::make_dir(i);
        }
    }
    return EntryRef{};
}

u32 FileDatabase::apply_changes(const std::vector<FsChangeEvent>& batch, u8 vol_id, i64 latest_usn) {
    if (batch.empty()) return 0;
    std::unique_lock<std::shared_mutex> lk(mtx_);

    if (vol_id < volumes_.size() && latest_usn > 0) {
        volumes_[vol_id].next_usn = latest_usn;
    }

    u32 applied = 0;
    bool appended_dir = false;
    bool appended_file = false;

    for (const auto& ev : batch) {
        if (ev.is_rel_path) {
            // ReadDirectoryChangesW path-based event
            if (ev.kind == FsChangeKind::Delete) {
                const EntryRef ref = find_entry_by_rel_path(ev.volume_id, ev.name);
                if (ref.is_valid()) {
                    if (ref.is_dir()) {
                        dirs_.alive[ref.index()] = 0;
                        live_dirs_.fetch_sub(1, std::memory_order_relaxed);
                    } else {
                        files_.alive[ref.index()] = 0;
                        live_files_.fetch_sub(1, std::memory_order_relaxed);
                    }
                    ++applied;
                }
            } else if (ev.kind == FsChangeKind::Create || ev.kind == FsChangeKind::Rename) {
                if (ev.kind == FsChangeKind::Rename && !ev.old_path.empty()) {
                    const EntryRef old_ref = find_entry_by_rel_path(ev.volume_id, ev.old_path);
                    if (old_ref.is_valid()) {
                        if (old_ref.is_dir()) {
                            dirs_.alive[old_ref.index()] = 0;
                            live_dirs_.fetch_sub(1, std::memory_order_relaxed);
                        } else {
                            files_.alive[old_ref.index()] = 0;
                            live_files_.fetch_sub(1, std::memory_order_relaxed);
                        }
                    }
                }
                if (ev.volume_id >= volumes_.size()) continue;
                const std::string full = volumes_[ev.volume_id].root_path + "\\" + ev.name;
                WIN32_FILE_ATTRIBUTE_DATA fad{};
                if (!GetFileAttributesExW(utf8_to_utf16(full).c_str(), GetFileExInfoStandard, &fad)) {
                    continue;
                }
                const size_t sep = ev.name.rfind('\\');
                const std::string_view dir_part = (sep == std::string_view::npos) ? std::string_view{} : std::string_view(ev.name).substr(0, sep);
                const std::string_view name_part = (sep == std::string_view::npos) ? std::string_view(ev.name) : std::string_view(ev.name).substr(sep + 1);
                const u32 pdir = find_dir_by_rel_path(ev.volume_id, dir_part);
                if (pdir == kInvalidId || name_part.empty()) continue;

                const bool is_dir = (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                const u64 fsz = is_dir ? 0 : ((static_cast<u64>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow);
                const u64 mt  = (static_cast<u64>(fad.ftLastWriteTime.dwHighDateTime) << 32) | fad.ftLastWriteTime.dwLowDateTime;
                const u64 ct  = (static_cast<u64>(fad.ftCreationTime.dwHighDateTime) << 32) | fad.ftCreationTime.dwLowDateTime;

                if (is_dir) {
                    const u32 idx = dirs_.size();
                    dirs_.name_off.push_back(dirs_.names.append(name_part));
                    dirs_.name_len.push_back(static_cast<u16>(name_part.size()));
                    if (contains_cjk_utf8(name_part)) {
                        const std::string py = extract_pinyin_initials(name_part);
                        dirs_.pinyin_off.push_back(dirs_.pinyin.append(py));
                        dirs_.pinyin_len.push_back(static_cast<u16>(py.size()));
                    } else {
                        dirs_.pinyin_off.push_back(0);
                        dirs_.pinyin_len.push_back(0);
                    }
                    dirs_.parent_dir.push_back(pdir);
                    dirs_.date_modified.push_back(mt);
                    dirs_.date_created.push_back(ct);
                    dirs_.attrs_vol.push_back(pack_attr_vol(fad.dwFileAttributes, ev.volume_id));
                    dirs_.frn.push_back(0);
                    dirs_.alive.push_back(1);
                    live_dirs_.fetch_add(1, std::memory_order_relaxed);
                    appended_dir = true;
                    (void)idx;
                } else {
                    files_.name_off.push_back(files_.names.append(name_part));
                    files_.name_len.push_back(static_cast<u16>(name_part.size()));
                    if (contains_cjk_utf8(name_part)) {
                        const std::string py = extract_pinyin_initials(name_part);
                        files_.pinyin_off.push_back(files_.pinyin.append(py));
                        files_.pinyin_len.push_back(static_cast<u16>(py.size()));
                    } else {
                        files_.pinyin_off.push_back(0);
                        files_.pinyin_len.push_back(0);
                    }
                    files_.parent_dir.push_back(pdir);
                    files_.ext_id.push_back(exts_.intern(extract_ext(name_part)));
                    files_.file_size.push_back(fsz);
                    files_.date_modified.push_back(mt);
                    files_.date_created.push_back(ct);
                    files_.attrs_vol.push_back(pack_attr_vol(fad.dwFileAttributes, ev.volume_id));
                    files_.frn.push_back(0);
                    files_.alive.push_back(1);
                    live_files_.fetch_add(1, std::memory_order_relaxed);
                    appended_file = true;
                }
                ++applied;
            }
            continue;
        }

        // NTFS USN FRN-based O(1) update
        const u64 key = make_frn_key(ev.volume_id, ev.frn);
        if (ev.kind == FsChangeKind::Delete) {
            if (const u32* raw_ptr = frn_map_.find(key)) {
                const EntryRef ref{ *raw_ptr };
                if (ref.is_dir() && ref.index() < dirs_.size() && dirs_.alive[ref.index()]) {
                    dirs_.alive[ref.index()] = 0;
                    live_dirs_.fetch_sub(1, std::memory_order_relaxed);
                    ++applied;
                } else if (!ref.is_dir() && ref.index() < files_.size() && files_.alive[ref.index()]) {
                    files_.alive[ref.index()] = 0;
                    live_files_.fetch_sub(1, std::memory_order_relaxed);
                    ++applied;
                }
                frn_map_.erase(key);
            }
            continue;
        }

        // Find parent dir ID
        u32 pdir = kInvalidId;
        const u64 pkey = make_frn_key(ev.volume_id, ev.parent_frn);
        if (const u32* pr = frn_map_.find(pkey)) {
            const EntryRef pref{ *pr };
            if (pref.is_dir()) pdir = pref.index();
        }
        if (pdir == kInvalidId) continue;

        if (const u32* raw_ptr = frn_map_.find(key)) {
            const EntryRef ref{ *raw_ptr };
            if (ev.kind == FsChangeKind::Rename) {
                if (ref.is_dir()) {
                    const u32 i = ref.index();
                    dirs_.name_off[i] = dirs_.names.append(ev.name);
                    dirs_.name_len[i] = static_cast<u16>(ev.name.size());
                    dirs_.parent_dir[i] = pdir;
                    if (contains_cjk_utf8(ev.name)) {
                        const std::string py = extract_pinyin_initials(ev.name);
                        dirs_.pinyin_off[i] = dirs_.pinyin.append(py);
                        dirs_.pinyin_len[i] = static_cast<u16>(py.size());
                    } else {
                        dirs_.pinyin_off[i] = 0;
                        dirs_.pinyin_len[i] = 0;
                    }
                    appended_dir = true;
                } else {
                    const u32 i = ref.index();
                    files_.name_off[i] = files_.names.append(ev.name);
                    files_.name_len[i] = static_cast<u16>(ev.name.size());
                    files_.parent_dir[i] = pdir;
                    files_.ext_id[i] = exts_.intern(extract_ext(ev.name));
                    if (contains_cjk_utf8(ev.name)) {
                        const std::string py = extract_pinyin_initials(ev.name);
                        files_.pinyin_off[i] = files_.pinyin.append(py);
                        files_.pinyin_len[i] = static_cast<u16>(py.size());
                    } else {
                        files_.pinyin_off[i] = 0;
                        files_.pinyin_len[i] = 0;
                    }
                    appended_file = true;
                }
                ++applied;
            } else if (ev.kind == FsChangeKind::Modify && !ref.is_dir()) {
                const u32 i = ref.index();
                files_.date_modified[i] = ev.date_modified;
                // Refresh exact size via GetFileAttributesExW
                std::string full;
                get_entry_full_path(ref, full);
                WIN32_FILE_ATTRIBUTE_DATA fad{};
                if (GetFileAttributesExW(utf8_to_utf16(full).c_str(), GetFileExInfoStandard, &fad)) {
                    files_.file_size[i] = (static_cast<u64>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
                    files_.date_modified[i] = (static_cast<u64>(fad.ftLastWriteTime.dwHighDateTime) << 32) |
                                              fad.ftLastWriteTime.dwLowDateTime;
                }
                ++applied;
            }
        } else if (ev.kind == FsChangeKind::Create || ev.kind == FsChangeKind::Rename) {
            if (ev.is_dir) {
                const u32 i = dirs_.size();
                dirs_.name_off.push_back(dirs_.names.append(ev.name));
                dirs_.name_len.push_back(static_cast<u16>(ev.name.size()));
                if (contains_cjk_utf8(ev.name)) {
                    const std::string py = extract_pinyin_initials(ev.name);
                    dirs_.pinyin_off.push_back(dirs_.pinyin.append(py));
                    dirs_.pinyin_len.push_back(static_cast<u16>(py.size()));
                } else {
                    dirs_.pinyin_off.push_back(0);
                    dirs_.pinyin_len.push_back(0);
                }
                dirs_.parent_dir.push_back(pdir);
                dirs_.date_modified.push_back(ev.date_modified);
                dirs_.date_created.push_back(ev.date_modified);
                dirs_.attrs_vol.push_back(pack_attr_vol(ev.attrs, ev.volume_id));
                dirs_.frn.push_back(ev.frn);
                dirs_.alive.push_back(1);
                frn_map_.insert_or_assign(key, EntryRef::make_dir(i).raw);
                live_dirs_.fetch_add(1, std::memory_order_relaxed);
                appended_dir = true;
                ++applied;
            } else {
                const u32 i = files_.size();
                files_.name_off.push_back(files_.names.append(ev.name));
                files_.name_len.push_back(static_cast<u16>(ev.name.size()));
                if (contains_cjk_utf8(ev.name)) {
                    const std::string py = extract_pinyin_initials(ev.name);
                    files_.pinyin_off.push_back(files_.pinyin.append(py));
                    files_.pinyin_len.push_back(static_cast<u16>(py.size()));
                } else {
                    files_.pinyin_off.push_back(0);
                    files_.pinyin_len.push_back(0);
                }
                files_.parent_dir.push_back(pdir);
                files_.ext_id.push_back(exts_.intern(extract_ext(ev.name)));
                files_.file_size.push_back(ev.file_size);
                files_.date_modified.push_back(ev.date_modified);
                files_.date_created.push_back(ev.date_modified);
                files_.attrs_vol.push_back(pack_attr_vol(ev.attrs, ev.volume_id));
                files_.frn.push_back(ev.frn);
                files_.alive.push_back(1);
                frn_map_.insert_or_assign(key, EntryRef::make_file(i).raw);
                live_files_.fetch_add(1, std::memory_order_relaxed);
                appended_file = true;
                ++applied;
            }
        }
    }

    if (appended_dir || appended_file) {
        master_sorted_ = false;
        if (appended_dir) dirs_.rebuild_page_index();
        if (appended_file) files_.rebuild_page_index();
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
        dirs_.name_off[i] = dirs_.names.append(new_name);
        dirs_.name_len[i] = static_cast<u16>(new_name.size());
        if (contains_cjk_utf8(new_name)) {
            const std::string py = extract_pinyin_initials(new_name);
            dirs_.pinyin_off[i] = dirs_.pinyin.append(py);
            dirs_.pinyin_len[i] = static_cast<u16>(py.size());
        } else {
            dirs_.pinyin_off[i] = 0;
            dirs_.pinyin_len[i] = 0;
        }
        dirs_.rebuild_page_index();
    } else {
        const u32 i = ref.index();
        if (i >= files_.size()) return false;
        files_.name_off[i] = files_.names.append(new_name);
        files_.name_len[i] = static_cast<u16>(new_name.size());
        files_.ext_id[i]   = exts_.intern(extract_ext(new_name));
        if (contains_cjk_utf8(new_name)) {
            const std::string py = extract_pinyin_initials(new_name);
            files_.pinyin_off[i] = files_.pinyin.append(py);
            files_.pinyin_len[i] = static_cast<u16>(py.size());
        } else {
            files_.pinyin_off[i] = 0;
            files_.pinyin_len[i] = 0;
        }
        files_.rebuild_page_index();
    }
    master_sorted_ = false;
    mutation_epoch_.fetch_add(1, std::memory_order_release);
    return true;
}

bool FileDatabase::mark_entry_deleted(EntryRef ref) {
    if (!ref.is_valid()) return false;
    std::unique_lock<std::shared_mutex> lk(mtx_);
    if (ref.is_dir()) {
        const u32 i = ref.index();
        if (i >= dirs_.size() || !dirs_.alive[i]) return false;
        dirs_.alive[i] = 0;
        live_dirs_.fetch_sub(1, std::memory_order_relaxed);
    } else {
        const u32 i = ref.index();
        if (i >= files_.size() || !files_.alive[i]) return false;
        files_.alive[i] = 0;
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

    size_t total = 0;
    for (u32 i = 0; i < depth; ++i) total += dirs_.name_len[chain[i]] + 1;
    out.reserve(total);

    for (u32 i = depth; i-- > 0;) {
        const std::string_view seg = dirs_.name_sv(chain[i]);
        out.append(seg.data(), seg.size());
        if (i > 0) out.push_back('\\');
    }
}

void FileDatabase::get_entry_parent_path(EntryRef ref, std::string& out) const {
    if (!ref.is_valid()) { out.clear(); return; }
    const u32 pdir = ref.is_dir() ? dirs_.parent_dir[ref.index()] : files_.parent_dir[ref.index()];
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
    get_dir_path(files_.parent_dir[ref.index()], out);
    if (!out.empty() && out.back() != '\\') out.push_back('\\');
    const std::string_view nm = files_.name_sv(ref.index());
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

std::string_view FileDatabase::get_name(EntryRef ref) const noexcept {
    return ref.is_dir() ? dirs_.name_sv(ref.index()) : files_.name_sv(ref.index());
}

std::string_view FileDatabase::get_pinyin(EntryRef ref) const noexcept {
    return ref.is_dir() ? dirs_.pinyin_sv(ref.index()) : files_.pinyin_sv(ref.index());
}

u32 FileDatabase::get_parent_dir(EntryRef ref) const noexcept {
    return ref.is_dir() ? dirs_.parent_dir[ref.index()] : files_.parent_dir[ref.index()];
}

u64 FileDatabase::get_size(EntryRef ref) const noexcept {
    return ref.is_dir() ? 0ULL : files_.file_size[ref.index()];
}

u64 FileDatabase::get_mtime(EntryRef ref) const noexcept {
    return ref.is_dir() ? dirs_.date_modified[ref.index()] : files_.date_modified[ref.index()];
}

u64 FileDatabase::get_ctime(EntryRef ref) const noexcept {
    return ref.is_dir() ? dirs_.date_created[ref.index()] : files_.date_created[ref.index()];
}

u32 FileDatabase::get_attrs(EntryRef ref) const noexcept {
    return unpack_attrs(ref.is_dir() ? dirs_.attrs_vol[ref.index()] : files_.attrs_vol[ref.index()]);
}

u64 FileDatabase::get_frn(EntryRef ref) const noexcept {
    return ref.is_dir() ? dirs_.frn[ref.index()] : files_.frn[ref.index()];
}

u16 FileDatabase::get_ext_id(EntryRef ref) const noexcept {
    return ref.is_dir() ? kNoExtId : files_.ext_id[ref.index()];
}

std::string_view FileDatabase::get_ext_name(EntryRef ref) const noexcept {
    return ref.is_dir() ? std::string_view{} : exts_.name(files_.ext_id[ref.index()]);
}

bool FileDatabase::is_alive(EntryRef ref) const noexcept {
    if (!ref.is_valid()) return false;
    return ref.is_dir()
        ? (ref.index() < dirs_.size() && dirs_.alive[ref.index()] != 0)
        : (ref.index() < files_.size() && files_.alive[ref.index()] != 0);
}

size_t FileDatabase::estimated_memory_bytes() const noexcept {
    size_t bytes = 0;
    bytes += dirs_.names.size_bytes() + dirs_.pinyin.size_bytes();
    bytes += static_cast<size_t>(dirs_.size()) * (4 + 2 + 4 + 2 + 4 + 8 + 8 + 4 + 8 + 1);
    bytes += dirs_.arena_page_to_entry.size() * sizeof(u32);
    bytes += files_.names.size_bytes() + files_.pinyin.size_bytes();
    bytes += static_cast<size_t>(files_.size()) * (4 + 2 + 4 + 2 + 4 + 2 + 8 + 8 + 8 + 4 + 8 + 1);
    bytes += files_.arena_page_to_entry.size() * sizeof(u32);
    bytes += (files_.sort_by_size.size() + files_.sort_by_mtime.size()) * sizeof(u32);
    bytes += frn_map_.memory_bytes();
    return bytes;
}

} // namespace hs

#pragma once

#include "core/types.h"
#include "core/arena.h"
#include "core/block_arena.h"
#include "core/flat_hash_map.h"
#include "ntfs/volume_utils.h"
#include "ntfs/usn_monitor.h"

#include <atomic>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace hs {

// Interned lowercase file extension table (u16 ID -> e.g. "cpp", "mp4").
// ID 0 always represents no extension.
class ExtInterner {
public:
    ExtInterner();
    void clear();

    u16 intern(std::string_view ext_lower_or_mixed);
    [[nodiscard]] u16 find(std::string_view ext_lower) const noexcept;
    [[nodiscard]] std::string_view name(u16 id) const noexcept;
    [[nodiscard]] u16 count() const noexcept { return static_cast<u16>(id_to_ext_.size()); }

    const std::vector<std::string>& all() const noexcept { return id_to_ext_; }
    void restore(std::vector<std::string> exts);

private:
    std::vector<std::string> id_to_ext_;
    std::unordered_map<std::string, u16> ext_to_id_;
};

// Compact Structure-of-Arrays (SoA) directory table (~10% of filesystem entries).
// Base entries [0, base_count) are permanently sorted by Name ASC in 16-entry front-coded blocks.
// Live creations append to the tiny delta tail [base_count, size); in-place renames go in renamed_base.
struct DirTable {
    BlockNameArena   base_names;
    StringArena      delta_names;
    std::vector<u32> delta_name_off;
    std::vector<u16> delta_name_len;
    std::unordered_map<u32, std::pair<u32, u16>> renamed_base; // base_idx -> (delta_off, len)

    PinyinIndex      pinyin;

    std::vector<u32> parent_dir;     // kInvalidId for volume roots
    std::vector<u32> mtime32;        // compact 1s FILETIME (0xFFFFFFFF -> mtime_overflow)
    std::vector<u32> ctime32;        // compact 1s FILETIME (0xFFFFFFFF -> ctime_overflow)
    std::vector<u16> flags;          // bit0=alive, bits1..7=vol_id, bits8..15=packed attrs
    std::vector<u32> frn32;          // optional (empty when no USN/MFT volumes); 0xFFFFFFFF -> frn_overflow

    std::unordered_map<u32, u64> mtime_overflow;
    std::unordered_map<u32, u64> ctime_overflow;
    std::unordered_map<u32, u64> frn_overflow;

    std::vector<u32> dead_base_ids;  // sorted list of dead indices < base_count()

    [[nodiscard]] u32 size() const noexcept { return static_cast<u32>(parent_dir.size()); }
    [[nodiscard]] u32 base_count() const noexcept { return base_names.entry_count(); }
    [[nodiscard]] u32 delta_count() const noexcept { return size() - base_count(); }
    [[nodiscard]] bool has_frn() const noexcept { return !frn32.empty(); }

    [[nodiscard]] inline bool is_alive(u32 i) const noexcept {
        return unpack_entry_alive(flags[i]);
    }
    [[nodiscard]] inline u8 vol_id(u32 i) const noexcept {
        return unpack_entry_vol(flags[i]);
    }
    [[nodiscard]] inline u32 attrs(u32 i) const noexcept {
        return unpack_entry_attrs(flags[i]);
    }
    [[nodiscard]] inline bool is_renamed_base(u32 i) const noexcept {
        return !renamed_base.empty() && renamed_base.find(i) != renamed_base.end();
    }

    [[nodiscard]] inline std::string_view get_name_buf(u32 i, char* buf, size_t cap) const noexcept {
        const u32 bc = base_count();
        if (i < bc) {
            if (!renamed_base.empty()) [[unlikely]] {
                auto it = renamed_base.find(i);
                if (it != renamed_base.end()) {
                    return delta_names.get(it->second.first, it->second.second);
                }
            }
            return base_names.get_entry_buf(i, buf, cap);
        }
        const u32 di = i - bc;
        return delta_names.get(delta_name_off[di], delta_name_len[di]);
    }

    inline void get_name(u32 i, std::string& out) const {
        const u32 bc = base_count();
        if (i < bc) {
            if (!renamed_base.empty()) [[unlikely]] {
                auto it = renamed_base.find(i);
                if (it != renamed_base.end()) {
                    const auto sv = delta_names.get(it->second.first, it->second.second);
                    out.assign(sv.data(), sv.size());
                    return;
                }
            }
            base_names.get_entry(i, out);
            return;
        }
        const u32 di = i - bc;
        const auto sv = delta_names.get(delta_name_off[di], delta_name_len[di]);
        out.assign(sv.data(), sv.size());
    }

    [[nodiscard]] inline u64 get_mtime(u32 i) const noexcept {
        const u32 v = mtime32[i];
        if (v != kCompactOverflow32) [[likely]] return unpack_filetime32(v);
        auto it = mtime_overflow.find(i);
        return it != mtime_overflow.end() ? it->second : 0ULL;
    }

    [[nodiscard]] inline u64 get_ctime(u32 i) const noexcept {
        const u32 v = ctime32[i];
        if (v != kCompactOverflow32) [[likely]] return unpack_filetime32(v);
        auto it = ctime_overflow.find(i);
        return it != ctime_overflow.end() ? it->second : 0ULL;
    }

    [[nodiscard]] inline u64 get_frn(u32 i) const noexcept {
        if (i >= frn32.size()) return 0ULL;
        const u32 v = frn32[i];
        if (v != kCompactOverflow32) [[likely]] return static_cast<u64>(v);
        auto it = frn_overflow.find(i);
        return it != frn_overflow.end() ? it->second : 0ULL;
    }

    [[nodiscard]] inline std::string_view pinyin_sv(u32 i) const noexcept {
        return pinyin.find(i);
    }

    void mark_dead(u32 i);
    void clear();
    void shrink_to_fit();
    [[nodiscard]] size_t memory_bytes() const noexcept;
};

// Compact Structure-of-Arrays (SoA) file table (~90% of filesystem entries).
// Achieves ~31 bytes/entry including compressed filenames, bloom filters, size, mtime, ctime, ext, attrs!
struct FileTable {
    BlockNameArena   base_names;
    StringArena      delta_names;
    std::vector<u32> delta_name_off;
    std::vector<u16> delta_name_len;
    std::unordered_map<u32, std::pair<u32, u16>> renamed_base; // base_idx -> (delta_off, len)

    PinyinIndex      pinyin;

    std::vector<u32> parent_dir;
    std::vector<u16> ext_id;
    std::vector<u32> size32;         // exact bytes if < 4GB-1; 0xFFFFFFFF -> size_overflow
    std::vector<u32> mtime32;        // compact 1s FILETIME
    std::vector<u32> ctime32;        // compact 1s FILETIME
    std::vector<u16> flags;          // bit0=alive, bits1..7=vol_id, bits8..15=packed attrs
    std::vector<u32> frn32;          // optional (empty when no USN/MFT volumes)

    std::unordered_map<u32, u64> size_overflow;
    std::unordered_map<u32, u64> mtime_overflow;
    std::unordered_map<u32, u64> ctime_overflow;
    std::unordered_map<u32, u64> frn_overflow;

    std::vector<u32> dead_base_ids;  // sorted list of dead indices < base_count()

    // Lazy Fast Sort permutation caches (0 MB until user sorts unfiltered results by Size or DateModified!)
    // Protected by FileDatabase::sort_cache_mtx_
    mutable std::vector<u32> sort_by_size;
    mutable std::vector<u32> sort_by_mtime;
    mutable u64              sort_size_epoch = 0;
    mutable u64              sort_mtime_epoch = 0;

    [[nodiscard]] u32 size() const noexcept { return static_cast<u32>(parent_dir.size()); }
    [[nodiscard]] u32 base_count() const noexcept { return base_names.entry_count(); }
    [[nodiscard]] u32 delta_count() const noexcept { return size() - base_count(); }
    [[nodiscard]] bool has_frn() const noexcept { return !frn32.empty(); }

    [[nodiscard]] inline bool is_alive(u32 i) const noexcept {
        return unpack_entry_alive(flags[i]);
    }
    [[nodiscard]] inline u8 vol_id(u32 i) const noexcept {
        return unpack_entry_vol(flags[i]);
    }
    [[nodiscard]] inline u32 attrs(u32 i) const noexcept {
        return unpack_entry_attrs(flags[i]);
    }
    [[nodiscard]] inline bool is_renamed_base(u32 i) const noexcept {
        return !renamed_base.empty() && renamed_base.find(i) != renamed_base.end();
    }

    [[nodiscard]] inline std::string_view get_name_buf(u32 i, char* buf, size_t cap) const noexcept {
        const u32 bc = base_count();
        if (i < bc) {
            if (!renamed_base.empty()) [[unlikely]] {
                auto it = renamed_base.find(i);
                if (it != renamed_base.end()) {
                    return delta_names.get(it->second.first, it->second.second);
                }
            }
            return base_names.get_entry_buf(i, buf, cap);
        }
        const u32 di = i - bc;
        return delta_names.get(delta_name_off[di], delta_name_len[di]);
    }

    inline void get_name(u32 i, std::string& out) const {
        const u32 bc = base_count();
        if (i < bc) {
            if (!renamed_base.empty()) [[unlikely]] {
                auto it = renamed_base.find(i);
                if (it != renamed_base.end()) {
                    const auto sv = delta_names.get(it->second.first, it->second.second);
                    out.assign(sv.data(), sv.size());
                    return;
                }
            }
            base_names.get_entry(i, out);
            return;
        }
        const u32 di = i - bc;
        const auto sv = delta_names.get(delta_name_off[di], delta_name_len[di]);
        out.assign(sv.data(), sv.size());
    }

    [[nodiscard]] inline u64 get_size(u32 i) const noexcept {
        const u32 v = size32[i];
        if (v != kCompactOverflow32) [[likely]] return static_cast<u64>(v);
        auto it = size_overflow.find(i);
        return it != size_overflow.end() ? it->second : 0ULL;
    }

    [[nodiscard]] inline u64 get_mtime(u32 i) const noexcept {
        const u32 v = mtime32[i];
        if (v != kCompactOverflow32) [[likely]] return unpack_filetime32(v);
        auto it = mtime_overflow.find(i);
        return it != mtime_overflow.end() ? it->second : 0ULL;
    }

    [[nodiscard]] inline u64 get_ctime(u32 i) const noexcept {
        const u32 v = ctime32[i];
        if (v != kCompactOverflow32) [[likely]] return unpack_filetime32(v);
        auto it = ctime_overflow.find(i);
        return it != ctime_overflow.end() ? it->second : 0ULL;
    }

    [[nodiscard]] inline u64 get_frn(u32 i) const noexcept {
        if (i >= frn32.size()) return 0ULL;
        const u32 v = frn32[i];
        if (v != kCompactOverflow32) [[likely]] return static_cast<u64>(v);
        auto it = frn_overflow.find(i);
        return it != frn_overflow.end() ? it->second : 0ULL;
    }

    [[nodiscard]] inline std::string_view pinyin_sv(u32 i) const noexcept {
        return pinyin.find(i);
    }

    void mark_dead(u32 i);
    void clear();
    void shrink_to_fit();
    void clear_sort_caches() const;
    [[nodiscard]] size_t memory_bytes() const noexcept;
};

// Compact per-volume FRN lookup table (4 B/entry direct array instead of 28 B/entry FlatU64Map!)
// Built LAZILY only when NTFS USN events actually arrive (0 MB in non-admin / CLI mode!).
struct VolumeFrnIndex {
    std::vector<u32> direct;   // direct[frn] = EntryRef.raw (or kInvalidId)
    FlatU64Map       overflow; // fallback for sparse / >direct.size() FRNs

    void clear() {
        std::vector<u32>().swap(direct);
        overflow.clear();
    }

    [[nodiscard]] u32 find(u64 frn) const noexcept {
        if (frn < direct.size()) {
            return direct[static_cast<size_t>(frn)];
        }
        if (const u32* p = overflow.find(frn)) return *p;
        return kInvalidId;
    }

    void set(u64 frn, u32 raw_ref) {
        if (frn < direct.size()) {
            direct[static_cast<size_t>(frn)] = raw_ref;
        } else {
            overflow.insert_or_assign(frn, raw_ref);
        }
    }

    void erase(u64 frn) noexcept {
        if (frn < direct.size()) {
            direct[static_cast<size_t>(frn)] = kInvalidId;
        } else {
            overflow.erase(frn);
        }
    }

    [[nodiscard]] size_t memory_bytes() const noexcept {
        return direct.capacity() * sizeof(u32) + overflow.memory_bytes();
    }
};

// Main cache-friendly, ultra-compact in-memory index database
class FileDatabase {
public:
    FileDatabase() = default;

    // Replaces entire database from one or more scanned volumes (parallel sort + 16-entry BlockNameArena)
    void build_from_scans(std::vector<RawScanResult>&& scans);

    // Populates database directly for synthetic benchmarks or tests
    void build_synthetic(u32 num_dirs, u32 num_files);

    // Applies batched real-time or offline USN / ReadDirectoryChangesW deltas with ZERO I/O under exclusive lock!
    u32 apply_changes(const std::vector<FsChangeEvent>& batch, u8 vol_id, i64 latest_usn);

    // Updates a single entry's filename after in-app F2 rename (immediate zero-wait feedback)
    bool update_entry_name(EntryRef ref, std::string_view new_name);

    // Marks an entry deleted after in-app Delete (immediate zero-wait feedback)
    bool mark_entry_deleted(EntryRef ref);

    // Compacts delta tail / renamed entries / dead entries back into a clean sorted base (called before save if dirty)
    bool needs_compaction() const noexcept;
    void compact();

    // Zero-allocation path reconstruction into caller buffer
    void get_dir_path(u32 dir_id, std::string& out) const;
    void get_entry_parent_path(EntryRef ref, std::string& out) const;
    void get_entry_full_path(EntryRef ref, std::string& out) const;
    [[nodiscard]] u32 get_dir_depth(u32 dir_id) const noexcept;

    // Metadata accessors (caller holds shared lock or accesses immutable snapshot)
    [[nodiscard]] std::string_view get_name_buf(EntryRef ref, char* buf, size_t cap) const noexcept;
    void get_name(EntryRef ref, std::string& out) const;
    [[nodiscard]] std::string get_name_str(EntryRef ref) const;
    [[nodiscard]] std::string_view get_pinyin(EntryRef ref) const noexcept;
    [[nodiscard]] u32 get_parent_dir(EntryRef ref) const noexcept;
    [[nodiscard]] u64 get_size(EntryRef ref) const noexcept;
    [[nodiscard]] u64 get_mtime(EntryRef ref) const noexcept;
    [[nodiscard]] u64 get_ctime(EntryRef ref) const noexcept;
    [[nodiscard]] u32 get_attrs(EntryRef ref) const noexcept;
    [[nodiscard]] u64 get_frn(EntryRef ref) const noexcept;
    [[nodiscard]] u16 get_ext_id(EntryRef ref) const noexcept;
    [[nodiscard]] std::string_view get_ext_name(EntryRef ref) const noexcept;
    [[nodiscard]] bool is_alive(EntryRef ref) const noexcept;

    [[nodiscard]] u32 live_dir_count() const noexcept { return live_dirs_.load(std::memory_order_relaxed); }
    [[nodiscard]] u32 live_file_count() const noexcept { return live_files_.load(std::memory_order_relaxed); }
    [[nodiscard]] u32 total_live_count() const noexcept { return live_dir_count() + live_file_count(); }
    [[nodiscard]] u64 mutation_epoch() const noexcept { return mutation_epoch_.load(std::memory_order_acquire); }
    [[nodiscard]] bool is_base_sorted() const noexcept { return base_sorted_; }
    [[nodiscard]] bool is_master_sorted() const noexcept {
        return base_sorted_ &&
               dirs_.delta_count() == 0 && dirs_.renamed_base.empty() &&
               files_.delta_count() == 0 && files_.renamed_base.empty();
    }

    [[nodiscard]] size_t estimated_memory_bytes() const noexcept;

    // Lazy Fast Sort builders (caller holds shared_lock on db.mutex(); thread-safe via sort_cache_mtx!)
    void ensure_sort_by_size() const;
    void ensure_sort_by_mtime() const;

    // Populates vol_root_dir_ (fast O(num_vols) or O(num_dirs) scan) and clears lazy FRN index
    void finalize_after_load(u32 live_dirs, u32 live_files, bool base_sorted);

    // Explicitly build/refresh per-volume compact FRN index (called lazily on first USN event)
    void ensure_frn_index_locked();

    std::shared_mutex& mutex() const noexcept { return mtx_; }
    const DirTable&  dirs() const noexcept { return dirs_; }
    const FileTable& files() const noexcept { return files_; }
    DirTable&        dirs_mut() noexcept { return dirs_; }
    FileTable&       files_mut() noexcept { return files_; }
    const ExtInterner& exts() const noexcept { return exts_; }
    ExtInterner&       exts_mut() noexcept { return exts_; }
    const std::vector<VolumeInfo>& volumes() const noexcept { return volumes_; }
    std::vector<VolumeInfo>&       volumes_mut() noexcept { return volumes_; }
    const std::vector<u32>& vol_root_dirs() const noexcept { return vol_root_dir_; }

    static inline u64 make_frn_key(u8 vol_id, u64 frn) noexcept {
        return (static_cast<u64>(vol_id) << 48) | (frn & 0x0000FFFFFFFFFFFFULL);
    }

    static std::string_view extract_ext(std::string_view filename) noexcept;

    // Helper: parallel 8-byte-prefix sort for index arrays
    static void parallel_sort_by_name(std::vector<u32>& order,
                                      const StringArena& arena,
                                      const std::vector<u32>& offs,
                                      const std::vector<u16>& lens);

private:
    u32 find_dir_by_rel_path(u8 vol_id, std::string_view rel_dir) const;
    EntryRef find_entry_by_rel_path(u8 vol_id, std::string_view rel_path) const;

    mutable std::shared_mutex   mtx_;
    mutable std::mutex          sort_cache_mtx_;
    std::vector<VolumeInfo>     volumes_;
    std::vector<u32>            vol_root_dir_; // vol_id -> DirId of volume root
    DirTable                    dirs_;
    FileTable                   files_;
    ExtInterner                 exts_;

    std::vector<VolumeFrnIndex> frn_index_;    // per-volume lazy FRN -> EntryRef.raw
    bool                        frn_index_built_ = false;

    std::atomic<u32> live_dirs_{ 0 };
    std::atomic<u32> live_files_{ 0 };
    std::atomic<u64> mutation_epoch_{ 1 };
    bool             base_sorted_ = true;
};

} // namespace hs

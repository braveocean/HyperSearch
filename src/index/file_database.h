#pragma once

#include "core/types.h"
#include "core/arena.h"
#include "core/flat_hash_map.h"
#include "ntfs/volume_utils.h"
#include "ntfs/usn_monitor.h"

#include <atomic>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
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

// Structure-of-Arrays (SoA) directory table (~10% of filesystem entries)
struct DirTable {
    StringArena      names;
    StringArena      pinyin;
    std::vector<u32> name_off;
    std::vector<u16> name_len;
    std::vector<u32> pinyin_off;
    std::vector<u16> pinyin_len;
    std::vector<u32> parent_dir;     // kInvalidId for volume roots
    std::vector<u64> date_modified;
    std::vector<u64> date_created;
    std::vector<u32> attrs_vol;
    std::vector<u64> frn;
    std::vector<u8>  alive;
    std::vector<u32> arena_page_to_entry; // 4KB page -> first dir index for AVX2 stream scan

    [[nodiscard]] u32 size() const noexcept { return static_cast<u32>(name_off.size()); }
    [[nodiscard]] std::string_view name_sv(u32 i) const noexcept { return names.get(name_off[i], name_len[i]); }
    [[nodiscard]] std::string_view pinyin_sv(u32 i) const noexcept {
        return pinyin_len[i] ? pinyin.get(pinyin_off[i], pinyin_len[i]) : std::string_view{};
    }
    void clear();
    void rebuild_page_index();
    [[nodiscard]] u32 find_entry_by_arena_offset(u32 byte_off) const noexcept;
};

// Structure-of-Arrays (SoA) file table (~90% of filesystem entries)
struct FileTable {
    StringArena      names;
    StringArena      pinyin;
    std::vector<u32> name_off;
    std::vector<u16> name_len;
    std::vector<u32> pinyin_off;
    std::vector<u16> pinyin_len;
    std::vector<u32> parent_dir;
    std::vector<u16> ext_id;
    std::vector<u64> file_size;
    std::vector<u64> date_modified;
    std::vector<u64> date_created;
    std::vector<u32> attrs_vol;
    std::vector<u64> frn;
    std::vector<u8>  alive;
    std::vector<u32> arena_page_to_entry; // 4KB page -> first file index for AVX2 stream scan

    // Pre-computed Fast Sort permutation arrays (4 bytes per file, ascending)
    std::vector<u32> sort_by_size;
    std::vector<u32> sort_by_mtime;

    [[nodiscard]] u32 size() const noexcept { return static_cast<u32>(name_off.size()); }
    [[nodiscard]] std::string_view name_sv(u32 i) const noexcept { return names.get(name_off[i], name_len[i]); }
    [[nodiscard]] std::string_view pinyin_sv(u32 i) const noexcept {
        return pinyin_len[i] ? pinyin.get(pinyin_off[i], pinyin_len[i]) : std::string_view{};
    }
    void clear();
    void rebuild_page_index();
    [[nodiscard]] u32 find_entry_by_arena_offset(u32 byte_off) const noexcept;
};

// Main cache-friendly in-memory index database
class FileDatabase {
public:
    static constexpr u32 kArenaPageShift = 12; // 4096 bytes per page

    FileDatabase() = default;

    // Replaces entire database from one or more scanned volumes (sorts master index + builds Fast Sort + FRN map)
    void build_from_scans(std::vector<RawScanResult>&& scans);

    // Populates database directly for synthetic benchmarks or tests
    void build_synthetic(u32 num_dirs, u32 num_files);

    // Applies batched real-time or offline USN / ReadDirectoryChangesW deltas under brief exclusive lock
    u32 apply_changes(const std::vector<FsChangeEvent>& batch, u8 vol_id, i64 latest_usn);

    // Updates a single entry's filename after in-app F2 rename (immediate zero-wait feedback)
    bool update_entry_name(EntryRef ref, std::string_view new_name);

    // Marks an entry deleted after in-app Delete (immediate zero-wait feedback)
    bool mark_entry_deleted(EntryRef ref);

    // Zero-allocation path reconstruction into caller buffer
    void get_dir_path(u32 dir_id, std::string& out) const;
    void get_entry_parent_path(EntryRef ref, std::string& out) const;
    void get_entry_full_path(EntryRef ref, std::string& out) const;
    [[nodiscard]] u32 get_dir_depth(u32 dir_id) const noexcept;

    // Metadata accessors (caller holds shared lock or accesses immutable snapshot)
    [[nodiscard]] std::string_view get_name(EntryRef ref) const noexcept;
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
    [[nodiscard]] bool is_master_sorted() const noexcept { return master_sorted_; }

    [[nodiscard]] size_t estimated_memory_bytes() const noexcept;

    void build_fast_sort_indices();
    void rebuild_frn_map();

    std::shared_mutex& mutex() const noexcept { return mtx_; }
    const DirTable&  dirs() const noexcept { return dirs_; }
    const FileTable& files() const noexcept { return files_; }
    DirTable&        dirs_mut() noexcept { return dirs_; }
    FileTable&       files_mut() noexcept { return files_; }
    const ExtInterner& exts() const noexcept { return exts_; }
    ExtInterner&       exts_mut() noexcept { return exts_; }
    const std::vector<VolumeInfo>& volumes() const noexcept { return volumes_; }
    std::vector<VolumeInfo>&       volumes_mut() noexcept { return volumes_; }

    void set_counts_after_load(u32 live_dirs, u32 live_files, bool sorted) noexcept {
        live_dirs_.store(live_dirs, std::memory_order_relaxed);
        live_files_.store(live_files, std::memory_order_relaxed);
        master_sorted_ = sorted;
        mutation_epoch_.fetch_add(1, std::memory_order_release);
    }

    static inline u64 make_frn_key(u8 vol_id, u64 frn) noexcept {
        return (static_cast<u64>(vol_id) << 48) | (frn & 0x0000FFFFFFFFFFFFULL);
    }

private:
    static std::string_view extract_ext(std::string_view filename) noexcept;
    u32 find_dir_by_rel_path(u8 vol_id, std::string_view rel_dir) const;
    EntryRef find_entry_by_rel_path(u8 vol_id, std::string_view rel_path) const;

    mutable std::shared_mutex mtx_;
    std::vector<VolumeInfo>   volumes_;
    std::vector<u32>          vol_root_dir_; // vol_id -> DirId of volume root
    DirTable                  dirs_;
    FileTable                 files_;
    ExtInterner               exts_;
    FlatU64Map                frn_map_;      // (vol_id << 48) | frn -> EntryRef.raw

    std::atomic<u32> live_dirs_{ 0 };
    std::atomic<u32> live_files_{ 0 };
    std::atomic<u64> mutation_epoch_{ 1 };
    bool             master_sorted_ = false;
};

} // namespace hs

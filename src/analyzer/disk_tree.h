#pragma once

#include "core/types.h"
#include "core/arena.h"
#include "index/file_database.h"
#include "ntfs/volume_utils.h"

#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace hs {

enum DiskNodeFlags : u8 {
    kDiskNodeDir        = 0x01u,
    kDiskNodeAlive      = 0x02u,
    kDiskNodeHardlink   = 0x04u,
    kDiskNodeSystemMeta = 0x08u,
    kDiskNodeVirtual    = 0x10u,
};

struct DiskNode {
    u32 parent         = kInvalidId;
    u32 first_child    = 0;
    u32 child_count    = 0;
    u32 name_off       = 0;
    u16 name_len       = 0;
    u16 ext_id         = 0;
    u8  flags          = 0;
    u8  pad_[3]        = {};
    u64 logical_size   = 0;
    u64 allocated_size = 0;
    u32 file_count     = 0;
    u32 folder_count   = 0;
    u64 mtime          = 0;

    [[nodiscard]] constexpr bool is_dir() const noexcept         { return (flags & kDiskNodeDir) != 0; }
    [[nodiscard]] constexpr bool is_alive() const noexcept       { return (flags & kDiskNodeAlive) != 0; }
    [[nodiscard]] constexpr bool is_hardlink() const noexcept    { return (flags & kDiskNodeHardlink) != 0; }
    [[nodiscard]] constexpr bool is_system_meta() const noexcept { return (flags & kDiskNodeSystemMeta) != 0; }
    [[nodiscard]] constexpr bool is_virtual() const noexcept     { return (flags & kDiskNodeVirtual) != 0; }
};
static_assert(sizeof(DiskNode) == 56, "DiskNode must remain compact 56 bytes with no padding holes");

struct ExtStat {
    u16 ext_id         = 0;
    u8  color_idx      = 0;
    u64 allocated_size = 0;
    u64 logical_size   = 0;
    u32 file_count     = 0;
};

struct DeletionDelta {
    u64 logical_freed   = 0;
    u64 allocated_freed = 0;
    u32 files_removed   = 0;
    u32 folders_removed = 0;
};

class DiskTree {
public:
    static std::unique_ptr<DiskTree> build(RawScanResult&& scan, VolumeSpaceInfo space);

    [[nodiscard]] u32 root_id() const noexcept { return root_id_; }
    [[nodiscard]] u32 node_count() const noexcept { return static_cast<u32>(nodes_.size()); }
    [[nodiscard]] const DiskNode& node(u32 id) const noexcept { return nodes_[id]; }
    [[nodiscard]] bool is_alive(u32 id) const noexcept { return id < nodes_.size() && nodes_[id].is_alive(); }

    [[nodiscard]] std::string_view name(u32 id) const noexcept;
    void get_full_path(u32 id, std::string& out) const;
    [[nodiscard]] std::string get_full_path_str(u32 id) const;

    [[nodiscard]] const std::vector<u32>& children_storage() const noexcept { return children_; }
    [[nodiscard]] std::span<const u32> children_of(u32 dir_id) const noexcept;
    [[nodiscard]] const std::vector<u32>& files_by_size() const noexcept { return files_by_size_; }

    [[nodiscard]] const std::vector<ExtStat>& ext_stats() const noexcept { return ext_stats_; }
    [[nodiscard]] u8 ext_color_index(u16 ext_id) const noexcept;
    [[nodiscard]] std::string_view ext_name(u16 ext_id) const noexcept { return exts_.name(ext_id); }
    [[nodiscard]] const ExtInterner& exts() const noexcept { return exts_; }

    [[nodiscard]] const VolumeSpaceInfo& space() const noexcept { return space_; }
    [[nodiscard]] const VolumeInfo& volume() const noexcept { return volume_; }
    [[nodiscard]] double scan_ms() const noexcept { return scan_ms_; }
    [[nodiscard]] bool used_raw_mft() const noexcept { return used_raw_mft_; }
    [[nodiscard]] u32 access_denied_dirs() const noexcept { return access_denied_dirs_; }

    DeletionDelta mark_deleted(u32 node_id);
    u32 append_virtual_node(std::string_view display_name, u64 allocated_bytes, u8 extra_flags = 0);

    bool export_tree_csv(const std::wstring& path, u32 root_node = kInvalidId) const;
    bool export_nodes_csv(const std::wstring& path, const std::vector<u32>& node_ids) const;

    static constexpr u8 kPaletteSize   = 25u; // 0..23 vivid rainbow hues + 24 neutral no-extension
    static constexpr u8 kNoExtColorIdx = 24u;

    // 25-color deterministic WizTree-style rainbow palette (0x00RRGGBB) shared by Extension Panel and Treemap
    [[nodiscard]] static u32 palette_rgb(u8 color_idx, bool dark_theme) noexcept;
    [[nodiscard]] static u8 classify_ext_color(std::string_view ext_lower) noexcept;

private:
    DiskTree() = default;

    void sort_child_range(u32 first_child, u32 child_count) noexcept;
    void rebuild_ext_lookup();

    std::vector<DiskNode> nodes_;
    std::vector<u32>      children_;
    std::vector<u32>      files_by_size_;
    std::vector<ExtStat>  ext_stats_;
    std::vector<u32>      ext_id_to_stat_;
    std::vector<u8>       ext_id_to_color_;
    StringArena           names_;
    ExtInterner           exts_;
    VolumeSpaceInfo       space_;
    VolumeInfo            volume_;
    u32                   root_id_ = 0;
    double                scan_ms_ = 0.0;
    u32                   access_denied_dirs_ = 0;
    bool                  used_raw_mft_ = false;
};

} // namespace hs

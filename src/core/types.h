#pragma once

#include <cstdint>
#include <cstddef>
#include <string>
#include <string_view>

namespace hs {

using u8  = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using i32 = std::int32_t;
using i64 = std::int64_t;

inline constexpr u32 kInvalidId = 0xFFFFFFFFu;
inline constexpr u16 kNoExtId   = 0u;

// Entry reference encoding: bit 31 = is_dir, lower 31 bits = index in DirTable or FileTable
struct EntryRef {
    u32 raw = kInvalidId;

    static constexpr EntryRef make_dir(u32 idx) noexcept { return EntryRef{ idx | 0x80000000u }; }
    static constexpr EntryRef make_file(u32 idx) noexcept { return EntryRef{ idx & 0x7FFFFFFFu }; }

    [[nodiscard]] constexpr bool is_valid() const noexcept { return raw != kInvalidId; }
    [[nodiscard]] constexpr bool is_dir() const noexcept { return (raw & 0x80000000u) != 0; }
    [[nodiscard]] constexpr u32 index() const noexcept { return raw & 0x7FFFFFFFu; }

    constexpr bool operator==(const EntryRef&) const noexcept = default;
};

struct VolumeInfo {
    u8          volume_id = 0;
    wchar_t     drive_letter = L'C';   // 'C', 'D', ... or 0 for folder roots
    std::string root_path;             // e.g. "C:" or "D:\\CustomFolder"
    std::string fs_name;               // "NTFS", "ReFS", "FAT32", "FOLDER"
    u64         usn_journal_id = 0;
    i64         next_usn = 0;
    bool        is_ntfs = false;
    bool        used_raw_mft = false;
};

enum class SortColumn : u8 {
    Name = 0,
    Path,
    Size,
    DateModified,
    DateCreated,
    Extension,
};

struct SortSpec {
    SortColumn column = SortColumn::Name;
    bool       ascending = true;
};

struct MatchSpan {
    u16 start = 0; // UTF-8 byte offset in filename (or full path)
    u16 length = 0;
};

// Packed attributes + volume_id (low 24 bits: Win32 FILE_ATTRIBUTE_*, top 8 bits: volume_id)
inline constexpr u32 pack_attr_vol(u32 win32_attrs, u8 vol_id) noexcept {
    return (win32_attrs & 0x00FFFFFFu) | (static_cast<u32>(vol_id) << 24);
}
inline constexpr u32 unpack_attrs(u32 packed) noexcept { return packed & 0x00FFFFFFu; }
inline constexpr u8  unpack_vol(u32 packed) noexcept { return static_cast<u8>(packed >> 24); }

} // namespace hs

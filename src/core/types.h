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

// Packed attributes + volume_id (legacy 32-bit helper kept for compatibility)
inline constexpr u32 pack_attr_vol(u32 win32_attrs, u8 vol_id) noexcept {
    return (win32_attrs & 0x00FFFFFFu) | (static_cast<u32>(vol_id) << 24);
}
inline constexpr u32 unpack_attrs(u32 packed) noexcept { return packed & 0x00FFFFFFu; }
inline constexpr u8  unpack_vol(u32 packed) noexcept { return static_cast<u8>(packed >> 24); }

// Ultra-compact 16-bit entry flags (2 bytes instead of 5 bytes = saves 88 MB on 29M entries!):
//   bit 0     : alive (1 = live, 0 = deleted)
//   bits 1..7 : volume_id (0..127)
//   bits 8..15: packed Win32 FILE_ATTRIBUTE_* (R, H, S, D, A, Reparse, Compressed, Encrypted)
inline constexpr u8 pack_win32_attrs8(u32 a) noexcept {
    u8 out = 0;
    if (a & 0x00000001u) out |= 0x01u; // READONLY
    if (a & 0x00000002u) out |= 0x02u; // HIDDEN
    if (a & 0x00000004u) out |= 0x04u; // SYSTEM
    if (a & 0x00000010u) out |= 0x08u; // DIRECTORY
    if (a & 0x00000020u) out |= 0x10u; // ARCHIVE
    if (a & 0x00000400u) out |= 0x20u; // REPARSE_POINT
    if (a & 0x00000800u) out |= 0x40u; // COMPRESSED
    if (a & 0x00004000u) out |= 0x80u; // ENCRYPTED
    return out;
}

inline constexpr u32 unpack_win32_attrs8(u8 p) noexcept {
    u32 out = 0;
    if (p & 0x01u) out |= 0x00000001u;
    if (p & 0x02u) out |= 0x00000002u;
    if (p & 0x04u) out |= 0x00000004u;
    if (p & 0x08u) out |= 0x00000010u;
    if (p & 0x10u) out |= 0x00000020u;
    if (p & 0x20u) out |= 0x00000400u;
    if (p & 0x40u) out |= 0x00000800u;
    if (p & 0x80u) out |= 0x00004000u;
    return out;
}

inline constexpr u16 pack_entry_flags(bool alive, u8 vol_id, u32 win32_attrs) noexcept {
    return static_cast<u16>((alive ? 1u : 0u) |
                            ((static_cast<u32>(vol_id) & 0x7Fu) << 1) |
                            (static_cast<u32>(pack_win32_attrs8(win32_attrs)) << 8));
}

inline constexpr bool unpack_entry_alive(u16 flags) noexcept { return (flags & 1u) != 0; }
inline constexpr u8   unpack_entry_vol(u16 flags) noexcept { return static_cast<u8>((flags >> 1) & 0x7Fu); }
inline constexpr u32  unpack_entry_attrs(u16 flags) noexcept { return unpack_win32_attrs8(static_cast<u8>(flags >> 8)); }
inline constexpr u16  set_entry_alive(u16 flags, bool alive) noexcept {
    return alive ? static_cast<u16>(flags | 1u) : static_cast<u16>(flags & ~1u);
}

// Compact 32-bit FILETIME (1-second resolution covering 1970-01-01 to 2106-02-07):
//   0          : unset / zero FILETIME
//   1..0xFFFFFFFE : seconds since 1970-01-01 UTC + 1
//   0xFFFFFFFF : out-of-range sentinel (exact 64-bit value stored in sparse overflow map)
inline constexpr u64 kFiletimeEpoch1970   = 116444736000000000ULL;
inline constexpr u64 kFiletimeTicksPerSec = 10000000ULL;
inline constexpr u32 kCompactOverflow32   = 0xFFFFFFFFu;

inline constexpr u32 pack_filetime32(u64 ft) noexcept {
    if (ft == 0) return 0;
    if (ft >= kFiletimeEpoch1970) {
        const u64 sec = (ft - kFiletimeEpoch1970) / kFiletimeTicksPerSec + 1ULL;
        if (sec < kCompactOverflow32) return static_cast<u32>(sec);
    }
    return kCompactOverflow32;
}

inline constexpr u64 unpack_filetime32(u32 packed) noexcept {
    if (packed == 0) return 0;
    return kFiletimeEpoch1970 + static_cast<u64>(packed - 1u) * kFiletimeTicksPerSec;
}

} // namespace hs

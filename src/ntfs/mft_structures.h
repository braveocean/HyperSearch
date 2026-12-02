#pragma once

#include "core/types.h"
#include <vector>
#include <string>

namespace hs {

#pragma pack(push, 1)

struct MftRecordHeader {
    u32 magic;               // 'ELIF' ("FILE" = 0x454C4946)
    u16 usa_offset;          // Offset to Update Sequence Array
    u16 usa_count;           // Number of entries in USA (1 USN + N sector fixups)
    u64 lsn;                 // $LogFile Sequence Number
    u16 sequence_number;
    u16 link_count;
    u16 attrs_offset;        // Offset to first attribute
    u16 flags;               // 0x01 = IN_USE, 0x02 = DIRECTORY
    u32 bytes_used;
    u32 bytes_allocated;
    u64 base_record_ref;     // Non-zero if this is an extension record
    u16 next_attr_id;
    u16 padding;
    u32 record_number;       // MFT record index (NTFS 3.1+)
};

struct MftAttrHeader {
    u32 type;                // 0x10 = SI, 0x20 = ATTR_LIST, 0x30 = FN, 0x80 = DATA, 0xFFFFFFFF = END
    u32 length;              // Total attribute record length
    u8  non_resident;        // 0 = resident, 1 = non-resident
    u8  name_length;         // Length of attribute name in UTF-16 chars
    u16 name_offset;         // Byte offset to attribute name
    u16 flags;               // 0x0001 = compressed, 0x4000 = encrypted, 0x8000 = sparse
    u16 attr_id;
    union {
        struct {
            u32 value_length;
            u16 value_offset;
            u8  indexed_flag;
            u8  reserved;
        } resident;
        struct {
            u64 lowest_vcn;
            u64 highest_vcn;
            u16 data_runs_offset;
            u16 compression_unit;
            u32 reserved;
            u64 allocated_size;
            u64 data_size;
            u64 initialized_size;
        } non_res;
    };
};

struct MftStandardInfo {
    u64 creation_time;
    u64 modified_time;
    u64 mft_change_time;
    u64 access_time;
    u32 file_attributes;
};

struct MftFileNameAttr {
    u64 parent_dir_ref;      // Low 48 bits = parent FRN, high 16 bits = sequence number
    u64 creation_time;
    u64 modified_time;
    u64 mft_change_time;
    u64 access_time;
    u64 allocated_size;
    u64 real_size;
    u32 flags;
    u32 reparse_value;
    u8  name_length;         // In UTF-16 code units
    u8  name_namespace;      // 0=POSIX, 1=Win32, 2=DOS(8.3), 3=Win32&DOS
    wchar_t name[1];         // Variable length
};

struct MftAttrListEntry {
    u32 type;
    u16 record_length;
    u8  name_length;
    u8  name_offset;
    u64 starting_vcn;
    u64 base_file_ref;       // MFT reference where the attribute actually lives
    u16 attr_id;
};

#pragma pack(pop)

inline constexpr u32 kMftMagicFile       = 0x454C4946u; // "FILE"
inline constexpr u16 kMftFlagInUse       = 0x0001u;
inline constexpr u16 kMftFlagDirectory   = 0x0002u;

inline constexpr u32 kAttrStandardInfo   = 0x10u;
inline constexpr u32 kAttrAttributeList  = 0x20u;
inline constexpr u32 kAttrFileName       = 0x30u;
inline constexpr u32 kAttrData           = 0x80u;
inline constexpr u32 kAttrEnd            = 0xFFFFFFFFu;

inline constexpr u64 kFrnMask            = 0x0000FFFFFFFFFFFFULL;

struct MftExtent {
    u64 lcn = 0;             // Logical Cluster Number on disk
    u64 cluster_count = 0;   // Length in clusters
    bool sparse = false;
};

struct ParsedNameLink {
    u64         parent_frn = 0;
    std::string name_utf8;
    u8          ns = 0;
    u64         fn_size = 0;
    u64         fn_mtime = 0;
    u64         fn_ctime = 0;
};

struct ParsedMftRecord {
    u64  record_num = 0;
    u64  base_record_num = 0; // non-zero if extension record
    bool in_use = false;
    bool is_dir = false;
    bool has_si = false;
    bool has_unnamed_data = false;
    bool has_allocated = false;
    bool is_compressed_or_sparse = false;
    u32  attrs = 0;
    u64  date_created = 0;
    u64  date_modified = 0;
    u64  data_size = 0;
    u64  allocated_size = 0;
    std::vector<ParsedNameLink> names; // Usually 1 (or >1 for hard links)
};

// Pure-memory NTFS helpers (used both by live MftRawReader and unit tests!)
bool apply_usa_fixup(u8* record_buf, u32 record_size, u32 bytes_per_sector) noexcept;
bool decode_data_runs(const u8* runs, size_t max_bytes, std::vector<MftExtent>& out_extents);
bool parse_mft_record(u8* record_buf, u32 record_size, u32 bytes_per_sector,
                      u64 record_index, ParsedMftRecord& out, u64 bytes_per_cluster = 4096);

} // namespace hs

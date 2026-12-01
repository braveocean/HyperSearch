#pragma once

#include "index/file_database.h"
#include <string>

namespace hs {

// Ultra-fast binary snapshot persistence:
// - v4 format: zero-decode direct bulk ReadFile/WriteFile of ext-stripped BlockNameArena (u32 offsets,
//   Domain-Partitioned Bloom256), bitmask PinyinIndex, packed FileTable parent_and_flags, frequency-sorted
//   u8 ext_id, and rank-indexed compact size16 & sparse ctime (~170 ms load & ~660 MB RAM for 29.3M!).
// - v3 / v2 / v1 formats: automatic seamless upgrade on load (no full disk rescan needed!).
// - Atomic writes via `.tmp` + MoveFileExW(MOVEFILE_REPLACE_EXISTING).
class DbPersistence {
public:
    static constexpr u32 kMagic     = 0x42445348u; // "HSDB"
    static constexpr u32 kVersionV1 = 1u;
    static constexpr u32 kVersionV2 = 2u;
    static constexpr u32 kVersionV3 = 3u;
    static constexpr u32 kVersion   = 4u;

    static bool save(FileDatabase& db, const std::wstring& path);
    static bool load(FileDatabase& db, const std::wstring& path, bool* out_migrated = nullptr);

    // Default snapshot path in %LOCALAPPDATA%\HyperSearch\hypersearch.db
    static std::wstring default_db_path();
};

} // namespace hs

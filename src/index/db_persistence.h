#pragma once

#include "index/file_database.h"
#include <string>

namespace hs {

// Ultra-fast binary snapshot persistence:
// - v2 format: zero-decode direct bulk ReadFile/WriteFile of 16-entry BlockNameArena, Bloom64,
//   sparse PinyinIndex, and compact u32/u16 SoA columns (~300-500 ms load for 29M entries!).
// - v1 format: automatic seamless migration on load (compacts & restores master sort order).
// - Atomic writes via `.tmp` + MoveFileExW(MOVEFILE_REPLACE_EXISTING).
class DbPersistence {
public:
    static constexpr u32 kMagic     = 0x42445348u; // "HSDB"
    static constexpr u32 kVersionV1 = 1u;
    static constexpr u32 kVersion   = 2u;

    static bool save(FileDatabase& db, const std::wstring& path);
    static bool load(FileDatabase& db, const std::wstring& path, bool* out_migrated_v1 = nullptr);

    // Default snapshot path in %LOCALAPPDATA%\HyperSearch\hypersearch.db
    static std::wstring default_db_path();
};

} // namespace hs

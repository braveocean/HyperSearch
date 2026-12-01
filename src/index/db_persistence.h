#pragma once

#include "index/file_database.h"
#include <string>

namespace hs {

// Ultra-fast binary snapshot persistence:
// - v3 format: zero-decode direct bulk ReadFile/WriteFile of 16-entry BlockNameArena, Bloom256,
//   ultra-compact bitmask PinyinIndex (0.56 MB), and compact u32/u16 SoA columns (~250 ms load for 29M!).
// - v2 / v1 formats: automatic seamless upgrade on load (v2->v3 rebuilds only ~70K CJK masks in ~5 ms!).
// - Atomic writes via `.tmp` + MoveFileExW(MOVEFILE_REPLACE_EXISTING).
class DbPersistence {
public:
    static constexpr u32 kMagic     = 0x42445348u; // "HSDB"
    static constexpr u32 kVersionV1 = 1u;
    static constexpr u32 kVersionV2 = 2u;
    static constexpr u32 kVersion   = 3u;

    static bool save(FileDatabase& db, const std::wstring& path);
    static bool load(FileDatabase& db, const std::wstring& path, bool* out_migrated = nullptr);

    // Default snapshot path in %LOCALAPPDATA%\HyperSearch\hypersearch.db
    static std::wstring default_db_path();
};

} // namespace hs

#pragma once

#include "index/file_database.h"
#include <string>

namespace hs {

// Ultra-fast binary snapshot persistence with Front-Coding prefix compression on sorted names.
// Atomic writes via `.tmp` + MoveFileExW(MOVEFILE_REPLACE_EXISTING).
class DbPersistence {
public:
    static constexpr u32 kMagic   = 0x42445348u; // "HSDB"
    static constexpr u32 kVersion = 1u;

    static bool save(const FileDatabase& db, const std::wstring& path);
    static bool load(FileDatabase& db, const std::wstring& path);

    // Default snapshot path in %LOCALAPPDATA%\HyperSearch\hypersearch.db
    static std::wstring default_db_path();
};

} // namespace hs

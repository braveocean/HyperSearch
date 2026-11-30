#pragma once

#include "core/types.h"
#include "index/file_database.h"
#include "ui/theme.h"
#include <windows.h>
#include <vector>

namespace hs {

// Interactive F2 Single / Multi-File Regex Batch Rename Modal Dialog.
// Returns number of files successfully renamed on disk (and immediately updated in FileDatabase).
int show_batch_rename_dialog(HWND parent, HINSTANCE hinst, const ThemePalette& theme,
                             FileDatabase& db, const std::vector<EntryRef>& targets);

} // namespace hs

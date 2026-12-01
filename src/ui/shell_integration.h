#pragma once

#include <windows.h>
#include <string>
#include <vector>

namespace hs {

// Native Windows Explorer / Shell integration utilities
namespace shell {

void open_item(HWND hwnd, const std::wstring& full_path);
void open_containing_folder(const std::wstring& full_path);
void open_containing_folders(const std::vector<std::wstring>& full_paths);
void show_properties(HWND hwnd, const std::wstring& full_path);

void copy_text_to_clipboard(HWND hwnd, const std::wstring& text);
void copy_files_to_clipboard(HWND hwnd, const std::vector<std::wstring>& paths, bool cut = false);

// Moves files to Recycle Bin (returns true if user confirmed and operation succeeded)
bool recycle_files(HWND hwnd, const std::vector<std::wstring>& paths);

// Displays native Windows Explorer right-click Context Menu (includes 7-Zip / Git / VS Code extensions!)
void show_context_menu(HWND hwnd, POINT screen_pt, const std::vector<std::wstring>& full_paths);

// Starts an OLE Drag & Drop session for selected files (drag straight out to Explorer / VS Code / etc.)
void start_drag_drop(const std::vector<std::wstring>& full_paths);

} // namespace shell

} // namespace hs

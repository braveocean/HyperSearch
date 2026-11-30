#pragma once

#include "core/types.h"
#include <windows.h>
#include <commctrl.h>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>

namespace hs {

// Asynchronous system shell icon cache (O(1) non-blocking lookup on UI thread).
// Caches by lowercase extension for regular files and by full path for .exe/.ico/.lnk.
class IconCache {
public:
    IconCache() = default;
    ~IconCache();

    void start(HWND notify_hwnd, UINT notify_msg);
    void stop();

    // Returns system HIMAGELIST (small 16x16 icons) to attach to ListView
    [[nodiscard]] HIMAGELIST system_image_list() const noexcept { return sys_iml_; }

    // Non-blocking UI-thread query: returns cached sys icon index immediately,
    // or queues background resolution and returns default file/folder icon index.
    int get_icon_index(bool is_dir, std::string_view ext_lower, const std::string& full_path);

private:
    void worker_loop();

    HIMAGELIST sys_iml_ = nullptr;
    int        default_file_icon_ = 0;
    int        default_dir_icon_ = 0;

    HWND       notify_hwnd_ = nullptr;
    UINT       notify_msg_ = 0;

    std::mutex mtx_;
    std::condition_variable cv_;
    std::unordered_map<std::string, int> cache_;
    std::deque<std::pair<std::string, std::wstring>> queue_;
    std::atomic<bool> running_{ false };
    std::thread worker_;
};

} // namespace hs

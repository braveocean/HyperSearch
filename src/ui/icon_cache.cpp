#include "ui/icon_cache.h"
#include "core/utf8.h"
#include <objbase.h>
#include <shellapi.h>
#include <chrono>

namespace hs {

IconCache::~IconCache() {
    stop();
}

void IconCache::start(HWND notify_hwnd, UINT notify_msg) {
    stop();
    notify_hwnd_ = notify_hwnd;
    notify_msg_  = notify_msg;

    SHFILEINFOW sfi{};
    sys_iml_ = reinterpret_cast<HIMAGELIST>(
        SHGetFileInfoW(L"C:\\", FILE_ATTRIBUTE_DIRECTORY, &sfi, sizeof(sfi),
                       SHGFI_SYSICONINDEX | SHGFI_SMALLICON | SHGFI_USEFILEATTRIBUTES));
    default_dir_icon_ = sfi.iIcon;

    SHFILEINFOW sfi_f{};
    SHGetFileInfoW(L"dummy.txt", FILE_ATTRIBUTE_NORMAL, &sfi_f, sizeof(sfi_f),
                   SHGFI_SYSICONINDEX | SHGFI_SMALLICON | SHGFI_USEFILEATTRIBUTES);
    default_file_icon_ = sfi_f.iIcon;

    running_.store(true);
    worker_ = std::thread(&IconCache::worker_loop, this);
}

void IconCache::stop() {
    if (!running_.exchange(false)) return;
    cv_.notify_all();
    if (worker_.joinable()) worker_.join();
}

int IconCache::get_icon_index(bool is_dir, std::string_view ext_lower, std::string_view full_path) {
    if (is_dir) return default_dir_icon_;
    if (ext_lower.empty()) return default_file_icon_;

    const bool per_file = needs_full_path(ext_lower);
    // Stack buffer for ".ext" avoids heap allocation on 99.9% cache hits!
    char ext_buf[64];
    std::string_view key_sv;
    if (per_file) {
        key_sv = full_path;
    } else if (ext_lower.size() + 1 < sizeof(ext_buf)) {
        ext_buf[0] = '.';
        std::memcpy(ext_buf + 1, ext_lower.data(), ext_lower.size());
        key_sv = std::string_view(ext_buf, ext_lower.size() + 1);
    } else {
        return default_file_icon_;
    }

    std::lock_guard<std::mutex> lk(mtx_);
    auto it = cache_.find(key_sv);
    if (it != cache_.end()) {
        return it->second >= 0 ? it->second : default_file_icon_;
    }

    if (cache_.size() > 8192) cache_.clear();
    std::string key_owned(key_sv);
    cache_.emplace(key_owned, -1); // mark in-flight

    if (queue_.size() < 256) {
        std::wstring query_target = per_file ? utf8_to_utf16(full_path)
                                             : (L"f." + utf8_to_utf16(ext_lower));
        queue_.emplace_back(std::move(key_owned), std::move(query_target));
        cv_.notify_one();
    }
    return default_file_icon_;
}

void IconCache::worker_loop() {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    auto last_notify = std::chrono::steady_clock::now();
    bool pending_notify = false;

    while (running_.load(std::memory_order_relaxed)) {
        std::pair<std::string, std::wstring> job;
        bool queue_empty_after = false;
        {
            std::unique_lock<std::mutex> lk(mtx_);
            cv_.wait(lk, [&] { return !queue_.empty() || !running_.load(); });
            if (!running_.load()) break;
            job = std::move(queue_.front());
            queue_.pop_front();
            queue_empty_after = queue_.empty();
        }

        const bool is_ext_only = (!job.first.empty() && job.first[0] == '.');
        SHFILEINFOW sfi{};
        const UINT flags = SHGFI_SYSICONINDEX | SHGFI_SMALLICON |
                           (is_ext_only ? SHGFI_USEFILEATTRIBUTES : 0u);
        int icon_idx = default_file_icon_;
        if (SHGetFileInfoW(job.second.c_str(), FILE_ATTRIBUTE_NORMAL, &sfi, sizeof(sfi), flags)) {
            icon_idx = sfi.iIcon;
        }

        {
            std::lock_guard<std::mutex> lk(mtx_);
            cache_[job.first] = icon_idx;
            queue_empty_after = queue_.empty();
        }

        // Coalesce WM_ICON_READY notifications: post when queue drains or every 35ms
        pending_notify = true;
        const auto now = std::chrono::steady_clock::now();
        if (queue_empty_after ||
            std::chrono::duration_cast<std::chrono::milliseconds>(now - last_notify).count() >= 35) {
            if (notify_hwnd_ && IsWindow(notify_hwnd_)) {
                PostMessageW(notify_hwnd_, notify_msg_, 0, 0);
            }
            last_notify = now;
            pending_notify = false;
        }
    }
    if (pending_notify && notify_hwnd_ && IsWindow(notify_hwnd_)) {
        PostMessageW(notify_hwnd_, notify_msg_, 0, 0);
    }
    CoUninitialize();
}

} // namespace hs

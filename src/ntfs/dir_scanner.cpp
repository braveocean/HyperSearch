#include "ntfs/dir_scanner.h"
#include "core/utf8.h"

#include <windows.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

namespace hs {

RawScanResult DirScanner::scan_root(
    const VolumeInfo& vol,
    u32 max_threads,
    const ScanProgressCb& progress_cb,
    const std::atomic<bool>* cancel_flag,
    DirScanOptions opts) {

    RawScanResult result;
    result.volume = vol;
    result.root_frn = 1;
    const auto t0 = std::chrono::steady_clock::now();
    const u64 clus = opts.cluster_size ? opts.cluster_size : 4096ULL;
    constexpr DWORD kSpecialAllocMask =
        FILE_ATTRIBUTE_COMPRESSED |
        FILE_ATTRIBUTE_SPARSE_FILE |
        FILE_ATTRIBUTE_OFFLINE |
        FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS;

    if (max_threads == 0) {
        const u32 hw = std::thread::hardware_concurrency();
        max_threads = std::clamp(hw ? hw : 4u, 2u, 8u);
    }

    std::string root_clean = vol.root_path;
    while (root_clean.size() > 2 && (root_clean.back() == '\\' || root_clean.back() == '/')) {
        root_clean.pop_back();
    }

    // Seed root record with synthetic FRN = 1
    {
        RawRecord root{};
        root.frn = 1;
        root.parent_frn = 1;
        root.attrs = FILE_ATTRIBUTE_DIRECTORY;
        root.is_dir = 1;
        root.name_off = result.names.append(root_clean);
        root.name_len = static_cast<u16>(root_clean.size());
        result.records.push_back(root);
    }

    struct WorkDir {
        std::wstring path_w;
        u64          frn;
    };

    std::deque<WorkDir> queue;
    queue.push_back(WorkDir{ utf8_to_utf16(root_clean), 1 });

    std::mutex q_mtx;
    std::condition_variable q_cv;
    u32 active_workers = 0;
    bool done = false;

    std::atomic<u64> next_frn{ 2 };
    std::atomic<u64> scanned_count{ 1 };
    std::atomic<u32> denied_dirs{ 0 };

    struct ThreadChunk {
        StringArena            names;
        std::vector<RawRecord> records;
    };
    std::vector<ThreadChunk> chunks(max_threads);

    auto worker_fn = [&](u32 tid) {
        auto& local = chunks[tid];
        local.records.reserve(16384);
        local.names.reserve(512 * 1024);
        char utf8_tmp[1024];

        for (;;) {
            WorkDir wd;
            {
                std::unique_lock<std::mutex> lk(q_mtx);
                q_cv.wait(lk, [&] {
                    return !queue.empty() || done ||
                           (cancel_flag && cancel_flag->load(std::memory_order_relaxed));
                });
                if (done || (cancel_flag && cancel_flag->load(std::memory_order_relaxed))) {
                    return;
                }
                if (queue.empty()) continue;
                wd = std::move(queue.front());
                queue.pop_front();
                ++active_workers;
            }

            std::wstring pattern = wd.path_w;
            if (!pattern.empty() && pattern.back() != L'\\') pattern.push_back(L'\\');
            pattern.push_back(L'*');

            // Use extended-length prefix for paths > 240 chars
            std::wstring query_path = pattern;
            if (query_path.size() > 240 && query_path.rfind(L"\\\\?\\", 0) != 0) {
                query_path = L"\\\\?\\" + query_path;
            }

            WIN32_FIND_DATAW fd{};
            HANDLE hfind = FindFirstFileExW(
                query_path.c_str(),
                FindExInfoBasic,
                &fd,
                FindExSearchNameMatch,
                nullptr,
                FIND_FIRST_EX_LARGE_FETCH);

            std::vector<WorkDir> subdirs;
            if (hfind != INVALID_HANDLE_VALUE) {
                do {
                    if (cancel_flag && cancel_flag->load(std::memory_order_relaxed)) break;
                    const wchar_t* fn = fd.cFileName;
                    if (fn[0] == L'.' && (fn[1] == L'\0' || (fn[1] == L'.' && fn[2] == L'\0'))) {
                        continue;
                    }

                    const size_t wlen = wcslen(fn);
                    const size_t n8 = utf16_to_utf8_buf(fn, wlen, utf8_tmp, sizeof(utf8_tmp));
                    if (n8 == 0) continue;

                    const bool is_dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                    const bool is_reparse = (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
                    const u64 my_frn = next_frn.fetch_add(1, std::memory_order_relaxed);

                    RawRecord rr{};
                    rr.frn = my_frn;
                    rr.parent_frn = wd.frn;
                    rr.attrs = fd.dwFileAttributes;
                    rr.is_dir = is_dir ? 1 : 0;
                    rr.file_size = is_dir ? 0 :
                        ((static_cast<u64>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow);
                    if (opts.track_allocated && !is_dir) {
                        rr.allocated_size = (rr.file_size == 0)
                            ? 0ULL
                            : (((rr.file_size - 1ULL) / clus) + 1ULL) * clus;
                        if ((fd.dwFileAttributes & kSpecialAllocMask) != 0) {
                            std::wstring fpath = wd.path_w;
                            if (!fpath.empty() && fpath.back() != L'\\') fpath.push_back(L'\\');
                            fpath.append(fn, wlen);
                            if (fpath.size() > 240 && fpath.rfind(L"\\\\?\\", 0) != 0) {
                                if (fpath.rfind(L"\\\\", 0) == 0) {
                                    fpath = L"\\\\?\\UNC\\" + fpath.substr(2);
                                } else {
                                    fpath = L"\\\\?\\" + fpath;
                                }
                            }
                            DWORD hi = 0;
                            SetLastError(NO_ERROR);
                            const DWORD lo = GetCompressedFileSizeW(fpath.c_str(), &hi);
                            if (!(lo == INVALID_FILE_SIZE && GetLastError() != NO_ERROR)) {
                                rr.allocated_size = (static_cast<u64>(hi) << 32) | lo;
                                rr.flags |= kRawFlagCompressed;
                            }
                        }
                    }
                    rr.date_modified = (static_cast<u64>(fd.ftLastWriteTime.dwHighDateTime) << 32) |
                                       fd.ftLastWriteTime.dwLowDateTime;
                    rr.date_created  = (static_cast<u64>(fd.ftCreationTime.dwHighDateTime) << 32) |
                                       fd.ftCreationTime.dwLowDateTime;
                    rr.name_off = local.names.append_raw(utf8_tmp, n8);
                    rr.name_len = static_cast<u16>(n8);
                    local.records.push_back(rr);

                    // Avoid infinite symlink/junction recursion on reparse points
                    if (is_dir && !is_reparse) {
                        std::wstring child_w = wd.path_w;
                        if (!child_w.empty() && child_w.back() != L'\\') child_w.push_back(L'\\');
                        child_w.append(fn, wlen);
                        subdirs.push_back(WorkDir{ std::move(child_w), my_frn });
                    }

                    const u64 cnt = scanned_count.fetch_add(1, std::memory_order_relaxed);
                    if (progress_cb && (cnt & 0x3FFFu) == 0) {
                        progress_cb(ScanProgress{ vol.drive_letter, cnt, 0 });
                    }
                } while (FindNextFileW(hfind, &fd));
                FindClose(hfind);
            } else if (GetLastError() == ERROR_ACCESS_DENIED) {
                denied_dirs.fetch_add(1, std::memory_order_relaxed);
            }

            {
                std::lock_guard<std::mutex> lk(q_mtx);
                for (auto& sd : subdirs) queue.push_back(std::move(sd));
                --active_workers;
                if (queue.empty() && active_workers == 0) {
                    done = true;
                    q_cv.notify_all();
                } else if (!subdirs.empty()) {
                    q_cv.notify_all();
                }
            }
        }
    };

    std::vector<std::thread> threads;
    threads.reserve(max_threads);
    for (u32 i = 0; i < max_threads; ++i) {
        threads.emplace_back(worker_fn, i);
    }
    for (auto& t : threads) t.join();
    result.access_denied_dirs = denied_dirs.load(std::memory_order_relaxed);

    // Merge thread-local chunks into single RawScanResult
    size_t total_recs = result.records.size();
    size_t total_name_bytes = result.names.size_bytes();
    for (const auto& c : chunks) {
        total_recs += c.records.size();
        total_name_bytes += c.names.size_bytes();
    }
    result.records.reserve(total_recs);
    result.names.reserve(total_name_bytes);

    for (const auto& c : chunks) {
        for (const auto& rr : c.records) {
            RawRecord copy = rr;
            const std::string_view nm = c.names.get(rr.name_off, rr.name_len);
            copy.name_off = result.names.append(nm);
            result.records.push_back(copy);
        }
    }

    const auto t1 = std::chrono::steady_clock::now();
    result.elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    result.volume.used_raw_mft = false;
    result.success = true;
    return result;
}

} // namespace hs

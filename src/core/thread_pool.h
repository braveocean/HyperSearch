#pragma once

#include "core/types.h"
#include <atomic>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace hs {

// Low-latency persistent thread pool specialized for fork-join parallel_for
// over partitioned SoA arrays (sub-50us dispatch overhead).
class ThreadPool {
public:
    explicit ThreadPool(u32 num_threads = 0);
    ~ThreadPool();

    ThreadPool(const ThreadPool&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;

    [[nodiscard]] u32 thread_count() const noexcept { return num_threads_; }

    // Runs `fn(worker_idx, begin, end)` in parallel across [0, total_items).
    // If `total_items < min_chunk` or `num_threads_ <= 1`, executes inline on caller thread.
    void parallel_for(size_t total_items, size_t min_chunk,
                      const std::function<void(u32 worker_idx, size_t begin, size_t end)>& fn);

    // Global shared engine thread pool
    static ThreadPool& global();

private:
    struct Job {
        const std::function<void(u32, size_t, size_t)>* fn = nullptr;
        size_t total_items = 0;
        u32    active_workers = 0;
    };

    void worker_loop(u32 worker_idx);

    u32 num_threads_ = 1;
    std::vector<std::thread> workers_;

    std::mutex              dispatch_mtx_; // serializes concurrent parallel_for callers
    std::mutex              mtx_;
    std::condition_variable cv_start_;
    std::condition_variable cv_done_;

    Job    current_job_{};
    u64    epoch_ = 0;
    u32    remaining_ = 0;
    bool   stop_ = false;
};

} // namespace hs

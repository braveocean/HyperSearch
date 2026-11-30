#include "core/thread_pool.h"
#include <algorithm>

namespace hs {

ThreadPool::ThreadPool(u32 num_threads) {
    if (num_threads == 0) {
        const u32 hw = std::thread::hardware_concurrency();
        num_threads = std::clamp(hw ? hw : 4u, 1u, 16u);
    }
    num_threads_ = num_threads;
    if (num_threads_ > 1) {
        workers_.reserve(num_threads_ - 1);
        for (u32 i = 1; i < num_threads_; ++i) {
            workers_.emplace_back(&ThreadPool::worker_loop, this, i);
        }
    }
}

ThreadPool::~ThreadPool() {
    {
        std::lock_guard<std::mutex> lk(mtx_);
        stop_ = true;
        ++epoch_;
    }
    cv_start_.notify_all();
    for (auto& t : workers_) {
        if (t.joinable()) t.join();
    }
}

void ThreadPool::worker_loop(u32 worker_idx) {
    u64 local_epoch = 0;
    for (;;) {
        Job job{};
        {
            std::unique_lock<std::mutex> lk(mtx_);
            cv_start_.wait(lk, [&] { return epoch_ != local_epoch; });
            if (stop_) return;
            local_epoch = epoch_;
            job = current_job_;
        }

        if (worker_idx < job.active_workers && job.fn) {
            const size_t chunk = (job.total_items + job.active_workers - 1) / job.active_workers;
            const size_t begin = static_cast<size_t>(worker_idx) * chunk;
            const size_t end   = std::min(job.total_items, begin + chunk);
            if (begin < end) {
                (*job.fn)(worker_idx, begin, end);
            }
        }

        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (--remaining_ == 0) {
                cv_done_.notify_one();
            }
        }
    }
}

void ThreadPool::parallel_for(size_t total_items, size_t min_chunk,
                              const std::function<void(u32 worker_idx, size_t begin, size_t end)>& fn) {
    if (total_items == 0) return;
    if (num_threads_ <= 1 || total_items <= min_chunk) {
        fn(0, 0, total_items);
        return;
    }

    std::lock_guard<std::mutex> dispatch_lk(dispatch_mtx_);

    const u32 active = static_cast<u32>(
        std::min<size_t>(num_threads_, (total_items + min_chunk - 1) / min_chunk));
    if (active <= 1) {
        fn(0, 0, total_items);
        return;
    }

    {
        std::lock_guard<std::mutex> lk(mtx_);
        current_job_.fn = &fn;
        current_job_.total_items = total_items;
        current_job_.active_workers = active;
        remaining_ = num_threads_ - 1;
        ++epoch_;
    }
    cv_start_.notify_all();

    // Caller acts as worker 0
    const size_t chunk = (total_items + active - 1) / active;
    const size_t end0  = std::min(total_items, chunk);
    if (0 < end0) {
        fn(0, 0, end0);
    }

    {
        std::unique_lock<std::mutex> lk(mtx_);
        cv_done_.wait(lk, [&] { return remaining_ == 0; });
    }
}

ThreadPool& ThreadPool::global() {
    static ThreadPool pool;
    return pool;
}

} // namespace hs

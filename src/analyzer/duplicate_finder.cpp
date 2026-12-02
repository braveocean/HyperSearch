#include "analyzer/duplicate_finder.h"
#include "core/utf8.h"

#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <cstring>
#include <mutex>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>

namespace hs {

namespace {

constexpr u64 kPartialWindowBytes   = 64ULL * 1024ULL;
constexpr u64 kFullStreamChunkBytes = 1024ULL * 1024ULL;

[[nodiscard]] bool is_cancelled(const std::atomic<bool>* cancel_flag) noexcept {
    return cancel_flag != nullptr && cancel_flag->load(std::memory_order_relaxed);
}

[[nodiscard]] u32 compute_thread_count(u32 max_threads, size_t work_count) noexcept {
    if (work_count <= 1u) {
        return static_cast<u32>(work_count);
    }
    u32 target = 0;
    if (max_threads > 0u) {
        target = std::clamp(max_threads, 1u, 6u);
    } else {
        const u32 hw = std::thread::hardware_concurrency();
        target = std::clamp(hw / 2u, 2u, 6u);
    }
    return static_cast<u32>(std::min<size_t>(target, work_count));
}

struct ScopedHandle {
    HANDLE handle = INVALID_HANDLE_VALUE;

    ScopedHandle() = default;
    explicit ScopedHandle(HANDLE h) noexcept : handle(h) {}
    ~ScopedHandle() {
        if (handle != INVALID_HANDLE_VALUE && handle != nullptr) {
            CloseHandle(handle);
        }
    }

    ScopedHandle(const ScopedHandle&) = delete;
    ScopedHandle& operator=(const ScopedHandle&) = delete;
    ScopedHandle(ScopedHandle&& other) noexcept : handle(other.handle) {
        other.handle = INVALID_HANDLE_VALUE;
    }
    ScopedHandle& operator=(ScopedHandle&& other) noexcept {
        if (this != &other) {
            if (handle != INVALID_HANDLE_VALUE && handle != nullptr) {
                CloseHandle(handle);
            }
            handle = other.handle;
            other.handle = INVALID_HANDLE_VALUE;
        }
        return *this;
    }

    [[nodiscard]] bool valid() const noexcept {
        return handle != INVALID_HANDLE_VALUE && handle != nullptr;
    }
};

struct ScopedBcryptHash {
    BCRYPT_HASH_HANDLE handle = nullptr;

    ScopedBcryptHash() = default;
    ~ScopedBcryptHash() {
        if (handle) {
            BCryptDestroyHash(handle);
        }
    }

    ScopedBcryptHash(const ScopedBcryptHash&) = delete;
    ScopedBcryptHash& operator=(const ScopedBcryptHash&) = delete;
};

[[nodiscard]] std::wstring to_win32_open_path(std::string_view utf8_path) {
    std::wstring w = utf8_to_utf16(utf8_path);
    if (w.empty()) return w;

    if (w.rfind(L"\\\\?\\", 0) == 0 || w.rfind(L"\\\\.\\", 0) == 0) {
        return w;
    }
    if (w.size() > 240u) {
        for (wchar_t& ch : w) {
            if (ch == L'/') ch = L'\\';
        }
        if (w.rfind(L"\\\\", 0) == 0) {
            return L"\\\\?\\UNC\\" + w.substr(2);
        }
        if (w.size() >= 3u && w[1] == L':' && w[2] == L'\\') {
            return L"\\\\?\\" + w;
        }
    }
    return w;
}

[[nodiscard]] ScopedHandle open_file_for_hash(std::string_view utf8_path, u64 expected_logical_size) {
    const std::wstring wpath = to_win32_open_path(utf8_path);
    if (wpath.empty()) return ScopedHandle{};

    ScopedHandle h(CreateFileW(
        wpath.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_SEQUENTIAL_SCAN,
        nullptr));
    if (!h.valid()) return ScopedHandle{};

    LARGE_INTEGER fsz{};
    if (!GetFileSizeEx(h.handle, &fsz) ||
        fsz.QuadPart < 0 ||
        static_cast<u64>(fsz.QuadPart) != expected_logical_size) {
        return ScopedHandle{};
    }
    return h;
}

class BcryptSha256Context {
public:
    BcryptSha256Context() {
        NTSTATUS st = BCryptOpenAlgorithmProvider(&alg_, BCRYPT_SHA256_ALGORITHM, nullptr, 0);
        if (!BCRYPT_SUCCESS(st) || !alg_) {
            alg_ = nullptr;
            return;
        }
        DWORD obj_len = 0;
        DWORD cb = 0;
        st = BCryptGetProperty(
            alg_,
            BCRYPT_OBJECT_LENGTH,
            reinterpret_cast<PUCHAR>(&obj_len),
            sizeof(obj_len),
            &cb,
            0);
        if (!BCRYPT_SUCCESS(st) || obj_len == 0) {
            BCryptCloseAlgorithmProvider(alg_, 0);
            alg_ = nullptr;
            return;
        }
        hash_obj_.resize(obj_len);
        partial_buf_.resize(static_cast<size_t>(kPartialWindowBytes));
    }

    ~BcryptSha256Context() {
        if (alg_) {
            BCryptCloseAlgorithmProvider(alg_, 0);
            alg_ = nullptr;
        }
    }

    BcryptSha256Context(const BcryptSha256Context&) = delete;
    BcryptSha256Context& operator=(const BcryptSha256Context&) = delete;

    [[nodiscard]] bool is_valid() const noexcept { return alg_ != nullptr; }

    [[nodiscard]] bool compute_partial(
        HANDLE h,
        u64 file_size,
        std::array<u8, 32>& out,
        bool& hashed_entire_file,
        const std::atomic<bool>* cancel_flag) {

        hashed_entire_file = false;
        if (!alg_ || h == INVALID_HANDLE_VALUE || is_cancelled(cancel_flag)) {
            return false;
        }

        ScopedBcryptHash hash;
        if (!create_hash(hash)) return false;

        if (file_size <= kPartialWindowBytes * 3ULL) {
            if (!stream_entire_file(h, hash.handle, file_size, partial_buf_, cancel_flag)) {
                return false;
            }
            if (!finish_hash(hash.handle, out)) return false;
            hashed_entire_file = true;
            return true;
        }

        const u64 mid_offset  = (file_size / 2ULL) - (kPartialWindowBytes / 2ULL);
        const u64 tail_offset = file_size - kPartialWindowBytes;
        const std::array<u64, 3> offsets = { 0ULL, mid_offset, tail_offset };

        for (u64 off : offsets) {
            if (is_cancelled(cancel_flag)) return false;
            if (!seek_to(h, off)) return false;
            if (!read_exact(h, partial_buf_.data(), static_cast<DWORD>(kPartialWindowBytes))) {
                return false;
            }
            if (!BCRYPT_SUCCESS(BCryptHashData(
                    hash.handle,
                    partial_buf_.data(),
                    static_cast<ULONG>(kPartialWindowBytes),
                    0))) {
                return false;
            }
        }
        return finish_hash(hash.handle, out);
    }

    [[nodiscard]] bool compute_full(
        HANDLE h,
        u64 file_size,
        std::vector<u8>& io_buf,
        std::array<u8, 32>& out,
        const std::atomic<bool>* cancel_flag) {

        if (!alg_ || h == INVALID_HANDLE_VALUE || io_buf.empty() || is_cancelled(cancel_flag)) {
            return false;
        }

        ScopedBcryptHash hash;
        if (!create_hash(hash)) return false;

        if (!stream_entire_file(h, hash.handle, file_size, io_buf, cancel_flag)) {
            return false;
        }
        return finish_hash(hash.handle, out);
    }

private:
    bool create_hash(ScopedBcryptHash& out_hash) {
        const NTSTATUS st = BCryptCreateHash(
            alg_,
            &out_hash.handle,
            hash_obj_.data(),
            static_cast<ULONG>(hash_obj_.size()),
            nullptr,
            0,
            0);
        if (!BCRYPT_SUCCESS(st) || !out_hash.handle) {
            out_hash.handle = nullptr;
            return false;
        }
        return true;
    }

    static bool finish_hash(BCRYPT_HASH_HANDLE hHash, std::array<u8, 32>& out) noexcept {
        const NTSTATUS st = BCryptFinishHash(
            hHash, out.data(), static_cast<ULONG>(out.size()), 0);
        return BCRYPT_SUCCESS(st);
    }

    static bool seek_to(HANDLE h, u64 offset) noexcept {
        LARGE_INTEGER li{};
        li.QuadPart = static_cast<LONGLONG>(offset);
        return SetFilePointerEx(h, li, nullptr, FILE_BEGIN) != 0;
    }

    static bool read_exact(HANDLE h, u8* dst, DWORD bytes_to_read) noexcept {
        DWORD total = 0;
        while (total < bytes_to_read) {
            DWORD got = 0;
            if (!ReadFile(h, dst + total, bytes_to_read - total, &got, nullptr) || got == 0) {
                return false;
            }
            total += got;
        }
        return true;
    }

    static bool stream_entire_file(
        HANDLE h,
        BCRYPT_HASH_HANDLE hHash,
        u64 expected_size,
        std::vector<u8>& buf,
        const std::atomic<bool>* cancel_flag) {

        if (!seek_to(h, 0ULL)) return false;

        u64 total_read = 0;
        const DWORD chunk_cap = static_cast<DWORD>(
            std::min<size_t>(buf.size(), static_cast<size_t>(0x40000000u)));
        for (;;) {
            if (is_cancelled(cancel_flag)) return false;
            DWORD got = 0;
            if (!ReadFile(h, buf.data(), chunk_cap, &got, nullptr)) {
                return false;
            }
            if (got == 0) break;
            total_read += got;
            if (total_read > expected_size) return false;
            if (!BCRYPT_SUCCESS(BCryptHashData(hHash, buf.data(), got, 0))) {
                return false;
            }
        }
        return total_read == expected_size;
    }

    BCRYPT_ALG_HANDLE alg_ = nullptr;
    std::vector<u8>   hash_obj_;
    std::vector<u8>   partial_buf_;
};

struct SizeHashKey {
    u64                logical_size = 0;
    std::array<u8, 32> hash{};

    bool operator==(const SizeHashKey& other) const noexcept {
        return logical_size == other.logical_size && hash == other.hash;
    }
};

struct SizeHashKeyHasher {
    size_t operator()(const SizeHashKey& k) const noexcept {
        u64 h1 = 0;
        std::memcpy(&h1, k.hash.data(), sizeof(h1));
        const u64 h2 = k.logical_size * 0x9E3779B97F4A7C15ULL;
        const u64 mixed = h1 ^ (h2 + (h1 << 6) + (h1 >> 2));
        return static_cast<size_t>(mixed);
    }
};

struct HashSlot {
    std::array<u8, 32> hash{};
    bool               valid              = false;
    bool               hashed_entire_file = false;
};

using SizeHashBucketMap = std::unordered_map<SizeHashKey, std::vector<size_t>, SizeHashKeyHasher>;

[[nodiscard]] SizeHashBucketMap group_valid_hashes(
    const std::vector<DuplicateCandidate>& candidates,
    const std::vector<size_t>& work,
    const std::vector<HashSlot>& results) {

    SizeHashBucketMap buckets;
    buckets.reserve(work.size() / 2u + 4u);
    for (size_t w_idx = 0; w_idx < work.size(); ++w_idx) {
        if (!results[w_idx].valid) continue;
        const size_t cand_idx = work[w_idx];
        const SizeHashKey key{ candidates[cand_idx].logical_size, results[w_idx].hash };
        buckets[key].push_back(cand_idx);
    }
    return buckets;
}

[[nodiscard]] DuplicateGroup make_duplicate_group(
    const std::array<u8, 32>& sha256,
    u64 logical_size,
    const std::vector<DuplicateCandidate>& candidates,
    const std::vector<size_t>& member_indices) {

    DuplicateGroup grp;
    grp.sha256 = sha256;
    grp.logical_size = logical_size;
    grp.node_ids.reserve(member_indices.size());

    u64 sum_alloc = 0;
    u64 max_alloc = 0;
    for (size_t idx : member_indices) {
        const DuplicateCandidate& c = candidates[idx];
        grp.node_ids.push_back(c.node_id);
        sum_alloc += c.allocated_size;
        if (c.allocated_size > max_alloc) {
            max_alloc = c.allocated_size;
        }
    }
    std::sort(grp.node_ids.begin(), grp.node_ids.end());
    grp.allocated_size = max_alloc;
    grp.wasted_bytes = (sum_alloc > max_alloc) ? (sum_alloc - max_alloc) : 0ULL;
    return grp;
}

template <typename WorkerFn>
bool run_parallel_stage(
    u32 stage,
    const std::vector<size_t>& work,
    u32 max_threads,
    const DuplicateProgressCb& progress_cb,
    const std::atomic<bool>* cancel_flag,
    std::mutex& cb_mtx,
    WorkerFn&& worker_fn) {

    const u64 total = static_cast<u64>(work.size());
    if (total == 0) return !is_cancelled(cancel_flag);

    if (progress_cb) {
        std::lock_guard<std::mutex> lk(cb_mtx);
        progress_cb(DuplicateProgress{ stage, 0ULL, total });
    }
    if (is_cancelled(cancel_flag)) return false;

    std::atomic<size_t> next_idx{ 0 };
    std::atomic<u64> processed{ 0 };
    u64 max_reported = 0;
    const u64 report_step = std::max<u64>(1ULL, total / 100ULL);

    auto thread_proc = [&]() {
        BcryptSha256Context ctx;
        if (!ctx.is_valid()) return;
        std::vector<u8> io_buf;

        for (;;) {
            if (is_cancelled(cancel_flag)) break;
            const size_t w_idx = next_idx.fetch_add(1, std::memory_order_relaxed);
            if (w_idx >= work.size()) break;

            worker_fn(ctx, io_buf, w_idx);

            const u64 done = processed.fetch_add(1, std::memory_order_relaxed) + 1ULL;
            if (progress_cb && (done == total || (done % report_step) == 0ULL)) {
                std::lock_guard<std::mutex> lk(cb_mtx);
                const u64 cur = std::max(done, processed.load(std::memory_order_relaxed));
                if (cur > max_reported) {
                    max_reported = cur;
                    progress_cb(DuplicateProgress{ stage, cur, total });
                }
            }
        }
    };

    const u32 num_threads = compute_thread_count(max_threads, work.size());
    if (num_threads <= 1u) {
        thread_proc();
    } else {
        std::vector<std::thread> workers;
        workers.reserve(num_threads);
        for (u32 t = 0; t < num_threads; ++t) {
            workers.emplace_back(thread_proc);
        }
        for (std::thread& w : workers) {
            if (w.joinable()) w.join();
        }
    }

    if (is_cancelled(cancel_flag)) return false;
    if (progress_cb) {
        std::lock_guard<std::mutex> lk(cb_mtx);
        if (max_reported < total) {
            progress_cb(DuplicateProgress{ stage, total, total });
        }
    }
    return true;
}

} // namespace

std::vector<DuplicateCandidate> DuplicateFinder::collect_candidates(
    const DiskTree& tree,
    u64 min_file_size) {

    std::vector<DuplicateCandidate> out;
    const auto& file_ids = tree.files_by_size();
    out.reserve(std::min<size_t>(file_ids.size(), 16384u));

    for (u32 id : file_ids) {
        const DiskNode& n = tree.node(id);
        if (!n.is_alive() || n.is_dir() || n.is_hardlink() || n.is_system_meta() || n.is_virtual()) {
            continue;
        }
        if (n.logical_size < min_file_size || n.allocated_size == 0) {
            continue;
        }
        DuplicateCandidate cand;
        cand.node_id = id;
        cand.full_path = tree.get_full_path_str(id);
        cand.logical_size = n.logical_size;
        cand.allocated_size = n.allocated_size;
        cand.mtime = n.mtime;
        out.push_back(std::move(cand));
    }
    return out;
}

std::vector<DuplicateGroup> DuplicateFinder::find_duplicates(
    const std::vector<DuplicateCandidate>& candidates,
    const DuplicateSearchOptions& opts,
    const DuplicateProgressCb& progress_cb,
    const std::atomic<bool>* cancel_flag) {

    if (is_cancelled(cancel_flag) || candidates.size() < 2u) {
        return {};
    }

    std::mutex cb_mtx;
    auto emit_stage1 = [&](u64 done, u64 total) {
        if (!progress_cb) return;
        std::lock_guard<std::mutex> lk(cb_mtx);
        progress_cb(DuplicateProgress{ 1u, done, total });
    };

    // Stage 1: In-memory size bucketing
    const u64 cand_total = static_cast<u64>(candidates.size());
    emit_stage1(0ULL, cand_total);

    std::unordered_map<u64, std::vector<size_t>> size_buckets;
    size_buckets.reserve(candidates.size() / 2u + 8u);
    for (size_t i = 0; i < candidates.size(); ++i) {
        if (is_cancelled(cancel_flag)) return {};
        const u64 sz = candidates[i].logical_size;
        if (sz < opts.min_file_size) continue;
        size_buckets[sz].push_back(i);
    }

    std::vector<size_t> stage2_work;
    for (const auto& [sz, idxs] : size_buckets) {
        (void)sz;
        if (idxs.size() >= 2u) {
            stage2_work.insert(stage2_work.end(), idxs.begin(), idxs.end());
        }
    }
    emit_stage1(cand_total, cand_total);

    if (is_cancelled(cancel_flag) || stage2_work.size() < 2u) {
        return {};
    }

    // Stage 2: Parallel partial SHA-256 (head + mid + tail 64 KB windows; full hash if <= 192 KB)
    std::vector<HashSlot> s2_results(stage2_work.size());
    const bool s2_ok = run_parallel_stage(
        2u,
        stage2_work,
        opts.max_threads,
        progress_cb,
        cancel_flag,
        cb_mtx,
        [&](BcryptSha256Context& ctx, std::vector<u8>& /*io_buf*/, size_t w_idx) {
            const DuplicateCandidate& cand = candidates[stage2_work[w_idx]];
            const ScopedHandle h = open_file_for_hash(cand.full_path, cand.logical_size);
            if (!h.valid()) return;
            HashSlot slot;
            if (ctx.compute_partial(h.handle, cand.logical_size, slot.hash,
                                    slot.hashed_entire_file, cancel_flag)) {
                slot.valid = true;
                s2_results[w_idx] = slot;
            }
        });
    if (!s2_ok) return {};

    std::vector<DuplicateGroup> groups;
    std::vector<size_t> stage3_work;
    {
        const SizeHashBucketMap s2_buckets = group_valid_hashes(candidates, stage2_work, s2_results);
        for (const auto& [key, members] : s2_buckets) {
            if (members.size() < 2u) continue;
            if (key.logical_size <= kPartialWindowBytes * 3ULL) {
                groups.push_back(make_duplicate_group(key.hash, key.logical_size, candidates, members));
            } else {
                stage3_work.insert(stage3_work.end(), members.begin(), members.end());
            }
        }
    }

    // Stage 3: Parallel full streaming SHA-256 (1 MB chunks) for remaining partial collisions
    if (stage3_work.size() >= 2u) {
        std::vector<HashSlot> s3_results(stage3_work.size());
        const bool s3_ok = run_parallel_stage(
            3u,
            stage3_work,
            opts.max_threads,
            progress_cb,
            cancel_flag,
            cb_mtx,
            [&](BcryptSha256Context& ctx, std::vector<u8>& io_buf, size_t w_idx) {
                if (io_buf.empty()) {
                    io_buf.resize(static_cast<size_t>(kFullStreamChunkBytes));
                }
                const DuplicateCandidate& cand = candidates[stage3_work[w_idx]];
                const ScopedHandle h = open_file_for_hash(cand.full_path, cand.logical_size);
                if (!h.valid()) return;
                HashSlot slot;
                if (ctx.compute_full(h.handle, cand.logical_size, io_buf, slot.hash, cancel_flag)) {
                    slot.valid = true;
                    s3_results[w_idx] = slot;
                }
            });
        if (!s3_ok) return {};

        const SizeHashBucketMap s3_buckets = group_valid_hashes(candidates, stage3_work, s3_results);
        for (const auto& [key, members] : s3_buckets) {
            if (members.size() < 2u) continue;
            groups.push_back(make_duplicate_group(key.hash, key.logical_size, candidates, members));
        }
    }

    if (is_cancelled(cancel_flag)) return {};

    std::sort(groups.begin(), groups.end(),
              [](const DuplicateGroup& a, const DuplicateGroup& b) noexcept {
                  if (a.wasted_bytes != b.wasted_bytes) return a.wasted_bytes > b.wasted_bytes;
                  if (a.logical_size != b.logical_size) return a.logical_size > b.logical_size;
                  const u32 a_id = a.node_ids.empty() ? kInvalidId : a.node_ids[0];
                  const u32 b_id = b.node_ids.empty() ? kInvalidId : b.node_ids[0];
                  return a_id < b_id;
              });
    return groups;
}

} // namespace hs

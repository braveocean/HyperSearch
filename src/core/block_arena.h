#pragma once

#include "core/types.h"
#include "core/arena.h"
#include "core/pinyin.h"
#include "core/utf8.h"
#include "core/simd_search.h"

#include <algorithm>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace hs {

// 256-bit (32-byte aligned) lowercase bigram Bloom filter for 16-entry filename blocks.
// With MurmurHash3 fmix32 avalanche, avg saturation across 16 real-world filenames is only ~37%,
// skipping 99.8%-99.98% of blocks in ONE hardware AVX2 VPTEST instruction!
// Guarantees ZERO false negatives for any substring of length >= 2 (case-sensitive or insensitive).
struct Bloom256 {
    u64 w[4] = {};

    [[nodiscard]] inline bool empty() const noexcept {
        return (w[0] | w[1] | w[2] | w[3]) == 0ULL;
    }

    inline void clear() noexcept {
        w[0] = w[1] = w[2] = w[3] = 0ULL;
    }

    inline void merge(const Bloom256& other) noexcept {
        w[0] |= other.w[0];
        w[1] |= other.w[1];
        w[2] |= other.w[2];
        w[3] |= other.w[3];
    }

    inline void add_bigrams_nocase(std::string_view text) noexcept {
        if (text.size() < 2) return;
        u32 prev = static_cast<u8>(ascii_lower(text[0]));
        for (size_t i = 1; i < text.size(); ++i) {
            const u32 cur = static_cast<u8>(ascii_lower(text[i]));
            u32 h = (prev << 8) | cur;
            h *= 0x85EBCA6Bu;
            h ^= h >> 13;
            h *= 0xC2B2AE35u;
            h ^= h >> 16;
            const u32 bit = h & 255u;
            w[bit >> 6] |= (1ULL << (bit & 63));
            prev = cur;
        }
    }

    [[nodiscard]] inline bool contains_all(const Bloom256& q) const noexcept {
        return ((w[0] & q.w[0]) == q.w[0]) &&
               ((w[1] & q.w[1]) == q.w[1]) &&
               ((w[2] & q.w[2]) == q.w[2]) &&
               ((w[3] & q.w[3]) == q.w[3]);
    }
};
static_assert(sizeof(Bloom256) == 32, "Bloom256 must be exactly 32 bytes (1 AVX2 register)");

inline Bloom256 compute_bigram_bloom256_nocase(std::string_view text) noexcept {
    Bloom256 b{};
    b.add_bigrams_nocase(text);
    return b;
}

// 16-entry Front-Coded Compressed Name Arena with Per-Block 256-bit Bigram Bloom Filter.
// - Compresses sorted filenames ~2.8-3.1x in RAM (812 MB -> ~271 MB for 26.75M files!)
// - Eliminates per-entry name_off (4B) + name_len (2B) arrays (-168 MB!)
// - Entry 0 of every block is stored raw, enabling O(log(N/16)) binary search with ZERO decoding!
// - Per-block 256-bit Bloom fits in L3 cache (~51 MB for 26.75M files) and skips 99.9%+ of blocks via AVX2 VPTEST!
class BlockNameArena {
public:
    static constexpr u32 kBlockShift = 4;
    static constexpr u32 kBlockSize  = 1u << kBlockShift; // 16 entries per block
    static constexpr u32 kBlockMask  = kBlockSize - 1u;

    void clear() {
        data_.clear();
        block_off_.clear();
        block_bloom_.clear();
        count_ = 0;
    }

    void shrink_to_fit() {
        data_.shrink_to_fit();
        block_off_.shrink_to_fit();
        block_bloom_.shrink_to_fit();
    }

    [[nodiscard]] u32 entry_count() const noexcept { return count_; }
    [[nodiscard]] u32 block_count() const noexcept { return static_cast<u32>(block_bloom_.size()); }
    [[nodiscard]] size_t data_bytes() const noexcept { return data_.size(); }
    [[nodiscard]] const u8* data() const noexcept { return data_.data(); }
    [[nodiscard]] const u64* block_offsets() const noexcept { return block_off_.data(); }
    [[nodiscard]] const Bloom256* block_blooms() const noexcept { return block_bloom_.data(); }

    [[nodiscard]] size_t memory_bytes() const noexcept {
        return data_.capacity() +
               block_off_.capacity() * sizeof(u64) +
               block_bloom_.capacity() * sizeof(Bloom256);
    }

    // Raw accessors for zero-decode DbPersistence v2 serialization/deserialization
    std::vector<u8>&       raw_data_mut() noexcept { return data_; }
    std::vector<u64>&      raw_block_off_mut() noexcept { return block_off_; }
    std::vector<Bloom256>& raw_block_bloom_mut() noexcept { return block_bloom_; }
    const std::vector<u8>&       raw_data() const noexcept { return data_; }
    const std::vector<u64>&      raw_block_off() const noexcept { return block_off_; }
    const std::vector<Bloom256>& raw_block_bloom() const noexcept { return block_bloom_; }
    void set_entry_count(u32 n) noexcept { count_ = n; }

    // Incremental sequential builder for encoding a contiguous range of filenames into blocks.
    struct Builder {
        std::vector<u8>       data;
        std::vector<u64>      block_off;
        std::vector<Bloom256> block_bloom;
        u32                   count = 0;
        Bloom256              cur_bloom{};
        std::string           prev;

        void reserve(u32 expected_entries, size_t expected_compressed_bytes = 0) {
            const u32 nb = (expected_entries + kBlockSize - 1u) >> kBlockShift;
            block_off.reserve(nb + 1);
            block_bloom.reserve(nb);
            data.reserve(expected_compressed_bytes ? expected_compressed_bytes
                                                   : (static_cast<size_t>(expected_entries) * 12 + 4096));
            prev.reserve(256);
        }

        inline void append(std::string_view name) {
            const u32 slot = count & kBlockMask;
            if (slot == 0) {
                if (count > 0) {
                    block_bloom.push_back(cur_bloom);
                }
                block_off.push_back(data.size());
                cur_bloom.clear();
                cur_bloom.add_bigrams_nocase(name);
                encode_len(name.size());
                if (!name.empty()) {
                    const size_t off = data.size();
                    data.resize(off + name.size());
                    std::memcpy(data.data() + off, name.data(), name.size());
                }
            } else {
                cur_bloom.add_bigrams_nocase(name);
                const size_t max_p = std::min<size_t>({ prev.size(), name.size(), 255u });
                size_t shared = 0;
                while (shared < max_p && prev[shared] == name[shared]) ++shared;
                const size_t slen = name.size() - shared;
                data.push_back(static_cast<u8>(shared));
                encode_len(slen);
                if (slen > 0) {
                    const size_t off = data.size();
                    data.resize(off + slen);
                    std::memcpy(data.data() + off, name.data() + shared, slen);
                }
            }
            prev.assign(name.data(), name.size());
            ++count;
        }

        void finish(BlockNameArena& out) {
            if (count > 0) {
                block_bloom.push_back(cur_bloom);
                block_off.push_back(data.size());
            }
            out.data_        = std::move(data);
            out.block_off_   = std::move(block_off);
            out.block_bloom_ = std::move(block_bloom);
            out.count_       = count;
        }

    private:
        inline void encode_len(size_t len) {
            if (len < 255u) {
                data.push_back(static_cast<u8>(len));
            } else {
                const u16 l16 = static_cast<u16>(std::min<size_t>(len, 65535u));
                data.push_back(0xFFu);
                data.push_back(static_cast<u8>(l16 & 0xFFu));
                data.push_back(static_cast<u8>(l16 >> 8));
            }
        }
    };

    // Merge multiple independently-built chunk Builders (each aligned to kBlockSize except last!)
    static void merge_builders(std::vector<Builder>& chunks, BlockNameArena& out) {
        size_t total_data = 0;
        size_t total_blocks = 0;
        u32 total_entries = 0;
        for (auto& c : chunks) {
            if (c.count == 0) continue;
            c.block_bloom.push_back(c.cur_bloom);
            total_data += c.data.size();
            total_blocks += c.block_bloom.size();
            total_entries += c.count;
        }

        out.data_.clear();
        out.block_off_.clear();
        out.block_bloom_.clear();
        out.data_.reserve(total_data);
        out.block_off_.reserve(total_blocks + 1);
        out.block_bloom_.reserve(total_blocks);

        u64 base_off = 0;
        for (auto& c : chunks) {
            if (c.count == 0) continue;
            for (u64 off : c.block_off) {
                out.block_off_.push_back(base_off + off);
            }
            out.block_bloom_.insert(out.block_bloom_.end(), c.block_bloom.begin(), c.block_bloom.end());
            out.data_.insert(out.data_.end(), c.data.begin(), c.data.end());
            base_off += c.data.size();
            // Free chunk memory immediately to minimize peak RAM
            std::vector<u8>().swap(c.data);
            std::vector<u64>().swap(c.block_off);
            std::vector<Bloom256>().swap(c.block_bloom);
        }
        if (total_entries > 0) {
            out.block_off_.push_back(out.data_.size());
        }
        out.count_ = total_entries;
    }

    // Zero-decoding access to Entry 0 of block `b` (stored raw at block_off_[b]).
    [[nodiscard]] inline std::string_view block_first_entry(u32 b) const noexcept {
        const u8* p = data_.data() + block_off_[b];
        const u32 len = read_len(p);
        return std::string_view(reinterpret_cast<const char*>(p), len);
    }

    // Random-access decode of a single entry into caller's stack buffer (fast path <= buf_cap).
    [[nodiscard]] inline std::string_view get_entry_buf(u32 idx, char* buf, size_t buf_cap) const noexcept {
        if (idx >= count_ || buf_cap == 0) return {};
        const u32 b = idx >> kBlockShift;
        const u32 target = idx & kBlockMask;
        const u8* p = data_.data() + block_off_[b];

        u32 cur_len = read_len(p);
        const u32 copy0 = static_cast<u32>(std::min<size_t>(cur_len, buf_cap));
        if (copy0 > 0) std::memcpy(buf, p, copy0);
        p += cur_len;
        cur_len = copy0;

        for (u32 s = 1; s <= target; ++s) {
            const u32 sh = *p++;
            const u32 slen = read_len(p);
            const u32 eff_sh = static_cast<u32>(std::min<size_t>(sh, buf_cap));
            const u32 max_s  = static_cast<u32>(buf_cap - eff_sh);
            const u32 copy_s = std::min(slen, max_s);
            if (copy_s > 0) std::memcpy(buf + eff_sh, p, copy_s);
            p += slen;
            cur_len = eff_sh + copy_s;
        }
        return std::string_view(buf, cur_len);
    }

    // Random-access decode into std::string (never truncates even for >1024-byte paths).
    void get_entry(u32 idx, std::string& out) const {
        out.clear();
        if (idx >= count_) return;
        const u32 b = idx >> kBlockShift;
        const u32 target = idx & kBlockMask;
        const u8* p = data_.data() + block_off_[b];

        u32 cur_len = read_len(p);
        out.assign(reinterpret_cast<const char*>(p), cur_len);
        p += cur_len;

        for (u32 s = 1; s <= target; ++s) {
            const u32 sh = *p++;
            const u32 slen = read_len(p);
            const size_t new_len = static_cast<size_t>(sh) + slen;
            if (out.size() < new_len) out.resize(new_len);
            if (slen > 0) std::memcpy(out.data() + sh, p, slen);
            out.resize(new_len);
            p += slen;
        }
    }

    // Decode all entries in block `b` into stack L1 buffer and invoke `fn(u32 idx, std::string_view name)`.
    template <typename Fn>
    inline void for_each_in_block(u32 b, Fn&& fn) const {
        const u32 base_idx = b << kBlockShift;
        if (base_idx >= count_) return;
        const u32 n = std::min<u32>(kBlockSize, count_ - base_idx);
        const u8* p = data_.data() + block_off_[b];

        char stack_buf[1024];
        std::string heap_buf;
        bool use_heap = false;
        u32 cur_len = read_len(p);

        if (cur_len <= sizeof(stack_buf)) {
            if (cur_len > 0) std::memcpy(stack_buf, p, cur_len);
            p += cur_len;
            fn(base_idx, std::string_view(stack_buf, cur_len));
        } else {
            use_heap = true;
            heap_buf.assign(reinterpret_cast<const char*>(p), cur_len);
            p += cur_len;
            fn(base_idx, std::string_view(heap_buf));
        }

        for (u32 s = 1; s < n; ++s) {
            const u32 sh = *p++;
            const u32 slen = read_len(p);
            const u32 total = sh + slen;
            if (!use_heap && total <= sizeof(stack_buf)) {
                if (slen > 0) std::memcpy(stack_buf + sh, p, slen);
                p += slen;
                cur_len = total;
                fn(base_idx + s, std::string_view(stack_buf, cur_len));
            } else {
                if (!use_heap) {
                    heap_buf.assign(stack_buf, std::min<u32>(cur_len, sh));
                    use_heap = true;
                }
                heap_buf.resize(total);
                if (slen > 0) std::memcpy(heap_buf.data() + sh, p, slen);
                p += slen;
                fn(base_idx + s, std::string_view(heap_buf));
            }
        }
    }

    // O(log N) binary search for first index i where compare_nocase_ascii(entry[i], key) >= 0.
    // Probing blocks requires ZERO decompression because entry 0 of each block is stored raw!
    [[nodiscard]] u32 lower_bound_nocase(std::string_view key) const noexcept {
        const u32 nb = block_count();
        if (nb == 0 || count_ == 0) return 0;

        // Binary search block first entries: find first block whose first entry >= key
        u32 lo = 0, hi = nb;
        while (lo < hi) {
            const u32 mid = lo + ((hi - lo) >> 1);
            if (compare_nocase_ascii(block_first_entry(mid), key) < 0) {
                lo = mid + 1;
            } else {
                hi = mid;
            }
        }
        // Key can either be inside block (lo - 1) or at entry 0 of block lo
        if (lo == 0) return 0;

        const u32 cand_b = lo - 1;
        u32 result = std::min<u32>(lo << kBlockShift, count_);
        bool found = false;
        for_each_in_block(cand_b, [&](u32 idx, std::string_view nm) {
            if (!found && compare_nocase_ascii(nm, key) >= 0) {
                result = idx;
                found = true;
            }
        });
        return result;
    }

private:
    static inline u32 read_len(const u8*& p) noexcept {
        const u8 b0 = *p++;
        if (b0 < 0xFFu) [[likely]] return b0;
        const u32 lo = p[0];
        const u32 hi = p[1];
        p += 2;
        return lo | (hi << 8);
    }

    std::vector<u8>       data_;
    std::vector<u64>      block_off_;
    std::vector<Bloom256> block_bloom_;
    u32                   count_ = 0;
};

// Ultra-Compact Sparse Pinyin Index (v3): stores ONLY (entry_id, u32 char_mask) for entries
// containing CJK characters (~0.25% of entries = 0.56 MB on 29.3M-entry DBs, down from 3.4 MB!).
// Zero string storage; supports full Pinyin, initial Pinyin, polyphones, and runtime-toggleable
// fuzzy Pinyin via zero-false-negative FuzzyCharFilter prefiltering (~0.02 ms over 70K CJK entries).
class PinyinIndex {
public:
    void clear() {
        entry_ids_.clear();
        char_masks_.clear();
        sorted_count_ = 0;
    }

    void shrink_to_fit() {
        entry_ids_.shrink_to_fit();
        char_masks_.shrink_to_fit();
    }

    // Append entry in strictly increasing entry_id order (during bulk build / load)
    void append_sorted(u32 entry_id, u32 char_mask) {
        if (char_mask == 0) return;
        entry_ids_.push_back(entry_id);
        char_masks_.push_back(char_mask);
        sorted_count_ = static_cast<u32>(entry_ids_.size());
    }

    // Append/update entry dynamically (live USN / rename). char_mask == 0 clears previous entry.
    void set_dynamic(u32 entry_id, u32 char_mask) {
        for (size_t i = sorted_count_; i < entry_ids_.size(); ++i) {
            if (entry_ids_[i] == entry_id) {
                char_masks_[i] = char_mask;
                return;
            }
        }
        if (entry_ids_.size() == sorted_count_ &&
            (sorted_count_ == 0 || entry_id > entry_ids_.back())) {
            if (char_mask != 0) {
                entry_ids_.push_back(entry_id);
                char_masks_.push_back(char_mask);
                sorted_count_ = static_cast<u32>(entry_ids_.size());
            }
            return;
        }
        auto it = std::lower_bound(entry_ids_.begin(), entry_ids_.begin() + sorted_count_, entry_id);
        if (it != entry_ids_.begin() + sorted_count_ && *it == entry_id) {
            const size_t pos = static_cast<size_t>(it - entry_ids_.begin());
            char_masks_[pos] = char_mask;
            return;
        }
        if (char_mask != 0) {
            entry_ids_.push_back(entry_id);
            char_masks_.push_back(char_mask);
        }
    }

    [[nodiscard]] u32 find_mask(u32 entry_id) const noexcept {
        if (entry_ids_.empty()) return 0u;
        for (size_t i = entry_ids_.size(); i-- > sorted_count_;) {
            if (entry_ids_[i] == entry_id) return char_masks_[i];
        }
        if (sorted_count_ == 0) return 0u;
        auto it = std::lower_bound(entry_ids_.begin(), entry_ids_.begin() + sorted_count_, entry_id);
        if (it != entry_ids_.begin() + sorted_count_ && *it == entry_id) {
            return char_masks_[static_cast<size_t>(it - entry_ids_.begin())];
        }
        return 0u;
    }

    // Ultra-fast L2-cache bitmask scan over CJK-only entries (~0.02 ms for 70K entries!).
    // Invokes `on_hit(u32 entry_id)` for every entry passing `filter` (zero false negatives).
    template <typename Fn>
    void for_each_candidate(const FuzzyCharFilter& filter, Fn&& on_hit) const {
        const size_t n = entry_ids_.size();
        if (n == 0) return;
        const u32* ids   = entry_ids_.data();
        const u32* masks = char_masks_.data();
        if (filter.any_count == 0) {
            const u32 req = filter.exact_req_mask;
            for (size_t k = 0; k < n; ++k) {
                const u32 m = masks[k];
                if (m != 0 && (m & req) == req) {
                    on_hit(ids[k]);
                }
            }
        } else {
            for (size_t k = 0; k < n; ++k) {
                const u32 m = masks[k];
                if (m != 0 && filter.passes(m)) {
                    on_hit(ids[k]);
                }
            }
        }
    }

    [[nodiscard]] u32 count() const noexcept { return static_cast<u32>(entry_ids_.size()); }
    [[nodiscard]] bool empty() const noexcept { return entry_ids_.empty(); }
    [[nodiscard]] size_t memory_bytes() const noexcept {
        return entry_ids_.capacity() * sizeof(u32) +
               char_masks_.capacity() * sizeof(u32);
    }

    std::vector<u32>& entry_ids_mut() noexcept { return entry_ids_; }
    std::vector<u32>& char_masks_mut() noexcept { return char_masks_; }
    const std::vector<u32>& entry_ids() const noexcept { return entry_ids_; }
    const std::vector<u32>& char_masks() const noexcept { return char_masks_; }
    void set_sorted_count(u32 c) noexcept { sorted_count_ = c; }

private:
    std::vector<u32> entry_ids_;
    std::vector<u32> char_masks_;
    u32              sorted_count_ = 0;
};

} // namespace hs

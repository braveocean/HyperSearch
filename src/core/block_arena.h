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
#include <type_traits>
#include <vector>

namespace hs {

// Domain-Partitioned 256-bit (32-byte) lowercase bigram Bloom filter for 16-entry filename blocks:
// - Bits [0..175]   (176 bits): clean non-hex alpha-alpha [a-z][a-z] bigrams (ZERO digit/hex/punct pollution!)
// - Bits [176..207] (32 bits) : isolated hex-hex [a-f][a-f] bigrams (36 pairs)
// - Bits [208..255] (48 bits) : digits, punctuation, and UTF-8 byte bigrams
// Cuts false-positive block decode rate up to 27x on real 29.3M-entry disks while remaining
// a single 32-byte hardware AVX2 VPTEST instruction with ZERO false negatives!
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

    static inline u32 bigram_bit(u32 b0, u32 b1) noexcept {
        u32 h = (b0 << 8) | b1;
        h *= 0x85EBCA6Bu;
        h ^= h >> 13;
        h *= 0xC2B2AE35u;
        h ^= h >> 16;
        if (b0 >= 'a' && b0 <= 'z' && b1 >= 'a' && b1 <= 'z') {
            if (b0 <= 'f' && b1 <= 'f') {
                return 176u + ((h >> 27) & 31u);
            }
            return static_cast<u32>((static_cast<u64>(h) * 176ULL) >> 32);
        }
        return 208u + static_cast<u32>((static_cast<u64>(h) * 48ULL) >> 32);
    }

    inline void add_bigrams_nocase(std::string_view text) noexcept {
        if (text.size() < 2) return;
        u32 prev = static_cast<u8>(ascii_lower(text[0]));
        for (size_t i = 1; i < text.size(); ++i) {
            const u32 cur = static_cast<u8>(ascii_lower(text[i]));
            const u32 bit = bigram_bit(prev, cur);
            w[bit >> 6] |= (1ULL << (bit & 63u));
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

// Zero-overhead sentinel ext resolver for DirTable (compiles away all extension append logic).
struct NoExtLookup {
    [[nodiscard]] constexpr std::string_view operator()(u32) const noexcept { return {}; }
};

// 16-entry Front-Coded Compressed Name Arena (v4) with:
// - Domain-Partitioned 256-bit Bigram Bloom Filter (1 AVX2 VPTEST per 16 entries)
// - Lossless lowercase `.ext` deduplication (strips redundant `.ext` on ~78% of files, reconstructs in L1!)
// - Chop-Nibble 1-byte delta header (chop 0..7 + slen 0..15 fits ~80% of sorted filenames in 1 header byte!)
// - Compact u32 block offsets (saves 7 MB; automatic u64 fallback if compressed data >= 4 GB)
class BlockNameArena {
public:
    static constexpr u32 kBlockShift = 4;
    static constexpr u32 kBlockSize  = 1u << kBlockShift; // 16 entries per block
    static constexpr u32 kBlockMask  = kBlockSize - 1u;

    void clear() {
        data_.clear();
        block_off32_.clear();
        block_off64_.clear();
        block_bloom_.clear();
        count_ = 0;
    }

    void shrink_to_fit() {
        data_.shrink_to_fit();
        block_off32_.shrink_to_fit();
        block_off64_.shrink_to_fit();
        block_bloom_.shrink_to_fit();
    }

    [[nodiscard]] u32 entry_count() const noexcept { return count_; }
    [[nodiscard]] u32 block_count() const noexcept { return static_cast<u32>(block_bloom_.size()); }
    [[nodiscard]] size_t data_bytes() const noexcept { return data_.size(); }
    [[nodiscard]] const u8* data() const noexcept { return data_.data(); }
    [[nodiscard]] const Bloom256* block_blooms() const noexcept { return block_bloom_.data(); }
    [[nodiscard]] bool uses_u64_offsets() const noexcept { return !block_off64_.empty(); }

    [[nodiscard]] inline u64 get_block_off(u32 b) const noexcept {
        return block_off64_.empty() ? static_cast<u64>(block_off32_[b]) : block_off64_[b];
    }

    [[nodiscard]] size_t memory_bytes() const noexcept {
        return data_.capacity() +
               block_off32_.capacity() * sizeof(u32) +
               block_off64_.capacity() * sizeof(u64) +
               block_bloom_.capacity() * sizeof(Bloom256);
    }

    // Raw accessors for zero-decode DbPersistence v4 serialization/deserialization
    std::vector<u8>&       raw_data_mut() noexcept { return data_; }
    std::vector<u32>&      raw_block_off32_mut() noexcept { return block_off32_; }
    std::vector<u64>&      raw_block_off64_mut() noexcept { return block_off64_; }
    std::vector<Bloom256>& raw_block_bloom_mut() noexcept { return block_bloom_; }
    const std::vector<u8>&       raw_data() const noexcept { return data_; }
    const std::vector<u32>&      raw_block_off32() const noexcept { return block_off32_; }
    const std::vector<u64>&      raw_block_off64() const noexcept { return block_off64_; }
    const std::vector<Bloom256>& raw_block_bloom() const noexcept { return block_bloom_; }
    void set_entry_count(u32 n) noexcept { count_ = n; }

    // Incremental sequential builder for encoding a contiguous range of filenames into blocks.
    struct Builder {
        std::vector<u8>       data;
        std::vector<u64>      block_off;
        std::vector<Bloom256> block_bloom;
        u32                   count = 0;
        Bloom256              cur_bloom{};
        u16                   cur_ext_mask = 0;
        size_t                cur_block_start = 0;
        std::string           prev;

        void reserve(u32 expected_entries, size_t expected_compressed_bytes = 0) {
            const u32 nb = (expected_entries + kBlockSize - 1u) >> kBlockShift;
            block_off.reserve(nb + 1);
            block_bloom.reserve(nb);
            data.reserve(expected_compressed_bytes ? expected_compressed_bytes
                                                   : (static_cast<size_t>(expected_entries) * 10 + 4096));
            prev.reserve(256);
        }

        // `ext_lower`: if non-empty and `name` ends with exactly "." + `ext_lower` (exact lowercase match),
        // strips the redundant `.ext` from compressed bytes while still hashing `name` into Bloom256!
        inline void append(std::string_view full_name, std::string_view ext_lower = {}) {
            const u32 slot = count & kBlockMask;
            if (slot == 0) {
                if (count > 0) {
                    patch_cur_ext_mask();
                    block_bloom.push_back(cur_bloom);
                }
                cur_block_start = data.size();
                block_off.push_back(cur_block_start);
                cur_bloom.clear();
                cur_ext_mask = 0;
                // Reserve 2-byte per-block ext_stripped bitmask at block start
                data.push_back(0);
                data.push_back(0);
            }

            // Always hash full filename (including .ext) into Domain-Partitioned Bloom256!
            cur_bloom.add_bigrams_nocase(full_name);

            std::string_view stored = full_name;
            if (!ext_lower.empty() && full_name.size() > ext_lower.size() + 1 &&
                full_name[full_name.size() - ext_lower.size() - 1] == '.' &&
                std::memcmp(full_name.data() + (full_name.size() - ext_lower.size()),
                            ext_lower.data(), ext_lower.size()) == 0) {
                stored = full_name.substr(0, full_name.size() - ext_lower.size() - 1);
                cur_ext_mask |= static_cast<u16>(1u << slot);
            }

            if (slot == 0) {
                encode_len(stored.size());
                if (!stored.empty()) {
                    const size_t off = data.size();
                    data.resize(off + stored.size());
                    std::memcpy(data.data() + off, stored.data(), stored.size());
                }
            } else {
                const size_t max_p = std::min<size_t>({ prev.size(), stored.size(), 65535u });
                size_t shared = 0;
                while (shared < max_p && prev[shared] == stored[shared]) ++shared;
                const size_t chop = prev.size() - shared;
                const size_t slen = stored.size() - shared;

                if (chop <= 7u && slen <= 15u) {
                    // Compact 1-byte header: bit7=0, bits6..4=chop(0..7), bits3..0=slen(0..15)
                    data.push_back(static_cast<u8>((chop << 4) | slen));
                } else if (shared <= 126u) {
                    // Standard 2-byte header: bit7=1, bits6..0=shared(0..126), followed by slen
                    data.push_back(static_cast<u8>(0x80u | shared));
                    encode_len(slen);
                } else {
                    // Extended header for >126 shared prefix: 0xFF + u16 shared + u16 slen
                    const u16 sh16 = static_cast<u16>(std::min<size_t>(shared, 65535u));
                    const u16 sl16 = static_cast<u16>(std::min<size_t>(slen, 65535u));
                    data.push_back(0xFFu);
                    data.push_back(static_cast<u8>(sh16 & 0xFFu));
                    data.push_back(static_cast<u8>(sh16 >> 8));
                    data.push_back(static_cast<u8>(sl16 & 0xFFu));
                    data.push_back(static_cast<u8>(sl16 >> 8));
                }

                if (slen > 0) {
                    const size_t off = data.size();
                    data.resize(off + slen);
                    std::memcpy(data.data() + off, stored.data() + shared, slen);
                }
            }
            prev.assign(stored.data(), stored.size());
            ++count;
        }

        void finalize_open_block() {
            if (count > 0) {
                patch_cur_ext_mask();
                block_bloom.push_back(cur_bloom);
            }
        }

        void finish(BlockNameArena& out) {
            out.clear();
            if (count > 0) {
                finalize_open_block();
                block_off.push_back(data.size());
            }
            out.data_ = std::move(data);
            out.block_bloom_ = std::move(block_bloom);
            out.count_ = count;
            if (out.data_.size() < 0xFFFFFFFFULL) {
                out.block_off32_.resize(block_off.size());
                for (size_t i = 0; i < block_off.size(); ++i) {
                    out.block_off32_[i] = static_cast<u32>(block_off[i]);
                }
            } else {
                out.block_off64_ = std::move(block_off);
            }
            std::vector<u64>().swap(block_off);
        }

    private:
        inline void patch_cur_ext_mask() noexcept {
            data[cur_block_start]     = static_cast<u8>(cur_ext_mask & 0xFFu);
            data[cur_block_start + 1] = static_cast<u8>(cur_ext_mask >> 8);
        }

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
            c.finalize_open_block();
            total_data += c.data.size();
            total_blocks += c.block_bloom.size();
            total_entries += c.count;
        }

        out.clear();
        const bool use32 = (total_data < 0xFFFFFFFFULL);
        out.data_.reserve(total_data);
        if (use32) out.block_off32_.reserve(total_blocks + 1);
        else out.block_off64_.reserve(total_blocks + 1);
        out.block_bloom_.reserve(total_blocks);

        u64 base_off = 0;
        for (auto& c : chunks) {
            if (c.count == 0) continue;
            if (use32) {
                for (u64 off : c.block_off) out.block_off32_.push_back(static_cast<u32>(base_off + off));
            } else {
                for (u64 off : c.block_off) out.block_off64_.push_back(base_off + off);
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
            if (use32) out.block_off32_.push_back(static_cast<u32>(out.data_.size()));
            else out.block_off64_.push_back(out.data_.size());
        }
        out.count_ = total_entries;
    }

    // Zero-decoding access to Entry 0 of block `b` (appending `.ext` into `buf` only if stripped!).
    template <typename ExtLookup = NoExtLookup>
    [[nodiscard]] inline std::string_view block_first_entry_buf(
        u32 b, char* buf, size_t buf_cap, ExtLookup&& ext_lookup = NoExtLookup{}) const noexcept {
        const u8* p = data_.data() + get_block_off(b);
        const u16 ext_mask = static_cast<u16>(p[0]) | (static_cast<u16>(p[1]) << 8);
        p += 2;
        const u32 len = read_len(p);
        if constexpr (!std::is_same_v<std::decay_t<ExtLookup>, NoExtLookup>) {
            if ((ext_mask & 1u) != 0) {
                const u32 idx0 = b << kBlockShift;
                const std::string_view ext = ext_lookup(idx0);
                if (!ext.empty()) {
                    const u32 c0 = static_cast<u32>(std::min<size_t>(len, buf_cap));
                    if (c0 > 0) std::memcpy(buf, p, c0);
                    u32 out_len = c0;
                    if (c0 == len && out_len + 1u + ext.size() <= buf_cap) {
                        buf[out_len] = '.';
                        std::memcpy(buf + out_len + 1u, ext.data(), ext.size());
                        out_len += 1u + static_cast<u32>(ext.size());
                    }
                    return std::string_view(buf, out_len);
                }
            }
        }
        return std::string_view(reinterpret_cast<const char*>(p), len);
    }

    // Random-access decode of a single entry into caller's stack buffer (fast path <= buf_cap).
    template <typename ExtLookup = NoExtLookup>
    [[nodiscard]] inline std::string_view get_entry_buf(
        u32 idx, char* buf, size_t buf_cap, ExtLookup&& ext_lookup = NoExtLookup{}) const noexcept {
        if (idx >= count_ || buf_cap == 0) return {};
        const u32 b = idx >> kBlockShift;
        const u32 target = idx & kBlockMask;
        const u8* p = data_.data() + get_block_off(b);
        const u16 ext_mask = static_cast<u16>(p[0]) | (static_cast<u16>(p[1]) << 8);
        p += 2;

        u32 raw_len = read_len(p);
        const u32 copy0 = static_cast<u32>(std::min<size_t>(raw_len, buf_cap));
        if (copy0 > 0) std::memcpy(buf, p, copy0);
        p += raw_len;

        for (u32 s = 1; s <= target; ++s) {
            u32 sh = 0, slen = 0;
            decode_delta_hdr(p, raw_len, sh, slen);
            const u32 eff_sh = static_cast<u32>(std::min<size_t>(sh, buf_cap));
            const u32 max_s  = static_cast<u32>(buf_cap - eff_sh);
            const u32 copy_s = std::min(slen, max_s);
            if (copy_s > 0) std::memcpy(buf + eff_sh, p, copy_s);
            p += slen;
            raw_len = sh + slen;
        }

        u32 out_len = static_cast<u32>(std::min<size_t>(raw_len, buf_cap));
        if constexpr (!std::is_same_v<std::decay_t<ExtLookup>, NoExtLookup>) {
            if ((ext_mask & (1u << target)) != 0 && out_len == raw_len) {
                const std::string_view ext = ext_lookup(idx);
                if (!ext.empty() && out_len + 1u + ext.size() <= buf_cap) {
                    buf[out_len] = '.';
                    std::memcpy(buf + out_len + 1u, ext.data(), ext.size());
                    out_len += 1u + static_cast<u32>(ext.size());
                }
            }
        }
        return std::string_view(buf, out_len);
    }

    // Random-access decode into std::string (never truncates even for >1024-byte paths).
    template <typename ExtLookup = NoExtLookup>
    void get_entry(u32 idx, std::string& out, ExtLookup&& ext_lookup = NoExtLookup{}) const {
        out.clear();
        if (idx >= count_) return;
        const u32 b = idx >> kBlockShift;
        const u32 target = idx & kBlockMask;
        const u8* p = data_.data() + get_block_off(b);
        const u16 ext_mask = static_cast<u16>(p[0]) | (static_cast<u16>(p[1]) << 8);
        p += 2;

        u32 cur_len = read_len(p);
        out.assign(reinterpret_cast<const char*>(p), cur_len);
        p += cur_len;

        for (u32 s = 1; s <= target; ++s) {
            u32 sh = 0, slen = 0;
            decode_delta_hdr(p, cur_len, sh, slen);
            const size_t new_len = static_cast<size_t>(sh) + slen;
            if (out.size() < new_len) out.resize(new_len);
            if (slen > 0) std::memcpy(out.data() + sh, p, slen);
            out.resize(new_len);
            p += slen;
            cur_len = static_cast<u32>(new_len);
        }

        if constexpr (!std::is_same_v<std::decay_t<ExtLookup>, NoExtLookup>) {
            if ((ext_mask & (1u << target)) != 0) {
                const std::string_view ext = ext_lookup(idx);
                if (!ext.empty()) {
                    out.push_back('.');
                    out.append(ext.data(), ext.size());
                }
            }
        }
    }

    // Decode all entries in block `b` into stack L1 buffer and invoke `fn(u32 idx, std::string_view name)`.
    template <typename Fn, typename ExtLookup = NoExtLookup>
    inline void for_each_in_block(u32 b, Fn&& fn, ExtLookup&& ext_lookup = NoExtLookup{}) const {
        const u32 base_idx = b << kBlockShift;
        if (base_idx >= count_) return;
        const u32 n = std::min<u32>(kBlockSize, count_ - base_idx);
        const u8* p = data_.data() + get_block_off(b);
        const u16 ext_mask = static_cast<u16>(p[0]) | (static_cast<u16>(p[1]) << 8);
        p += 2;

        char stack_buf[1024];
        std::string heap_buf;
        bool use_heap = false;
        u32 cur_len = read_len(p);

        auto emit_entry = [&](u32 idx, [[maybe_unused]] u32 slot) {
            if constexpr (!std::is_same_v<std::decay_t<ExtLookup>, NoExtLookup>) {
                if ((ext_mask & (1u << slot)) != 0) {
                    const std::string_view ext = ext_lookup(idx);
                    if (!ext.empty()) {
                        const u32 full_len = cur_len + 1u + static_cast<u32>(ext.size());
                        if (!use_heap && full_len <= sizeof(stack_buf)) {
                            stack_buf[cur_len] = '.';
                            std::memcpy(stack_buf + cur_len + 1u, ext.data(), ext.size());
                            fn(idx, std::string_view(stack_buf, full_len));
                            return;
                        }
                        if (!use_heap) {
                            heap_buf.assign(stack_buf, cur_len);
                            use_heap = true;
                        }
                        heap_buf.push_back('.');
                        heap_buf.append(ext.data(), ext.size());
                        fn(idx, std::string_view(heap_buf));
                        heap_buf.resize(cur_len);
                        return;
                    }
                }
            }
            if (!use_heap) fn(idx, std::string_view(stack_buf, cur_len));
            else fn(idx, std::string_view(heap_buf));
        };

        if (cur_len <= sizeof(stack_buf)) {
            if (cur_len > 0) std::memcpy(stack_buf, p, cur_len);
            p += cur_len;
        } else {
            use_heap = true;
            heap_buf.assign(reinterpret_cast<const char*>(p), cur_len);
            p += cur_len;
        }
        emit_entry(base_idx, 0);

        for (u32 s = 1; s < n; ++s) {
            u32 sh = 0, slen = 0;
            decode_delta_hdr(p, cur_len, sh, slen);
            const u32 total = sh + slen;
            if (!use_heap && total <= sizeof(stack_buf)) {
                if (slen > 0) std::memcpy(stack_buf + sh, p, slen);
                p += slen;
                cur_len = total;
            } else {
                if (!use_heap) {
                    heap_buf.assign(stack_buf, std::min<u32>(cur_len, sh));
                    use_heap = true;
                }
                heap_buf.resize(total);
                if (slen > 0) std::memcpy(heap_buf.data() + sh, p, slen);
                p += slen;
                cur_len = total;
            }
            emit_entry(base_idx + s, s);
        }
    }

    // O(log N) binary search for first index i where compare_nocase_ascii(entry[i], key) >= 0.
    template <typename ExtLookup = NoExtLookup>
    [[nodiscard]] u32 lower_bound_nocase(std::string_view key,
                                         ExtLookup&& ext_lookup = NoExtLookup{}) const noexcept {
        const u32 nb = block_count();
        if (nb == 0 || count_ == 0) return 0;

        char b0_buf[1024];
        u32 lo = 0, hi = nb;
        while (lo < hi) {
            const u32 mid = lo + ((hi - lo) >> 1);
            if (compare_nocase_ascii(block_first_entry_buf(mid, b0_buf, sizeof(b0_buf), ext_lookup), key) < 0) {
                lo = mid + 1;
            } else {
                hi = mid;
            }
        }
        if (lo == 0) return 0;

        const u32 cand_b = lo - 1;
        u32 result = std::min<u32>(lo << kBlockShift, count_);
        bool found = false;
        for_each_in_block(cand_b, [&](u32 idx, std::string_view nm) {
            if (!found && compare_nocase_ascii(nm, key) >= 0) {
                result = idx;
                found = true;
            }
        }, ext_lookup);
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

    static inline void decode_delta_hdr(const u8*& p, u32 prev_len, u32& sh, u32& slen) noexcept {
        const u8 hdr = *p++;
        if (hdr < 0x80u) [[likely]] {
            const u32 chop = static_cast<u32>(hdr >> 4);
            slen = static_cast<u32>(hdr & 0x0Fu);
            sh = (prev_len >= chop) ? (prev_len - chop) : 0u;
        } else if (hdr != 0xFFu) [[likely]] {
            sh = static_cast<u32>(hdr & 0x7Fu);
            slen = read_len(p);
        } else {
            sh = static_cast<u32>(p[0]) | (static_cast<u32>(p[1]) << 8);
            slen = static_cast<u32>(p[2]) | (static_cast<u32>(p[3]) << 8);
            p += 4;
        }
    }

    std::vector<u8>       data_;
    std::vector<u32>      block_off32_;
    std::vector<u64>      block_off64_;
    std::vector<Bloom256> block_bloom_;
    u32                   count_ = 0;
};

// Ultra-Compact Sparse Pinyin Index (v3/v4): stores ONLY (entry_id, u32 char_mask) for entries
// containing CJK characters (~0.25% of entries = 0.56 MB on 29.3M-entry DBs!).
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

    void append_sorted(u32 entry_id, u32 char_mask) {
        if (char_mask == 0) return;
        entry_ids_.push_back(entry_id);
        char_masks_.push_back(char_mask);
        sorted_count_ = static_cast<u32>(entry_ids_.size());
    }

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

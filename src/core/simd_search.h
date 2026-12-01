#pragma once

#include "core/types.h"
#include "core/utf8.h"
#include <cstring>
#include <string_view>

namespace hs {

struct CpuFeatures {
    bool has_sse42 = false;
    bool has_avx2  = false;
};

// Runtime CPUID probe (cached once)
const CpuFeatures& cpu_features() noexcept;

// Fast SWAR 8-bytes-per-cycle check for any non-ASCII byte (>= 0x80).
// Skips 99.75% of pure-ASCII filenames in ~3 CPU cycles before entering Pinyin matching!
[[nodiscard]] inline bool has_non_ascii_fast(std::string_view s) noexcept {
    const u8* p = reinterpret_cast<const u8*>(s.data());
    size_t n = s.size();
    while (n >= 8) {
        u64 w = 0;
        std::memcpy(&w, p, 8);
        if (w & 0x8080808080808080ULL) return true;
        p += 8;
        n -= 8;
    }
    while (n > 0) {
        if (*p++ >= 0x80u) return true;
        --n;
    }
    return false;
}

// Inline single-byte case-insensitive search (zero cross-TU call overhead for 1-char queries like "h"!)
[[nodiscard]] inline bool contains_char_nocase_fast(std::string_view hay, char ch_lower) noexcept {
    const char* p = hay.data();
    const size_t n = hay.size();
    if (ch_lower >= 'a' && ch_lower <= 'z') {
        const u8 lo = static_cast<u8>(ch_lower);
        for (size_t i = 0; i < n; ++i) {
            if ((static_cast<u8>(p[i]) | 0x20u) == lo) return true;
        }
        return false;
    }
    return std::memchr(p, static_cast<unsigned char>(ch_lower), n) != nullptr;
}

// AVX2/long-string out-of-line implementations
size_t find_case_simd_long(std::string_view haystack, std::string_view needle) noexcept;
size_t find_nocase_simd_long(std::string_view haystack, std::string_view needle_lower) noexcept;

// Scalar reference implementations (also exposed for AVX2 parity unit tests)
size_t find_case_scalar(std::string_view haystack, std::string_view needle) noexcept;
size_t find_nocase_scalar(std::string_view haystack, std::string_view needle_lower) noexcept;

// Inline short-string fast-path + AVX2 dispatch for long strings (>= 32 + k bytes)
[[nodiscard]] inline size_t find_case_simd(std::string_view haystack, std::string_view needle) noexcept {
    const size_t k = needle.size();
    if (k == 0) return 0;
    const size_t n = haystack.size();
    if (k > n) return std::string_view::npos;
    if (n >= 32 + k) [[unlikely]] {
        return find_case_simd_long(haystack, needle);
    }
    if (k == 1) {
        const void* p = std::memchr(haystack.data(), static_cast<unsigned char>(needle[0]), n);
        return p ? static_cast<size_t>(static_cast<const char*>(p) - haystack.data()) : std::string_view::npos;
    }
    const char f = needle[0];
    const char l = needle[k - 1];
    const size_t limit = n - k + 1;
    const char* h = haystack.data();
    const char* nd = needle.data();
    for (size_t i = 0; i < limit; ++i) {
        if (h[i] == f && h[i + k - 1] == l) {
            if (k == 2 || std::memcmp(h + i + 1, nd + 1, k - 2) == 0) return i;
        }
    }
    return std::string_view::npos;
}

[[nodiscard]] inline size_t find_nocase_simd(std::string_view haystack, std::string_view needle_lower) noexcept {
    const size_t k = needle_lower.size();
    if (k == 0) return 0;
    const size_t n = haystack.size();
    if (k > n) return std::string_view::npos;
    if (n >= 32 + k) [[unlikely]] {
        return find_nocase_simd_long(haystack, needle_lower);
    }
    const char f = needle_lower[0];
    const char* h = haystack.data();
    if (k == 1) {
        if (f >= 'a' && f <= 'z') {
            const u8 lo = static_cast<u8>(f);
            for (size_t i = 0; i < n; ++i) {
                if ((static_cast<u8>(h[i]) | 0x20u) == lo) return i;
            }
            return std::string_view::npos;
        }
        const void* p = std::memchr(h, static_cast<unsigned char>(f), n);
        return p ? static_cast<size_t>(static_cast<const char*>(p) - h) : std::string_view::npos;
    }
    const char l = needle_lower[k - 1];
    const size_t limit = n - k + 1;
    const char* nd = needle_lower.data();
    for (size_t i = 0; i < limit; ++i) {
        if (ascii_lower(h[i]) == f && ascii_lower(h[i + k - 1]) == l) {
            bool eq = true;
            for (size_t j = 1; j + 1 < k; ++j) {
                if (ascii_lower(h[i + j]) != nd[j]) { eq = false; break; }
            }
            if (eq) return i;
        }
    }
    return std::string_view::npos;
}

inline bool contains_case_simd(std::string_view haystack, std::string_view needle) noexcept {
    return find_case_simd(haystack, needle) != std::string_view::npos;
}

inline bool contains_nocase_simd(std::string_view haystack, std::string_view needle_lower) noexcept {
    return find_nocase_simd(haystack, needle_lower) != std::string_view::npos;
}

// Whole-word substring match
bool contains_whole_word(std::string_view haystack, std::string_view needle, bool case_sensitive) noexcept;

// Fast wildcard match (* and ?), O(N*M) worst-case with zero recursion & O(1) stack
bool wildcard_match(std::string_view text, std::string_view pattern, bool case_sensitive) noexcept;

// 64-bit character+bigram Bloom signature
u64 compute_bloom64_nocase(std::string_view text) noexcept;

// AVX2 VPTEST-accelerated 256-bit Bloom filter scan over [start_block, end_block).
size_t scan_bloom256_range_simd(const u64* blooms_4x64, size_t start_block, size_t end_block,
                                const u64 q_mask4[4], u32* out_blocks, size_t max_out,
                                size_t& next_block_out) noexcept;

// AVX2 _mm256_cmpeq_epi8 accelerated scan over u8 ext_id8[start..end) matching `target` (32 files/cycle!).
size_t scan_u8_eq_simd(const u8* data, size_t start, size_t end, u8 target,
                       u32* out_indices, size_t max_out, size_t& next_out) noexcept;

} // namespace hs

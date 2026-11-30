#pragma once

#include "core/types.h"
#include <string_view>

namespace hs {

struct CpuFeatures {
    bool has_sse42 = false;
    bool has_avx2  = false;
};

// Runtime CPUID probe (cached once)
const CpuFeatures& cpu_features() noexcept;

// Find substring index (or std::string_view::npos if not found).
// For nocase variants, `needle_lower` MUST already be ASCII-lowercased!
size_t find_case_simd(std::string_view haystack, std::string_view needle) noexcept;
size_t find_nocase_simd(std::string_view haystack, std::string_view needle_lower) noexcept;

inline bool contains_case_simd(std::string_view haystack, std::string_view needle) noexcept {
    return find_case_simd(haystack, needle) != std::string_view::npos;
}

inline bool contains_nocase_simd(std::string_view haystack, std::string_view needle_lower) noexcept {
    return find_nocase_simd(haystack, needle_lower) != std::string_view::npos;
}

// Scalar reference implementations (also exposed for AVX2 parity unit tests)
size_t find_case_scalar(std::string_view haystack, std::string_view needle) noexcept;
size_t find_nocase_scalar(std::string_view haystack, std::string_view needle_lower) noexcept;

// Whole-word substring match
bool contains_whole_word(std::string_view haystack, std::string_view needle, bool case_sensitive) noexcept;

// Fast wildcard match (* and ?), O(N*M) worst-case with zero recursion & O(1) stack
bool wildcard_match(std::string_view text, std::string_view pattern, bool case_sensitive) noexcept;

// 64-bit character+bigram Bloom signature for block-level pruning (64 bytes per 64 entries = L2 friendly)
u64 compute_bloom64_nocase(std::string_view text) noexcept;

// AVX2 VPTEST-accelerated 256-bit Bloom filter scan over [start_block, end_block).
// `blooms` points to contiguous 32-byte (4 x u64) Bloom256 records; `q_mask4` is 4 x u64.
// Checks 16 files per single VPTEST instruction!
size_t scan_bloom256_range_simd(const u64* blooms_4x64, size_t start_block, size_t end_block,
                                const u64 q_mask4[4], u32* out_blocks, size_t max_out,
                                size_t& next_block_out) noexcept;

} // namespace hs

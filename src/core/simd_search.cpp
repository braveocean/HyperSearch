#include "core/simd_search.h"
#include "core/utf8.h"

#include <immintrin.h>
#include <intrin.h>
#include <cstring>

namespace hs {

namespace {

CpuFeatures detect_cpu_features() noexcept {
    CpuFeatures f{};
    int regs[4] = {};
    __cpuid(regs, 0);
    const int max_leaf = regs[0];
    if (max_leaf >= 1) {
        __cpuid(regs, 1);
        f.has_sse42 = (regs[2] & (1 << 20)) != 0;
        const bool has_osxsave = (regs[2] & (1 << 27)) != 0;
        const bool has_avx     = (regs[2] & (1 << 28)) != 0;
        if (has_osxsave && has_avx && max_leaf >= 7) {
            const unsigned long long xcr0 = _xgetbv(0);
            const bool os_avx = ((xcr0 & 0x6) == 0x6);
            if (os_avx) {
                __cpuidex(regs, 7, 0);
                f.has_avx2 = (regs[1] & (1 << 5)) != 0;
            }
        }
    }
    return f;
}

// On-the-fly AVX2 ASCII lowercase folding: converts 'A'..'Z' to 'a'..'z' in 4 instructions!
// Uses signed bias trick: (c - ('A' + 128)) < 26  => add 32
inline __m256i avx2_ascii_lower(__m256i v) noexcept {
    const __m256i sub_a = _mm256_sub_epi8(v, _mm256_set1_epi8(static_cast<char>('A' - 128)));
    const __m256i cmp   = _mm256_cmpgt_epi8(_mm256_set1_epi8(static_cast<char>(-128 + 26)), sub_a);
    const __m256i delta = _mm256_and_si256(cmp, _mm256_set1_epi8(0x20));
    return _mm256_or_si256(v, delta);
}

inline bool equal_nocase_mid(const char* a, const char* b_lower, size_t len) noexcept {
    for (size_t i = 0; i < len; ++i) {
        if (ascii_lower(a[i]) != b_lower[i]) return false;
    }
    return true;
}

// AVX2 first+last byte SIMD substring search (case-sensitive)
size_t find_case_avx2(const char* hay, size_t n, const char* needle, size_t k) noexcept {
    if (k == 0) return 0;
    if (k > n) return std::string_view::npos;
    if (k == 1) {
        const char* p = static_cast<const char*>(std::memchr(hay, needle[0], n));
        return p ? static_cast<size_t>(p - hay) : std::string_view::npos;
    }

    const __m256i vfirst = _mm256_set1_epi8(needle[0]);
    const __m256i vlast  = _mm256_set1_epi8(needle[k - 1]);
    const size_t limit = n - k + 1;

    size_t i = 0;
    while (i + 32 <= limit) {
        const __m256i blk_first = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(hay + i));
        const __m256i blk_last  = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(hay + i + k - 1));
        const __m256i eq_first  = _mm256_cmpeq_epi8(blk_first, vfirst);
        const __m256i eq_last   = _mm256_cmpeq_epi8(blk_last, vlast);
        u32 mask = static_cast<u32>(_mm256_movemask_epi8(_mm256_and_si256(eq_first, eq_last)));
        while (mask != 0) {
            unsigned long bit = 0;
            _BitScanForward(&bit, mask);
            if (k == 2 || std::memcmp(hay + i + bit + 1, needle + 1, k - 2) == 0) {
                return i + bit;
            }
            mask &= (mask - 1);
        }
        i += 32;
    }

    // Scalar tail
    for (; i < limit; ++i) {
        if (hay[i] == needle[0] && hay[i + k - 1] == needle[k - 1]) {
            if (k == 2 || std::memcmp(hay + i + 1, needle + 1, k - 2) == 0) {
                return i;
            }
        }
    }
    return std::string_view::npos;
}

// AVX2 first+last byte SIMD substring search with on-the-fly ASCII case folding!
size_t find_nocase_avx2(const char* hay, size_t n, const char* needle_lower, size_t k) noexcept {
    if (k == 0) return 0;
    if (k > n) return std::string_view::npos;

    const __m256i vfirst = _mm256_set1_epi8(needle_lower[0]);
    if (k == 1) {
        size_t i = 0;
        while (i + 32 <= n) {
            const __m256i blk = avx2_ascii_lower(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(hay + i)));
            const u32 mask = static_cast<u32>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(blk, vfirst)));
            if (mask != 0) {
                unsigned long bit = 0;
                _BitScanForward(&bit, mask);
                return i + bit;
            }
            i += 32;
        }
        for (; i < n; ++i) {
            if (ascii_lower(hay[i]) == needle_lower[0]) return i;
        }
        return std::string_view::npos;
    }

    const __m256i vlast = _mm256_set1_epi8(needle_lower[k - 1]);
    const size_t limit = n - k + 1;

    size_t i = 0;
    while (i + 32 <= limit) {
        const __m256i blk_first = avx2_ascii_lower(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(hay + i)));
        const __m256i blk_last  = avx2_ascii_lower(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(hay + i + k - 1)));
        const __m256i eq_first  = _mm256_cmpeq_epi8(blk_first, vfirst);
        const __m256i eq_last   = _mm256_cmpeq_epi8(blk_last, vlast);
        u32 mask = static_cast<u32>(_mm256_movemask_epi8(_mm256_and_si256(eq_first, eq_last)));
        while (mask != 0) {
            unsigned long bit = 0;
            _BitScanForward(&bit, mask);
            if (k == 2 || equal_nocase_mid(hay + i + bit + 1, needle_lower + 1, k - 2)) {
                return i + bit;
            }
            mask &= (mask - 1);
        }
        i += 32;
    }

    // Scalar tail
    const char f = needle_lower[0];
    const char l = needle_lower[k - 1];
    for (; i < limit; ++i) {
        if (ascii_lower(hay[i]) == f && ascii_lower(hay[i + k - 1]) == l) {
            if (k == 2 || equal_nocase_mid(hay + i + 1, needle_lower + 1, k - 2)) {
                return i;
            }
        }
    }
    return std::string_view::npos;
}

inline bool is_word_char(unsigned char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c >= 0x80u;
}

} // namespace

const CpuFeatures& cpu_features() noexcept {
    static const CpuFeatures kFeatures = detect_cpu_features();
    return kFeatures;
}

size_t find_case_scalar(std::string_view haystack, std::string_view needle) noexcept {
    if (needle.empty()) return 0;
    if (needle.size() > haystack.size()) return std::string_view::npos;
    if (needle.size() == 1) {
        const char* p = static_cast<const char*>(std::memchr(haystack.data(), needle[0], haystack.size()));
        return p ? static_cast<size_t>(p - haystack.data()) : std::string_view::npos;
    }
    const char f = needle[0];
    const char l = needle.back();
    const size_t k = needle.size();
    const size_t limit = haystack.size() - k + 1;
    const char* h = haystack.data();
    const char* n = needle.data();
    for (size_t i = 0; i < limit; ++i) {
        if (h[i] == f && h[i + k - 1] == l) {
            if (k == 2 || std::memcmp(h + i + 1, n + 1, k - 2) == 0) return i;
        }
    }
    return std::string_view::npos;
}

size_t find_nocase_scalar(std::string_view haystack, std::string_view needle_lower) noexcept {
    if (needle_lower.empty()) return 0;
    if (needle_lower.size() > haystack.size()) return std::string_view::npos;
    const size_t k = needle_lower.size();
    const char f = needle_lower[0];
    const char* h = haystack.data();
    if (k == 1) {
        for (size_t i = 0; i < haystack.size(); ++i) {
            if (ascii_lower(h[i]) == f) return i;
        }
        return std::string_view::npos;
    }
    const char l = needle_lower.back();
    const size_t limit = haystack.size() - k + 1;
    const char* n = needle_lower.data();
    for (size_t i = 0; i < limit; ++i) {
        if (ascii_lower(h[i]) == f && ascii_lower(h[i + k - 1]) == l) {
            if (k == 2 || equal_nocase_mid(h + i + 1, n + 1, k - 2)) return i;
        }
    }
    return std::string_view::npos;
}

size_t find_case_simd_long(std::string_view haystack, std::string_view needle) noexcept {
    if (haystack.size() >= 32 + needle.size() && cpu_features().has_avx2) {
        return find_case_avx2(haystack.data(), haystack.size(), needle.data(), needle.size());
    }
    return find_case_scalar(haystack, needle);
}

size_t find_nocase_simd_long(std::string_view haystack, std::string_view needle_lower) noexcept {
    if (haystack.size() >= 32 + needle_lower.size() && cpu_features().has_avx2) {
        return find_nocase_avx2(haystack.data(), haystack.size(), needle_lower.data(), needle_lower.size());
    }
    return find_nocase_scalar(haystack, needle_lower);
}

bool contains_whole_word(std::string_view haystack, std::string_view needle, bool case_sensitive) noexcept {
    if (needle.empty()) return true;
    size_t pos = 0;
    while (pos + needle.size() <= haystack.size()) {
        const std::string_view slice = haystack.substr(pos);
        const size_t rel = case_sensitive ? find_case_simd(slice, needle) : find_nocase_simd(slice, needle);
        if (rel == std::string_view::npos) return false;
        const size_t idx = pos + rel;
        const bool left_ok  = (idx == 0) || !is_word_char(static_cast<unsigned char>(haystack[idx - 1]));
        const bool right_ok = (idx + needle.size() == haystack.size()) ||
                              !is_word_char(static_cast<unsigned char>(haystack[idx + needle.size()]));
        if (left_ok && right_ok) return true;
        pos = idx + 1;
    }
    return false;
}

bool wildcard_match(std::string_view text, std::string_view pattern, bool case_sensitive) noexcept {
    size_t ti = 0, pi = 0;
    size_t star_pi = std::string_view::npos;
    size_t star_ti = 0;

    while (ti < text.size()) {
        if (pi < pattern.size()) {
            const char pc = pattern[pi];
            if (pc == '*') {
                star_pi = pi++;
                star_ti = ti;
                continue;
            }
            const char tc = text[ti];
            if (pc == '?' || (case_sensitive ? (tc == pc) : (ascii_lower(tc) == ascii_lower(pc)))) {
                ++ti;
                ++pi;
                continue;
            }
        }
        if (star_pi != std::string_view::npos) {
            pi = star_pi + 1;
            ti = ++star_ti;
            continue;
        }
        return false;
    }
    while (pi < pattern.size() && pattern[pi] == '*') ++pi;
    return pi == pattern.size();
}

u64 compute_bloom64_nocase(std::string_view text) noexcept {
    u64 mask = 0;
    unsigned char prev = 0;
    for (size_t i = 0; i < text.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(ascii_lower(text[i]));
        // Map single byte into 64 bits
        const u32 h1 = (static_cast<u32>(c) * 2654435761u) >> 26;
        mask |= (1ULL << h1);
        if (i > 0) {
            const u32 bi = (static_cast<u32>(prev) << 8) | static_cast<u32>(c);
            const u32 h2 = (bi * 2246822519u) >> 26;
            mask |= (1ULL << h2);
        }
        prev = c;
    }
    return mask;
}

namespace {

size_t scan_bloom256_range_avx2(const u64* blooms_4x64, size_t start_block, size_t end_block,
                                const u64 q_mask4[4], u32* out_blocks, size_t max_out,
                                size_t& next_block_out) noexcept {
    size_t written = 0;
    size_t b = start_block;
    const __m256i vq = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(q_mask4));

    // Unrolled 4x loop with software prefetch: 64 files per loop iteration via hardware VPTEST!
    while (b + 4 <= end_block && written + 4 <= max_out) {
        const u64* p0 = blooms_4x64 + (b << 2);
        const __m256i v0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p0));
        const __m256i v1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p0 + 4));
        const __m256i v2 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p0 + 8));
        const __m256i v3 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p0 + 12));
        if (_mm256_testc_si256(v0, vq)) out_blocks[written++] = static_cast<u32>(b);
        if (_mm256_testc_si256(v1, vq)) out_blocks[written++] = static_cast<u32>(b + 1);
        if (_mm256_testc_si256(v2, vq)) out_blocks[written++] = static_cast<u32>(b + 2);
        if (_mm256_testc_si256(v3, vq)) out_blocks[written++] = static_cast<u32>(b + 3);
        b += 4;
    }
    while (b < end_block && written < max_out) {
        const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(blooms_4x64 + (b << 2)));
        if (_mm256_testc_si256(v, vq)) out_blocks[written++] = static_cast<u32>(b);
        ++b;
    }
    next_block_out = b;
    return written;
}

} // namespace

size_t scan_bloom256_range_simd(const u64* blooms_4x64, size_t start_block, size_t end_block,
                                const u64 q_mask4[4], u32* out_blocks, size_t max_out,
                                size_t& next_block_out) noexcept {
    if (end_block - start_block >= 8 && cpu_features().has_avx2) {
        return scan_bloom256_range_avx2(blooms_4x64, start_block, end_block, q_mask4,
                                        out_blocks, max_out, next_block_out);
    }
    size_t written = 0;
    size_t b = start_block;
    const u64 q0 = q_mask4[0], q1 = q_mask4[1], q2 = q_mask4[2], q3 = q_mask4[3];
    while (b < end_block && written < max_out) {
        const u64* p = blooms_4x64 + (b << 2);
        if (((p[0] & q0) == q0) && ((p[1] & q1) == q1) &&
            ((p[2] & q2) == q2) && ((p[3] & q3) == q3)) {
            out_blocks[written++] = static_cast<u32>(b);
        }
        ++b;
    }
    next_block_out = b;
    return written;
}

namespace {

size_t scan_u8_eq_avx2(const u8* data, size_t start, size_t end, u8 target,
                       u32* out_indices, size_t max_out, size_t& next_out) noexcept {
    size_t written = 0;
    size_t i = start;
    const __m256i vtarget = _mm256_set1_epi8(static_cast<char>(target));

    auto emit_mask = [&](u32 mask, size_t base) noexcept {
        while (mask != 0) {
            unsigned long bit = 0;
            _BitScanForward(&bit, mask);
            out_indices[written++] = static_cast<u32>(base + bit);
            mask &= (mask - 1u);
        }
    };

    // Unrolled 4x32 = 128 files per iteration! When all 128 miss (common), zero branches taken.
    while (i + 128 <= end && written + 128 <= max_out) {
        const __m256i c0 = _mm256_cmpeq_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i)), vtarget);
        const __m256i c1 = _mm256_cmpeq_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i + 32)), vtarget);
        const __m256i c2 = _mm256_cmpeq_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i + 64)), vtarget);
        const __m256i c3 = _mm256_cmpeq_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i + 96)), vtarget);
        const u32 m0 = static_cast<u32>(_mm256_movemask_epi8(c0));
        const u32 m1 = static_cast<u32>(_mm256_movemask_epi8(c1));
        const u32 m2 = static_cast<u32>(_mm256_movemask_epi8(c2));
        const u32 m3 = static_cast<u32>(_mm256_movemask_epi8(c3));
        if ((m0 | m1 | m2 | m3) != 0) {
            if (m0) emit_mask(m0, i);
            if (m1) emit_mask(m1, i + 32);
            if (m2) emit_mask(m2, i + 64);
            if (m3) emit_mask(m3, i + 96);
        }
        i += 128;
    }
    while (i + 32 <= end && written + 32 <= max_out) {
        const u32 m = static_cast<u32>(_mm256_movemask_epi8(
            _mm256_cmpeq_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i)), vtarget)));
        if (m) emit_mask(m, i);
        i += 32;
    }
    while (i < end && written < max_out) {
        if (data[i] == target) out_indices[written++] = static_cast<u32>(i);
        ++i;
    }
    next_out = i;
    return written;
}

} // namespace

size_t scan_u8_eq_simd(const u8* data, size_t start, size_t end, u8 target,
                       u32* out_indices, size_t max_out, size_t& next_out) noexcept {
    if (end - start >= 32 && max_out >= 32 && cpu_features().has_avx2) {
        return scan_u8_eq_avx2(data, start, end, target, out_indices, max_out, next_out);
    }
    size_t written = 0;
    size_t i = start;
    while (i < end && written < max_out) {
        if (data[i] == target) out_indices[written++] = static_cast<u32>(i);
        ++i;
    }
    next_out = i;
    return written;
}

} // namespace hs

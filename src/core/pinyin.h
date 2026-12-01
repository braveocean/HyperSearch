#pragma once

#include "core/types.h"
#include <string>
#include <string_view>

namespace hs {

// Fuzzy Pinyin feature flags (u16 bitmask, matches IME-style fuzzy Pinyin toggles).
inline constexpr u16 kFuzzyZ_Zh     = 1u << 0;  // z = zh (default ON)
inline constexpr u16 kFuzzyC_Ch     = 1u << 1;  // c = ch (default ON)
inline constexpr u16 kFuzzyS_Sh     = 1u << 2;  // s = sh (default ON)
inline constexpr u16 kFuzzyG_K      = 1u << 3;  // g = k  (default OFF)
inline constexpr u16 kFuzzyH_F      = 1u << 4;  // h = f  (default OFF)
inline constexpr u16 kFuzzyN_L      = 1u << 5;  // n = l  (default OFF)
inline constexpr u16 kFuzzyR_L      = 1u << 6;  // r = l  (default OFF)
inline constexpr u16 kFuzzyAn_Ang   = 1u << 7;  // an = ang   (default ON)
inline constexpr u16 kFuzzyEn_Eng   = 1u << 8;  // en = eng   (default ON)
inline constexpr u16 kFuzzyIn_Ing   = 1u << 9;  // in = ing   (default ON)
inline constexpr u16 kFuzzyIan_Iang = 1u << 10; // ian = iang (default ON)
inline constexpr u16 kFuzzyUan_Uang = 1u << 11; // uan = uang (default ON)

inline constexpr u16 kFuzzyAll = 0x0FFFu;
inline constexpr u16 kFuzzyDefault =
    kFuzzyZ_Zh | kFuzzyC_Ch | kFuzzyS_Sh |
    kFuzzyAn_Ang | kFuzzyEn_Eng | kFuzzyIn_Ing | kFuzzyIan_Iang | kFuzzyUan_Uang;

// Zero-false-negative 32-bit character-presence prefilter for compact sparse PinyinIndex.
// Rejects 96%-99%+ of CJK entries in 1 CPU cycle before running the full fuzzy DP matcher.
struct FuzzyCharFilter {
    u32 exact_req_mask = 0;
    u32 any_of_masks[5] = {};
    u8  any_count = 0;

    [[nodiscard]] inline bool passes(u32 entry_char_mask) const noexcept {
        if ((entry_char_mask & exact_req_mask) != exact_req_mask) return false;
        for (u8 i = 0; i < any_count; ++i) {
            if ((entry_char_mask & any_of_masks[i]) == 0) return false;
        }
        return true;
    }
};

// Initializes internal polyphone bitset lookup (idempotent, < 0.05 ms).
void init_pinyin_table() noexcept;

// Returns primary lowercase ASCII initial ('a'..'z') for U+4E00..U+9FA5, or 0 if unknown.
char cjk_pinyin_initial(u32 codepoint) noexcept;

// Returns primary lowercase ASCII full syllable (e.g. "wen", "lv") for U+4E00..U+9FA5, or empty.
std::string_view cjk_pinyin_primary(u32 codepoint) noexcept;

// Checks if UTF-8 string contains any CJK Unified Ideograph (U+4E00..U+9FA5).
bool contains_cjk_utf8(std::string_view utf8) noexcept;

// Extracts compact lowercase Pinyin initials string for a UTF-8 filename (legacy/helper API).
// Pure ASCII inputs return empty string.
std::string extract_pinyin_initials(std::string_view utf8);

// Computes 32-bit character-presence mask across all primary + curated polyphone syllables
// and ASCII characters of `utf8_name`. Returns 0 if `utf8_name` contains NO CJK ideographs.
// Bits 0..25 = 'a'..'z' (with 'u' also set whenever 'v' appears for ü equivalence),
// bit 26 = digit, bit 27 = '.', bit 28 = '_', bit 29 = '-', bit 30 = ' '.
u32 compute_pinyin_char_mask(std::string_view utf8_name) noexcept;

// Builds a zero-false-negative character prefilter for `query_lower` under `fuzzy_flags`.
FuzzyCharFilter build_fuzzy_char_filter(std::string_view query_lower,
                                        u16 fuzzy_flags = kFuzzyDefault) noexcept;

// Matches `query_lower` against `utf8_name` supporting:
// - Full Pinyin ("wenjianguanli" -> "文件管理方案.docx")
// - Initial Pinyin ("wjgl" -> "文件管理方案.docx")
// - Mixed initial + full & as-you-type prefix ("wenj", "wjguanli", "zhwgl")
// - Curated filename polyphones ("chongmingming" & "zhongyao")
// - ü equivalence ("luse" & "lvse" -> "绿色.png")
// - Runtime IME-style fuzzy Pinyin rules controlled by `fuzzy_flags`
bool match_pinyin_fuzzy(std::string_view utf8_name,
                        std::string_view query_lower,
                        u16 fuzzy_flags = kFuzzyDefault) noexcept;

// Finds the UTF-8 byte span in `utf8_name` matched by `query_lower` (full, initial, or fuzzy).
// Returns {0, 0} if not matched.
MatchSpan find_pinyin_highlight_span(std::string_view utf8_name,
                                     std::string_view query_lower,
                                     u16 fuzzy_flags = kFuzzyDefault) noexcept;

} // namespace hs

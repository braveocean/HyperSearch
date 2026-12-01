#include "core/pinyin.h"
#include "core/pinyin_data.h"
#include "core/utf8.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <mutex>

namespace hs {

namespace {

// 2.6 KB bitset: O(1) 1-cycle check for whether a CJK offset has alternate polyphone readings
std::array<u64, (kPinyinRangeCount + 63u) / 64u> g_has_polyphone{};
std::once_flag g_init_flag;

void init_polyphone_bitset() noexcept {
    for (u32 i = 0; i < kPinyinPolyphoneCount; ++i) {
        const u32 off = kPinyinPolyphones[i].cp_offset;
        if (off < kPinyinRangeCount) {
            g_has_polyphone[off >> 6] |= (1ULL << (off & 63u));
        }
    }
}

inline bool has_polyphone_fast(u32 cp_offset) noexcept {
    return (g_has_polyphone[cp_offset >> 6] & (1ULL << (cp_offset & 63u))) != 0;
}

// Collects all syllable IDs (primary + 0..2 curated polyphones) for `cp_offset` into `out_ids`.
inline u32 get_syllable_ids(u32 cp_offset, u16 out_ids[4]) noexcept {
    u32 n = 0;
    const u16 prim = kPinyinPrimaryTable[cp_offset];
    if (prim != 0) out_ids[n++] = prim;
    if (has_polyphone_fast(cp_offset)) [[unlikely]] {
        // Binary search kPinyinPolyphones (sorted by cp_offset)
        u32 lo = 0, hi = kPinyinPolyphoneCount;
        while (lo < hi) {
            const u32 mid = lo + ((hi - lo) >> 1);
            if (kPinyinPolyphones[mid].cp_offset < cp_offset) lo = mid + 1;
            else hi = mid;
        }
        while (lo < kPinyinPolyphoneCount && kPinyinPolyphones[lo].cp_offset == cp_offset && n < 4) {
            out_ids[n++] = kPinyinPolyphones[lo++].syl_id;
        }
    }
    return n;
}

// Decodes one UTF-8 codepoint starting at s[pos], advances pos.
inline u32 decode_utf8(std::string_view s, size_t& pos) noexcept {
    const u8 c0 = static_cast<u8>(s[pos]);
    if (c0 < 0x80u) {
        ++pos;
        return c0;
    }
    if ((c0 & 0xE0u) == 0xC0u && pos + 1 < s.size()) {
        const u32 cp = ((c0 & 0x1Fu) << 6) | (static_cast<u8>(s[pos + 1]) & 0x3Fu);
        pos += 2;
        return cp;
    }
    if ((c0 & 0xF0u) == 0xE0u && pos + 2 < s.size()) {
        const u32 cp = ((c0 & 0x0Fu) << 12) |
                       ((static_cast<u8>(s[pos + 1]) & 0x3Fu) << 6) |
                       (static_cast<u8>(s[pos + 2]) & 0x3Fu);
        pos += 3;
        return cp;
    }
    if ((c0 & 0xF8u) == 0xF0u && pos + 3 < s.size()) {
        const u32 cp = ((c0 & 0x07u) << 18) |
                       ((static_cast<u8>(s[pos + 1]) & 0x3Fu) << 12) |
                       ((static_cast<u8>(s[pos + 2]) & 0x3Fu) << 6) |
                       (static_cast<u8>(s[pos + 3]) & 0x3Fu);
        pos += 4;
        return cp;
    }
    ++pos;
    return c0;
}

inline u32 ascii_char_bit(char c) noexcept {
    const char lo = ascii_lower(c);
    if (lo >= 'a' && lo <= 'z') return 1u << static_cast<u32>(lo - 'a');
    if (lo >= '0' && lo <= '9') return 1u << 26u;
    if (lo == '.') return 1u << 27u;
    if (lo == '_') return 1u << 28u;
    if (lo == '-') return 1u << 29u;
    if (lo == ' ') return 1u << 30u;
    return 0u;
}

inline u32 syllable_char_bits(u16 syl_id) noexcept {
    if (syl_id == 0 || syl_id >= kPinyinSyllableCount) return 0u;
    u32 mask = 0u;
    for (const char* p = kPinyinSyllables[syl_id]; *p != '\0'; ++p) {
        const char ch = *p;
        if (ch >= 'a' && ch <= 'z') {
            mask |= (1u << static_cast<u32>(ch - 'a'));
            // Always set 'u' when 'v' (ü) appears so both "lv"/"lu" and "nv"/"nu" pass prefilter!
            if (ch == 'v') mask |= (1u << static_cast<u32>('u' - 'a'));
        }
    }
    return mask;
}

// Precomputed 411-entry fuzzy spelling expansion table (~28 KB, L1/L2 cache resident).
struct FuzzyVariant {
    char s[7];
    u8   len;
};

struct FuzzySyllableEntry {
    FuzzyVariant vars[8];
    u8           count;
};

struct FuzzySyllableTable {
    FuzzySyllableEntry entries[kPinyinSyllableCount];
};

void build_fuzzy_table(u16 flags, FuzzySyllableTable& out) noexcept {
    out.entries[0].count = 0;

    for (u32 sid = 1; sid < kPinyinSyllableCount; ++sid) {
        const std::string_view syl(kPinyinSyllables[sid]);
        auto& entry = out.entries[sid];
        entry.count = 0;
        if (syl.empty()) continue;

        // 1. Split into (initial, final) and collect initial variants (up to 3 for l -> l/n/r)
        std::string_view inits[3];
        u32 n_init = 0;
        std::string_view fin;

        if (syl.size() >= 2 && syl[1] == 'h' &&
            (syl[0] == 'z' || syl[0] == 'c' || syl[0] == 's')) {
            const char c0 = syl[0];
            fin = syl.substr(2);
            inits[n_init++] = syl.substr(0, 2);
            if (c0 == 'z' && (flags & kFuzzyZ_Zh)) inits[n_init++] = "z";
            else if (c0 == 'c' && (flags & kFuzzyC_Ch)) inits[n_init++] = "c";
            else if (c0 == 's' && (flags & kFuzzyS_Sh)) inits[n_init++] = "s";
        } else {
            const char c0 = syl[0];
            if (c0 == 'a' || c0 == 'e' || c0 == 'o') {
                inits[n_init++] = "";
                fin = syl;
            } else {
                fin = syl.substr(1);
                inits[n_init++] = syl.substr(0, 1);
                if (c0 == 'z' && (flags & kFuzzyZ_Zh)) inits[n_init++] = "zh";
                else if (c0 == 'c' && (flags & kFuzzyC_Ch)) inits[n_init++] = "ch";
                else if (c0 == 's' && (flags & kFuzzyS_Sh)) inits[n_init++] = "sh";
                else if (c0 == 'g' && (flags & kFuzzyG_K))  inits[n_init++] = "k";
                else if (c0 == 'k' && (flags & kFuzzyG_K))  inits[n_init++] = "g";
                else if (c0 == 'h' && (flags & kFuzzyH_F))  inits[n_init++] = "f";
                else if (c0 == 'f' && (flags & kFuzzyH_F))  inits[n_init++] = "h";
                else if (c0 == 'n' && (flags & kFuzzyN_L))  inits[n_init++] = "l";
                else if (c0 == 'r' && (flags & kFuzzyR_L))  inits[n_init++] = "l";
                else if (c0 == 'l') {
                    if (flags & kFuzzyN_L) inits[n_init++] = "n";
                    if (flags & kFuzzyR_L) inits[n_init++] = "r";
                }
            }
        }

        // 2. Collect final variants (up to 2)
        std::string_view fins[2];
        u32 n_fin = 0;
        fins[n_fin++] = fin;

        if (fin == "v") {
            fins[n_fin++] = "u";
        } else if (fin == "ve") {
            fins[n_fin++] = "ue";
        } else if (fin == "ian" && (flags & kFuzzyIan_Iang)) {
            fins[n_fin++] = "iang";
        } else if (fin == "iang" && (flags & kFuzzyIan_Iang)) {
            fins[n_fin++] = "ian";
        } else if (fin == "uan" && (flags & kFuzzyUan_Uang)) {
            fins[n_fin++] = "uang";
        } else if (fin == "uang" && (flags & kFuzzyUan_Uang)) {
            fins[n_fin++] = "uan";
        } else if (fin == "an" && (flags & kFuzzyAn_Ang)) {
            fins[n_fin++] = "ang";
        } else if (fin == "ang" && (flags & kFuzzyAn_Ang)) {
            fins[n_fin++] = "an";
        } else if (fin == "en" && (flags & kFuzzyEn_Eng)) {
            fins[n_fin++] = "eng";
        } else if (fin == "eng" && (flags & kFuzzyEn_Eng)) {
            fins[n_fin++] = "en";
        } else if (fin == "in" && (flags & kFuzzyIn_Ing)) {
            fins[n_fin++] = "ing";
        } else if (fin == "ing" && (flags & kFuzzyIn_Ing)) {
            fins[n_fin++] = "in";
        }

        // 3. Cartesian product of (initial variants x final variants), max 3x2 = 6 <= 8
        for (u32 ii = 0; ii < n_init; ++ii) {
            for (u32 fi = 0; fi < n_fin; ++fi) {
                const size_t total_len = inits[ii].size() + fins[fi].size();
                if (total_len == 0 || total_len > 7 || entry.count >= 8) continue;
                auto& dst = entry.vars[entry.count++];
                if (!inits[ii].empty()) std::memcpy(dst.s, inits[ii].data(), inits[ii].size());
                if (!fins[fi].empty()) std::memcpy(dst.s + inits[ii].size(), fins[fi].data(), fins[fi].size());
                dst.len = static_cast<u8>(total_len);
            }
        }
    }
}

const FuzzySyllableTable& get_fuzzy_table(u16 fuzzy_flags) noexcept {
    fuzzy_flags &= kFuzzyAll;
    thread_local u16 tl_flags = 0xFFFFu;
    thread_local FuzzySyllableTable tl_table;
    if (tl_flags != fuzzy_flags) [[unlikely]] {
        build_fuzzy_table(fuzzy_flags, tl_table);
        tl_flags = fuzzy_flags;
    }
    return tl_table;
}

struct NameToken {
    u16  byte_start;
    u16  byte_end;
    u16  cjk_offset; // 0xFFFFu if non-CJK
    char ascii_ch;   // lowercased ASCII if cp < 0x80, else 0
};

// Core bitset DP matcher returning the matched UTF-8 byte span (or {0, 0} if no match).
MatchSpan match_pinyin_span_impl(std::string_view utf8_name,
                                 std::string_view query_lower,
                                 u16 fuzzy_flags) noexcept {
    const size_t Q = query_lower.size();
    if (Q == 0 || Q > 64 || utf8_name.empty()) return {};

    // Ultra-fast ASCII rejection: if no byte >= 0x80, there cannot be any CJK character!
    bool has_high_byte = false;
    for (char c : utf8_name) {
        if (static_cast<u8>(c) >= 0x80u) { has_high_byte = true; break; }
    }
    if (!has_high_byte) return {};

    init_pinyin_table();

    NameToken tokens[512];
    size_t n_tokens = 0;
    bool has_cjk = false;
    size_t pos = 0;
    while (pos < utf8_name.size() && n_tokens < 512) {
        const u16 b_start = static_cast<u16>(pos);
        const u32 cp = decode_utf8(utf8_name, pos);
        const u16 b_end = static_cast<u16>(pos);
        NameToken& tok = tokens[n_tokens++];
        tok.byte_start = b_start;
        tok.byte_end   = b_end;
        if (cp < 0x80u) {
            tok.cjk_offset = 0xFFFFu;
            tok.ascii_ch   = ascii_lower(static_cast<char>(cp));
        } else if (cp >= kPinyinRangeStart && cp <= kPinyinRangeEnd) {
            tok.cjk_offset = static_cast<u16>(cp - kPinyinRangeStart);
            tok.ascii_ch   = 0;
            has_cjk = true;
        } else {
            tok.cjk_offset = 0xFFFFu;
            tok.ascii_ch   = 0;
        }
    }
    if (!has_cjk) return {};

    const FuzzySyllableTable& table = get_fuzzy_table(fuzzy_flags);
    const char* q = query_lower.data();

    for (size_t start_t = 0; start_t < n_tokens; ++start_t) {
        u64 reach = 1ULL;
        for (size_t t = start_t; t < n_tokens && reach != 0; ++t) {
            const NameToken& tok = tokens[t];
            u64 next_reach = 0;

            if (tok.cjk_offset == 0xFFFFu) {
                if (tok.ascii_ch == 0) break;
                u64 bits = reach;
                while (bits != 0) {
                    const u32 p = static_cast<u32>(std::countr_zero(bits));
                    bits &= (bits - 1ULL);
                    if (tok.ascii_ch == q[p]) {
                        if (p + 1 == Q) {
                            return MatchSpan{
                                tokens[start_t].byte_start,
                                static_cast<u16>(tok.byte_end - tokens[start_t].byte_start)
                            };
                        }
                        next_reach |= (1ULL << (p + 1));
                    }
                }
            } else {
                u16 syl_ids[4];
                const u32 n_syl = get_syllable_ids(tok.cjk_offset, syl_ids);
                if (n_syl == 0) break;

                u64 bits = reach;
                while (bits != 0) {
                    const u32 p = static_cast<u32>(std::countr_zero(bits));
                    bits &= (bits - 1ULL);
                    const size_t rem = Q - p;
                    const char qp = q[p];

                    for (u32 si = 0; si < n_syl; ++si) {
                        const auto& fe = table.entries[syl_ids[si]];
                        for (u8 vi = 0; vi < fe.count; ++vi) {
                            const auto& v = fe.vars[vi];
                            if (v.s[0] != qp) continue;

                            // Case 1: Query finishes inside (or exactly at the end of) this syllable
                            if (rem <= v.len) {
                                if (rem == 1 || std::memcmp(q + p + 1, v.s + 1, rem - 1) == 0) {
                                    return MatchSpan{
                                        tokens[start_t].byte_start,
                                        static_cast<u16>(tok.byte_end - tokens[start_t].byte_start)
                                    };
                                }
                            } else {
                                // Case 2: Full syllable match + more query characters follow
                                if (v.len == 1 || std::memcmp(q + p + 1, v.s + 1, v.len - 1) == 0) {
                                    next_reach |= (1ULL << (p + v.len));
                                }
                            }
                            // Case 3: Single-letter initial (简拼) advance (valid whenever rem > 1)
                            if (rem > 1) {
                                next_reach |= (1ULL << (p + 1));
                                // Case 4: Digraph initial (zh/ch/sh) advance (e.g. "zhwgl" -> 中文管理)
                                if (v.len >= 2 && v.s[1] == 'h' &&
                                    (v.s[0] == 'z' || v.s[0] == 'c' || v.s[0] == 's') &&
                                    rem > 2 && q[p + 1] == 'h') {
                                    next_reach |= (1ULL << (p + 2));
                                }
                            }
                        }
                    }
                }
            }
            reach = next_reach;
        }
    }

    return {};
}

} // namespace

void init_pinyin_table() noexcept {
    std::call_once(g_init_flag, init_polyphone_bitset);
}

char cjk_pinyin_initial(u32 cp) noexcept {
    if (cp >= kPinyinRangeStart && cp <= kPinyinRangeEnd) {
        const u16 sid = kPinyinPrimaryTable[cp - kPinyinRangeStart];
        if (sid != 0) return kPinyinSyllables[sid][0];
    }
    return 0;
}

std::string_view cjk_pinyin_primary(u32 cp) noexcept {
    if (cp >= kPinyinRangeStart && cp <= kPinyinRangeEnd) {
        const u16 sid = kPinyinPrimaryTable[cp - kPinyinRangeStart];
        if (sid != 0) return kPinyinSyllables[sid];
    }
    return {};
}

bool contains_cjk_utf8(std::string_view utf8) noexcept {
    size_t i = 0;
    while (i < utf8.size()) {
        const u8 b = static_cast<u8>(utf8[i]);
        if (b < 0x80u) {
            ++i;
            continue;
        }
        const u32 cp = decode_utf8(utf8, i);
        if (cp >= kPinyinRangeStart && cp <= kPinyinRangeEnd) return true;
    }
    return false;
}

std::string extract_pinyin_initials(std::string_view utf8) {
    if (!contains_cjk_utf8(utf8)) return {};
    init_pinyin_table();

    std::string out;
    out.reserve(utf8.size());
    size_t i = 0;
    while (i < utf8.size()) {
        const u32 cp = decode_utf8(utf8, i);
        if (cp < 0x80u) {
            out.push_back(ascii_lower(static_cast<char>(cp)));
        } else if (cp >= kPinyinRangeStart && cp <= kPinyinRangeEnd) {
            const char init = cjk_pinyin_initial(cp);
            out.push_back(init ? init : '?');
        } else {
            out.push_back('?');
        }
    }
    return out;
}

u32 compute_pinyin_char_mask(std::string_view utf8_name) noexcept {
    if (utf8_name.empty()) return 0u;
    // Fast scan for any non-ASCII byte
    bool has_high = false;
    for (char c : utf8_name) {
        if (static_cast<u8>(c) >= 0x80u) { has_high = true; break; }
    }
    if (!has_high) return 0u;

    init_pinyin_table();

    u32 mask = 0u;
    bool has_cjk = false;
    size_t i = 0;
    while (i < utf8_name.size()) {
        const u32 cp = decode_utf8(utf8_name, i);
        if (cp < 0x80u) {
            mask |= ascii_char_bit(static_cast<char>(cp));
        } else if (cp >= kPinyinRangeStart && cp <= kPinyinRangeEnd) {
            has_cjk = true;
            u16 syl_ids[4];
            const u32 n_syl = get_syllable_ids(cp - kPinyinRangeStart, syl_ids);
            for (u32 si = 0; si < n_syl; ++si) {
                mask |= syllable_char_bits(syl_ids[si]);
            }
        }
    }
    return has_cjk ? mask : 0u;
}

FuzzyCharFilter build_fuzzy_char_filter(std::string_view query_lower, u16 fuzzy_flags) noexcept {
    FuzzyCharFilter f{};
    fuzzy_flags &= kFuzzyAll;

    auto add_any_of = [&](u32 m) noexcept {
        for (u8 i = 0; i < f.any_count; ++i) {
            if (f.any_of_masks[i] == m) return;
        }
        if (f.any_count < 5) {
            f.any_of_masks[f.any_count++] = m;
        }
    };

    constexpr u16 kAnyNasal = kFuzzyAn_Ang | kFuzzyEn_Eng | kFuzzyIn_Ing |
                              kFuzzyIan_Iang | kFuzzyUan_Uang;
    auto letter_bit = [](char ch) noexcept -> u32 {
        return 1u << static_cast<u32>(ch - 'a');
    };

    for (size_t i = 0; i < query_lower.size(); ++i) {
        const char c = ascii_lower(query_lower[i]);
        const char prev = (i > 0) ? ascii_lower(query_lower[i - 1]) : '\0';

        if (c < 'a' || c > 'z') {
            f.exact_req_mask |= ascii_char_bit(c);
            continue;
        }

        if (c == 'h') {
            const bool skip_h =
                (prev == 'z' && (fuzzy_flags & kFuzzyZ_Zh)) ||
                (prev == 'c' && (fuzzy_flags & kFuzzyC_Ch)) ||
                (prev == 's' && (fuzzy_flags & kFuzzyS_Sh));
            if (!skip_h) {
                if (fuzzy_flags & kFuzzyH_F) add_any_of(letter_bit('h') | letter_bit('f'));
                else f.exact_req_mask |= letter_bit('h');
            }
        } else if (c == 'f') {
            if (fuzzy_flags & kFuzzyH_F) add_any_of(letter_bit('h') | letter_bit('f'));
            else f.exact_req_mask |= letter_bit('f');
        } else if (c == 'g') {
            const bool skip_g = (prev == 'n' && (fuzzy_flags & kAnyNasal) != 0);
            if (!skip_g) {
                if (fuzzy_flags & kFuzzyG_K) add_any_of(letter_bit('g') | letter_bit('k'));
                else f.exact_req_mask |= letter_bit('g');
            }
        } else if (c == 'k') {
            if (fuzzy_flags & kFuzzyG_K) add_any_of(letter_bit('g') | letter_bit('k'));
            else f.exact_req_mask |= letter_bit('k');
        } else if (c == 'n') {
            if (fuzzy_flags & kFuzzyN_L) add_any_of(letter_bit('n') | letter_bit('l'));
            else f.exact_req_mask |= letter_bit('n');
        } else if (c == 'r') {
            if (fuzzy_flags & kFuzzyR_L) add_any_of(letter_bit('r') | letter_bit('l'));
            else f.exact_req_mask |= letter_bit('r');
        } else if (c == 'l') {
            u32 m = letter_bit('l');
            if (fuzzy_flags & kFuzzyN_L) m |= letter_bit('n');
            if (fuzzy_flags & kFuzzyR_L) m |= letter_bit('r');
            if (m == letter_bit('l')) f.exact_req_mask |= m;
            else add_any_of(m);
        } else {
            f.exact_req_mask |= letter_bit(c);
        }
    }

    return f;
}

bool match_pinyin_fuzzy(std::string_view utf8_name,
                        std::string_view query_lower,
                        u16 fuzzy_flags) noexcept {
    return match_pinyin_span_impl(utf8_name, query_lower, fuzzy_flags).length > 0;
}

MatchSpan find_pinyin_highlight_span(std::string_view utf8_name,
                                     std::string_view query_lower,
                                     u16 fuzzy_flags) noexcept {
    return match_pinyin_span_impl(utf8_name, query_lower, fuzzy_flags);
}

} // namespace hs

#pragma once

#include "core/types.h"
#include <string>
#include <string_view>

namespace hs {

// Initializes the 20KB Unicode CJK -> Pinyin initial lookup table (idempotent, < 0.5 ms).
void init_pinyin_table() noexcept;

// Returns lowercase ASCII initial ('a'..'z') for a CJK codepoint U+4E00..U+9FA5, or 0 if unknown.
char cjk_pinyin_initial(u32 codepoint) noexcept;

// Checks if UTF-8 string contains any CJK Unified Ideograph (U+4E00..U+9FA5).
bool contains_cjk_utf8(std::string_view utf8) noexcept;

// Extracts compact lowercase Pinyin initials string for a UTF-8 filename.
// ASCII chars are kept as lowercased ASCII; CJK chars become their single initial letter.
// Pure ASCII inputs return empty string (callers skip storing redundant Pinyin for ASCII).
std::string extract_pinyin_initials(std::string_view utf8);

// Finds the UTF-8 byte span in `utf8_name` corresponding to a matched Pinyin-initial substring.
// Returns {0, 0} if not found.
MatchSpan find_pinyin_highlight_span(std::string_view utf8_name, std::string_view needle_lower) noexcept;

} // namespace hs

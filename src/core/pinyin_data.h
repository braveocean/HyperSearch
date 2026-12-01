#pragma once

#include "core/types.h"

namespace hs {

inline constexpr u32 kPinyinRangeStart = 0x4E00u;
inline constexpr u32 kPinyinRangeEnd = 0x9FA5u;
inline constexpr u32 kPinyinRangeCount = 20902u;
inline constexpr u32 kPinyinSyllableCount = 411u;
inline constexpr u32 kPinyinPolyphoneCount = 101u;

struct PinyinPolyphoneEntry {
    u16 cp_offset; // cp - kPinyinRangeStart
    u16 syl_id;    // index into kPinyinSyllables (1..kPinyinSyllableCount-1)
};

extern const char* const kPinyinSyllables[kPinyinSyllableCount];
extern const u16 kPinyinPrimaryTable[kPinyinRangeCount];
extern const PinyinPolyphoneEntry kPinyinPolyphones[kPinyinPolyphoneCount];

} // namespace hs

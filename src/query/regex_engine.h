#pragma once

#include "core/types.h"
#include <array>
#include <string>
#include <string_view>
#include <vector>

namespace hs {

// Zero-dependency linear-time Thompson NFA regex engine (O(N * states), guaranteed no catastrophic backtracking)
// enhanced with automatic AVX2 mandatory-literal prefiltering!
class RegexEngine {
public:
    RegexEngine() = default;

    bool compile(std::string_view pattern, bool case_sensitive);
    [[nodiscard]] bool valid() const noexcept { return valid_; }
    [[nodiscard]] bool search(std::string_view text) const noexcept;
    [[nodiscard]] const std::string& literal_prefilter() const noexcept { return prefilter_; }
    [[nodiscard]] bool case_sensitive() const noexcept { return case_sensitive_; }

private:
    enum class Op : u8 {
        Char,
        Any,        // '.' (any byte except '\n')
        Class,      // 256-bit byte class
        AnchorStart,// '^'
        AnchorEnd,  // '$'
        Split,      // epsilon branch to out1 and out2
        Match
    };

    struct State {
        Op  op = Op::Match;
        u8  ch = 0;
        u16 class_idx = 0;
        i32 out1 = -1;
        i32 out2 = -1;
    };

    struct CharClass {
        std::array<u64, 4> bits{};
        void set(u8 c) noexcept { bits[c >> 6] |= (1ULL << (c & 63)); }
        [[nodiscard]] bool test(u8 c) const noexcept { return (bits[c >> 6] & (1ULL << (c & 63))) != 0; }
        void invert() noexcept { for (auto& b : bits) b = ~b; }
    };

    bool run_nfa(std::string_view text) const noexcept;
    void extract_prefilter(std::string_view pattern);

    std::vector<State>     states_;
    std::vector<CharClass> classes_;
    i32                    start_state_ = -1;
    bool                   anchored_start_ = false;
    bool                   case_sensitive_ = false;
    bool                   valid_ = false;
    std::string            prefilter_; // already lowercased when !case_sensitive_
};

} // namespace hs

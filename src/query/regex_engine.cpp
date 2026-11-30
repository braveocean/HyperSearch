#include "query/regex_engine.h"
#include "core/simd_search.h"
#include "core/utf8.h"

#include <algorithm>
#include <cctype>

namespace hs {

namespace {

struct Frag {
    i32 start = -1;
    std::vector<i32*> outs; // indices stored as (state_idx * 2 + slot)
};

// Safer index-based patch list (immune to vector reallocation)
struct PatchFrag {
    i32 start = -1;
    std::vector<u32> out_slots; // (state_idx << 1) | (0 for out1, 1 for out2)
};

} // namespace

bool RegexEngine::compile(std::string_view pattern, bool case_sensitive) {
    states_.clear();
    classes_.clear();
    start_state_ = -1;
    anchored_start_ = false;
    case_sensitive_ = case_sensitive;
    valid_ = false;
    prefilter_.clear();

    if (pattern.empty()) {
        State m{};
        m.op = Op::Match;
        states_.push_back(m);
        start_state_ = 0;
        valid_ = true;
        return true;
    }

    auto add_state = [&](State s) -> i32 {
        const i32 id = static_cast<i32>(states_.size());
        states_.push_back(s);
        return id;
    };

    auto patch = [&](const std::vector<u32>& slots, i32 target) {
        for (u32 slot : slots) {
            const u32 idx = slot >> 1;
            if (slot & 1u) states_[idx].out2 = target;
            else states_[idx].out1 = target;
        }
    };

    auto add_char_to_class = [&](CharClass& cc, u8 ch) {
        if (case_sensitive_) {
            cc.set(ch);
        } else {
            cc.set(static_cast<u8>(ascii_lower(static_cast<char>(ch))));
            if (ch >= 'a' && ch <= 'z') cc.set(static_cast<u8>(ch - 32));
            else if (ch >= 'A' && ch <= 'Z') cc.set(static_cast<u8>(ch + 32));
        }
    };

    auto fill_shorthand = [&](CharClass& cc, char code) {
        auto add_range = [&](u8 a, u8 b) {
            for (u32 c = a; c <= b; ++c) cc.set(static_cast<u8>(c));
        };
        if (code == 'd' || code == 'D') {
            CharClass tmp{};
            add_range('0', '9');
            if (code == 'D') tmp.invert();
            for (int i = 0; i < 4; ++i) cc.bits[i] |= tmp.bits[i];
        } else if (code == 'w' || code == 'W') {
            CharClass tmp{};
            add_range('0', '9');
            add_range('A', 'Z');
            add_range('a', 'z');
            tmp.set('_');
            if (code == 'W') tmp.invert();
            for (int i = 0; i < 4; ++i) cc.bits[i] |= tmp.bits[i];
        } else if (code == 's' || code == 'S') {
            CharClass tmp{};
            tmp.set(' '); tmp.set('\t'); tmp.set('\r'); tmp.set('\n'); tmp.set('\f'); tmp.set('\v');
            if (code == 'S') tmp.invert();
            for (int i = 0; i < 4; ++i) cc.bits[i] |= tmp.bits[i];
        }
    };

    size_t pos = 0;
    bool parse_err = false;

    auto clone_frag = [&](const PatchFrag& src) -> PatchFrag {
        // Not needed unless {m,n} repeats; keep simple bounded clone helper
        (void)src;
        return {};
    };
    (void)clone_frag;

    // Recursive-descent regex -> Thompson NFA builder
    struct Parser {
        std::string_view pat;
        size_t pos = 0;
        bool err = false;
        RegexEngine* self = nullptr;

        i32 add_state(State s) {
            if (self->states_.size() > 4096) { err = true; return 0; }
            const i32 id = static_cast<i32>(self->states_.size());
            self->states_.push_back(s);
            return id;
        }

        void patch(const std::vector<u32>& slots, i32 target) {
            for (u32 slot : slots) {
                const u32 idx = slot >> 1;
                if (slot & 1u) self->states_[idx].out2 = target;
                else self->states_[idx].out1 = target;
            }
        }

        PatchFrag make_empty() {
            const i32 s = add_state(State{ Op::Split, 0, 0, -1, -1 });
            // Actually just a single-out pass-through via Split with single slot
            return PatchFrag{ s, { static_cast<u32>(s) << 1 } };
        }

        PatchFrag concat(PatchFrag a, PatchFrag b) {
            if (a.start < 0) return b;
            if (b.start < 0) return a;
            patch(a.out_slots, b.start);
            return PatchFrag{ a.start, std::move(b.out_slots) };
        }

        PatchFrag parse_alt() {
            PatchFrag left = parse_concat();
            while (!err && pos < pat.size() && pat[pos] == '|') {
                ++pos;
                PatchFrag right = parse_concat();
                if (left.start < 0) left = make_empty();
                if (right.start < 0) right = make_empty();
                const i32 sp = add_state(State{ Op::Split, 0, 0, left.start, right.start });
                std::vector<u32> outs = std::move(left.out_slots);
                outs.insert(outs.end(), right.out_slots.begin(), right.out_slots.end());
                left = PatchFrag{ sp, std::move(outs) };
            }
            return left;
        }

        PatchFrag parse_concat() {
            PatchFrag res{};
            while (!err && pos < pat.size() && pat[pos] != ')' && pat[pos] != '|') {
                PatchFrag atom = parse_quantified();
                res = concat(std::move(res), std::move(atom));
            }
            return res;
        }

        PatchFrag parse_quantified() {
            const size_t atom_start_pos = pos;
            PatchFrag atom = parse_atom();
            if (err || atom.start < 0) return atom;

            while (!err && pos < pat.size()) {
                const char c = pat[pos];
                if (c == '*') {
                    ++pos;
                    if (pos < pat.size() && pat[pos] == '?') ++pos; // non-greedy (same match existence)
                    const i32 sp = add_state(State{ Op::Split, 0, 0, atom.start, -1 });
                    patch(atom.out_slots, sp);
                    atom = PatchFrag{ sp, { (static_cast<u32>(sp) << 1) | 1u } };
                } else if (c == '+') {
                    ++pos;
                    if (pos < pat.size() && pat[pos] == '?') ++pos;
                    const i32 sp = add_state(State{ Op::Split, 0, 0, atom.start, -1 });
                    patch(atom.out_slots, sp);
                    atom = PatchFrag{ atom.start, { (static_cast<u32>(sp) << 1) | 1u } };
                } else if (c == '?') {
                    ++pos;
                    if (pos < pat.size() && pat[pos] == '?') ++pos;
                    const i32 sp = add_state(State{ Op::Split, 0, 0, atom.start, -1 });
                    atom.out_slots.push_back((static_cast<u32>(sp) << 1) | 1u);
                    atom = PatchFrag{ sp, std::move(atom.out_slots) };
                } else if (c == '{') {
                    // Bounded repetition {m}, {m,}, {m,n}
                    size_t save = pos;
                    ++pos;
                    int min_rep = 0, max_rep = -1;
                    bool has_min = false, has_comma = false, has_max = false;
                    while (pos < pat.size() && std::isdigit(static_cast<unsigned char>(pat[pos]))) {
                        has_min = true;
                        min_rep = min_rep * 10 + (pat[pos++] - '0');
                    }
                    if (pos < pat.size() && pat[pos] == ',') {
                        has_comma = true;
                        ++pos;
                        max_rep = 0;
                        while (pos < pat.size() && std::isdigit(static_cast<unsigned char>(pat[pos]))) {
                            has_max = true;
                            max_rep = max_rep * 10 + (pat[pos++] - '0');
                        }
                        if (!has_max) max_rep = -1; // unbounded
                    } else {
                        max_rep = min_rep;
                    }
                    if (!has_min || pos >= pat.size() || pat[pos] != '}' || min_rep > 32 || max_rep > 32) {
                        pos = save;
                        break;
                    }
                    ++pos; // consume '}'
                    if (pos < pat.size() && pat[pos] == '?') ++pos;
                    const size_t after_q = pos;

                    // Re-parse atom sub-expression to repeat cleanly
                    PatchFrag built{};
                    auto reparse_once = [&]() -> PatchFrag {
                        const size_t saved = pos;
                        pos = atom_start_pos;
                        PatchFrag f = parse_atom();
                        pos = saved;
                        return f;
                    };
                    if (min_rep == 0) {
                        built = make_empty();
                    } else {
                        built = std::move(atom);
                        for (int k = 1; k < min_rep; ++k) {
                            built = concat(std::move(built), reparse_once());
                        }
                    }
                    if (max_rep < 0) {
                        PatchFrag tail = reparse_once();
                        const i32 sp = add_state(State{ Op::Split, 0, 0, tail.start, -1 });
                        patch(tail.out_slots, sp);
                        PatchFrag star{ sp, { (static_cast<u32>(sp) << 1) | 1u } };
                        built = concat(std::move(built), std::move(star));
                    } else {
                        for (int k = min_rep; k < max_rep; ++k) {
                            PatchFrag opt = reparse_once();
                            const i32 sp = add_state(State{ Op::Split, 0, 0, opt.start, -1 });
                            opt.out_slots.push_back((static_cast<u32>(sp) << 1) | 1u);
                            built = concat(std::move(built), PatchFrag{ sp, std::move(opt.out_slots) });
                        }
                    }
                    pos = after_q;
                    atom = std::move(built);
                } else {
                    break;
                }
            }
            return atom;
        }

        PatchFrag parse_class() {
            ++pos; // consume '['
            bool neg = false;
            if (pos < pat.size() && pat[pos] == '^') { neg = true; ++pos; }
            CharClass cc{};
            bool first = true;
            auto add_ch = [&](u8 ch) {
                if (self->case_sensitive_) cc.set(ch);
                else {
                    cc.set(static_cast<u8>(ascii_lower(static_cast<char>(ch))));
                    if (ch >= 'a' && ch <= 'z') cc.set(static_cast<u8>(ch - 32));
                    else if (ch >= 'A' && ch <= 'Z') cc.set(static_cast<u8>(ch + 32));
                }
            };
            while (pos < pat.size() && (first || pat[pos] != ']')) {
                first = false;
                u8 ch = static_cast<u8>(pat[pos++]);
                if (ch == '\\' && pos < pat.size()) {
                    const char esc = pat[pos++];
                    if (esc == 'd' || esc == 'D' || esc == 'w' || esc == 'W' || esc == 's' || esc == 'S') {
                        CharClass tmp{};
                        auto ar = [&](u8 a, u8 b) { for (u32 x = a; x <= b; ++x) tmp.set(static_cast<u8>(x)); };
                        if (esc == 'd' || esc == 'D') { ar('0', '9'); if (esc == 'D') tmp.invert(); }
                        else if (esc == 'w' || esc == 'W') { ar('0','9'); ar('A','Z'); ar('a','z'); tmp.set('_'); if (esc == 'W') tmp.invert(); }
                        else { tmp.set(' '); tmp.set('\t'); tmp.set('\r'); tmp.set('\n'); if (esc == 'S') tmp.invert(); }
                        for (int k = 0; k < 4; ++k) cc.bits[k] |= tmp.bits[k];
                        continue;
                    }
                    ch = static_cast<u8>(esc);
                }
                if (pos + 1 < pat.size() && pat[pos] == '-' && pat[pos + 1] != ']') {
                    ++pos; // '-'
                    u8 hi = static_cast<u8>(pat[pos++]);
                    if (hi == '\\' && pos < pat.size()) hi = static_cast<u8>(pat[pos++]);
                    if (ch <= hi) {
                        for (u32 x = ch; x <= hi; ++x) add_ch(static_cast<u8>(x));
                    }
                } else {
                    add_ch(ch);
                }
            }
            if (pos >= pat.size() || pat[pos] != ']') { err = true; return {}; }
            ++pos; // consume ']'
            if (neg) cc.invert();
            const u16 cidx = static_cast<u16>(self->classes_.size());
            self->classes_.push_back(cc);
            const i32 s = add_state(State{ Op::Class, 0, cidx, -1, -1 });
            return PatchFrag{ s, { static_cast<u32>(s) << 1 } };
        }

        PatchFrag parse_atom() {
            if (pos >= pat.size()) return {};
            const char c = pat[pos];
            if (c == '(') {
                ++pos;
                if (pos + 1 < pat.size() && pat[pos] == '?' && pat[pos + 1] == ':') pos += 2;
                PatchFrag inner = parse_alt();
                if (pos >= pat.size() || pat[pos] != ')') { err = true; return {}; }
                ++pos;
                return inner.start < 0 ? make_empty() : inner;
            }
            if (c == '[') return parse_class();
            if (c == '.') {
                ++pos;
                const i32 s = add_state(State{ Op::Any, 0, 0, -1, -1 });
                return PatchFrag{ s, { static_cast<u32>(s) << 1 } };
            }
            if (c == '^') {
                ++pos;
                const i32 s = add_state(State{ Op::AnchorStart, 0, 0, -1, -1 });
                return PatchFrag{ s, { static_cast<u32>(s) << 1 } };
            }
            if (c == '$') {
                ++pos;
                const i32 s = add_state(State{ Op::AnchorEnd, 0, 0, -1, -1 });
                return PatchFrag{ s, { static_cast<u32>(s) << 1 } };
            }
            if (c == '\\') {
                ++pos;
                if (pos >= pat.size()) { err = true; return {}; }
                const char esc = pat[pos++];
                if (esc == 'd' || esc == 'D' || esc == 'w' || esc == 'W' || esc == 's' || esc == 'S') {
                    CharClass cc{};
                    auto ar = [&](u8 a, u8 b) { for (u32 x = a; x <= b; ++x) cc.set(static_cast<u8>(x)); };
                    if (esc == 'd' || esc == 'D') { ar('0', '9'); if (esc == 'D') cc.invert(); }
                    else if (esc == 'w' || esc == 'W') { ar('0','9'); ar('A','Z'); ar('a','z'); cc.set('_'); if (esc == 'W') cc.invert(); }
                    else { cc.set(' '); cc.set('\t'); cc.set('\r'); cc.set('\n'); if (esc == 'S') cc.invert(); }
                    const u16 cidx = static_cast<u16>(self->classes_.size());
                    self->classes_.push_back(cc);
                    const i32 s = add_state(State{ Op::Class, 0, cidx, -1, -1 });
                    return PatchFrag{ s, { static_cast<u32>(s) << 1 } };
                }
                const u8 lit = self->case_sensitive_ ? static_cast<u8>(esc)
                                                     : static_cast<u8>(ascii_lower(esc));
                const i32 s = add_state(State{ Op::Char, lit, 0, -1, -1 });
                return PatchFrag{ s, { static_cast<u32>(s) << 1 } };
            }
            ++pos;
            const u8 lit = self->case_sensitive_ ? static_cast<u8>(c)
                                                 : static_cast<u8>(ascii_lower(c));
            const i32 s = add_state(State{ Op::Char, lit, 0, -1, -1 });
            return PatchFrag{ s, { static_cast<u32>(s) << 1 } };
        }
    };

    (void)add_state;
    (void)patch;
    (void)add_char_to_class;
    (void)fill_shorthand;
    (void)pos;
    (void)parse_err;

    Parser p{ pattern, 0, false, this };
    PatchFrag body = p.parse_alt();
    if (p.err || p.pos != pattern.size()) {
        states_.clear();
        return false;
    }

    const i32 match_st = p.add_state(State{ Op::Match, 0, 0, -1, -1 });
    if (body.start < 0) {
        start_state_ = match_st;
    } else {
        p.patch(body.out_slots, match_st);
        start_state_ = body.start;
    }

    anchored_start_ = (!pattern.empty() && pattern[0] == '^' && pattern.find('|') == std::string_view::npos);
    extract_prefilter(pattern);
    valid_ = !p.err;
    return valid_;
}

void RegexEngine::extract_prefilter(std::string_view pattern) {
    // Only extract mandatory literal if there is no top-level '|' alternation
    int depth = 0;
    bool in_class = false;
    for (size_t i = 0; i < pattern.size(); ++i) {
        const char c = pattern[i];
        if (c == '\\' && i + 1 < pattern.size()) { ++i; continue; }
        if (c == '[') in_class = true;
        else if (c == ']') in_class = false;
        else if (!in_class) {
            if (c == '(') ++depth;
            else if (c == ')') --depth;
            else if (c == '|' && depth == 0) return; // Top-level OR -> no single mandatory literal
        }
    }

    // Collect longest contiguous mandatory literal run at depth == 0
    std::string best, cur;
    depth = 0;
    in_class = false;
    for (size_t i = 0; i < pattern.size(); ++i) {
        const char c = pattern[i];
        if (in_class) {
            if (c == '\\' && i + 1 < pattern.size()) ++i;
            else if (c == ']') in_class = false;
            continue;
        }
        if (c == '[') {
            if (cur.size() > best.size()) best = cur;
            cur.clear();
            in_class = true;
            continue;
        }
        if (c == '(') {
            if (cur.size() > best.size()) best = cur;
            cur.clear();
            ++depth;
            continue;
        }
        if (c == ')') {
            if (cur.size() > best.size()) best = cur;
            cur.clear();
            if (depth > 0) --depth;
            continue;
        }
        if (depth > 0) continue;

        auto next_is_optional = [&](size_t idx) -> bool {
            if (idx + 1 >= pattern.size()) return false;
            const char nx = pattern[idx + 1];
            return nx == '*' || nx == '?' || (nx == '{' && idx + 2 < pattern.size() && pattern[idx + 2] == '0');
        };

        if (c == '\\' && i + 1 < pattern.size()) {
            const char esc = pattern[i + 1];
            if (esc == 'd' || esc == 'D' || esc == 'w' || esc == 'W' || esc == 's' || esc == 'S' || esc == 'b') {
                if (cur.size() > best.size()) best = cur;
                cur.clear();
            } else if (!next_is_optional(i + 1)) {
                cur.push_back(case_sensitive_ ? esc : ascii_lower(esc));
            } else {
                if (cur.size() > best.size()) best = cur;
                cur.clear();
            }
            ++i;
            continue;
        }

        if (c == '.' || c == '^' || c == '$' || c == '*' || c == '+' || c == '?' || c == '{' || c == '}') {
            if (cur.size() > best.size()) best = cur;
            cur.clear();
            continue;
        }

        if (next_is_optional(i)) {
            if (cur.size() > best.size()) best = cur;
            cur.clear();
            continue;
        }
        cur.push_back(case_sensitive_ ? c : ascii_lower(c));
    }
    if (cur.size() > best.size()) best = cur;
    if (best.size() >= 2) prefilter_ = std::move(best);
}

bool RegexEngine::run_nfa(std::string_view text) const noexcept {
    const size_t nstates = states_.size();
    if (nstates == 0 || start_state_ < 0) return false;

    // Stack-allocated state lists for typical regexes (< 256 states) -> zero heap allocation!
    u32 visited_buf[256];
    i32 cur_buf[256];
    i32 nxt_buf[256];

    std::vector<u32> visited_vec;
    std::vector<i32> cur_vec, nxt_vec;
    u32* visited = visited_buf;
    i32* cur = cur_buf;
    i32* nxt = nxt_buf;

    if (nstates > 256) {
        visited_vec.assign(nstates, 0);
        cur_vec.resize(nstates);
        nxt_vec.resize(nstates);
        visited = visited_vec.data();
        cur = cur_vec.data();
        nxt = nxt_vec.data();
    } else {
        std::memset(visited_buf, 0, nstates * sizeof(u32));
    }

    u32 gen = 1;
    auto add_closure = [&](i32 s, i32* list, size_t& count, size_t str_pos) noexcept -> bool {
        // Iterative stack for epsilon closure
        i32 stack[256];
        size_t sp = 0;
        if (s >= 0) stack[sp++] = s;
        while (sp > 0) {
            const i32 st = stack[--sp];
            if (st < 0 || visited[st] == gen) continue;
            visited[st] = gen;
            const State& node = states_[st];
            if (node.op == Op::Match) return true;
            if (node.op == Op::Split) {
                if (node.out2 >= 0 && sp < 256) stack[sp++] = node.out2;
                if (node.out1 >= 0 && sp < 256) stack[sp++] = node.out1;
            } else if (node.op == Op::AnchorStart) {
                if (str_pos == 0 && node.out1 >= 0 && sp < 256) stack[sp++] = node.out1;
            } else if (node.op == Op::AnchorEnd) {
                if (str_pos == text.size() && node.out1 >= 0 && sp < 256) stack[sp++] = node.out1;
            } else {
                list[count++] = st;
            }
        }
        return false;
    };

    size_t cur_cnt = 0;
    if (add_closure(start_state_, cur, cur_cnt, 0)) return true;

    for (size_t i = 0; i < text.size(); ++i) {
        const u8 raw_c = static_cast<u8>(text[i]);
        const u8 cmp_c = case_sensitive_ ? raw_c : static_cast<u8>(ascii_lower(static_cast<char>(raw_c)));

        ++gen;
        size_t nxt_cnt = 0;
        for (size_t k = 0; k < cur_cnt; ++k) {
            const State& node = states_[cur[k]];
            bool matched = false;
            if (node.op == Op::Char) matched = (cmp_c == node.ch);
            else if (node.op == Op::Any) matched = (raw_c != '\n');
            else if (node.op == Op::Class) matched = classes_[node.class_idx].test(raw_c);

            if (matched && add_closure(node.out1, nxt, nxt_cnt, i + 1)) {
                return true;
            }
        }

        // Unanchored search: also seed start_state_ at next position (Thompson O(N*M) unanchored trick!)
        if (!anchored_start_) {
            if (add_closure(start_state_, nxt, nxt_cnt, i + 1)) return true;
        }

        std::swap(cur, nxt);
        cur_cnt = nxt_cnt;
        if (cur_cnt == 0 && anchored_start_) return false;
    }

    return false;
}

bool RegexEngine::search(std::string_view text) const noexcept {
    if (!valid_) return false;
    if (!prefilter_.empty()) {
        if (case_sensitive_) {
            if (!contains_case_simd(text, prefilter_)) return false;
        } else {
            if (!contains_nocase_simd(text, prefilter_)) return false;
        }
    }
    return run_nfa(text);
}

} // namespace hs

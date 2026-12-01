#include "query/query_parser.h"
#include "core/utf8.h"

#include <windows.h>
#include <algorithm>
#include <cctype>
#include <cstdio>

namespace hs {

int QueryTerm::cost() const noexcept {
    switch (kind) {
        case TermKind::FileOnly:
        case TermKind::FolderOnly:    return 1;
        case TermKind::ExtList:       return 2;
        case TermKind::SizeRange:
        case TermKind::DateModRange:
        case TermKind::DateCreRange:
        case TermKind::AttribMask:
        case TermKind::LenRange:
        case TermKind::DepthRange:    return 3;
        case TermKind::ParentPath:
        case TermKind::PathSubstr:    return 5;
        case TermKind::ExactName:     return 8;
        case TermKind::Substring:     return 10;
        case TermKind::Wildcard:      return 20;
        case TermKind::Regex:         return 30;
        case TermKind::EmptyDir:      return 40;
        case TermKind::ContentSearch: return 1000;
    }
    return 50;
}

const std::vector<std::string>& get_filter_extensions(QuickFilter f) {
    static const std::vector<std::string> kEmpty;
    static const std::vector<std::string> kCode = {
        "c","cc","cpp","cxx","h","hh","hpp","hxx","hlsl","glsl","rs","go","py","js","ts","tsx","jsx",
        "cs","java","kt","swift","cmake","txt","md","json","yaml","yml","toml","xml","ini","lua","sh","ps1"
    };
    static const std::vector<std::string> kDoc = {
        "doc","docx","pdf","md","txt","rtf","odt","xls","xlsx","csv","ppt","pptx","wps","epub"
    };
    static const std::vector<std::string> kPic = {
        "png","jpg","jpeg","gif","bmp","webp","svg","ico","tif","tiff","psd","dds","tga","hdr","exr","heic","avif"
    };
    static const std::vector<std::string> kVideo = {
        "mp4","mkv","avi","mov","wmv","flv","webm","m4v","mpg","mpeg","ts","rmvb"
    };
    static const std::vector<std::string> kAudio = {
        "mp3","wav","flac","aac","ogg","m4a","wma","opus","aiff","mid"
    };
    static const std::vector<std::string> kArchive = {
        "zip","7z","rar","tar","gz","bz2","xz","zst","cab","iso","pak"
    };
    static const std::vector<std::string> kExe = {
        "exe","dll","sys","msi","bat","cmd","ps1","com","scr"
    };

    switch (f) {
        case QuickFilter::Code:       return kCode;
        case QuickFilter::Document:   return kDoc;
        case QuickFilter::Picture:    return kPic;
        case QuickFilter::Video:      return kVideo;
        case QuickFilter::Audio:      return kAudio;
        case QuickFilter::Archive:    return kArchive;
        case QuickFilter::Executable: return kExe;
        default:                      return kEmpty;
    }
}

namespace {

bool parse_size_val(std::string_view s, u64& out) noexcept {
    while (!s.empty() && s.front() == ' ') s.remove_prefix(1);
    while (!s.empty() && s.back() == ' ') s.remove_suffix(1);
    if (s.empty()) return false;

    size_t idx = 0;
    double val = 0.0;
    bool has_digit = false;
    while (idx < s.size() && std::isdigit(static_cast<unsigned char>(s[idx]))) {
        has_digit = true;
        val = val * 10.0 + (s[idx++] - '0');
    }
    if (idx < s.size() && s[idx] == '.') {
        ++idx;
        double frac = 0.1;
        while (idx < s.size() && std::isdigit(static_cast<unsigned char>(s[idx]))) {
            has_digit = true;
            val += (s[idx++] - '0') * frac;
            frac *= 0.1;
        }
    }
    if (!has_digit) return false;

    std::string unit = to_lower_ascii(s.substr(idx));
    u64 mult = 1;
    if (unit == "k" || unit == "kb") mult = 1024ULL;
    else if (unit == "m" || unit == "mb") mult = 1048576ULL;
    else if (unit == "g" || unit == "gb") mult = 1073741824ULL;
    else if (unit == "t" || unit == "tb") mult = 1099511627776ULL;
    else if (!unit.empty() && unit != "b") return false;

    out = static_cast<u64>(val * static_cast<double>(mult));
    return true;
}

u64 local_midnight_to_utc_ft(const SYSTEMTIME& local_day) noexcept {
    FILETIME local_ft{}, utc_ft{};
    if (!SystemTimeToFileTime(&local_day, &local_ft)) return 0;
    if (!LocalFileTimeToFileTime(&local_ft, &utc_ft)) return 0;
    return (static_cast<u64>(utc_ft.dwHighDateTime) << 32) | utc_ft.dwLowDateTime;
}

bool parse_date_expr(std::string_view expr, u64& min_ft, u64& max_ft) noexcept {
    constexpr u64 kDayTicks = 86400ULL * 10000000ULL;
    SYSTEMTIME st{};
    GetLocalTime(&st);
    st.wHour = 0; st.wMinute = 0; st.wSecond = 0; st.wMilliseconds = 0;
    const u64 today_start = local_midnight_to_utc_ft(st);

    const std::string low = to_lower_ascii(expr);
    if (low == "today") {
        min_ft = today_start;
        max_ft = UINT64_MAX;
        return true;
    }
    if (low == "yesterday") {
        min_ft = today_start > kDayTicks ? today_start - kDayTicks : 0;
        max_ft = today_start > 0 ? today_start - 1 : 0;
        return true;
    }
    if (low == "lastweek" || low == "thisweek" || low == "pastweek") {
        min_ft = today_start > 7 * kDayTicks ? today_start - 7 * kDayTicks : 0;
        max_ft = UINT64_MAX;
        return true;
    }
    if (low == "lastmonth" || low == "thismonth" || low == "pastmonth") {
        min_ft = today_start > 30 * kDayTicks ? today_start - 30 * kDayTicks : 0;
        max_ft = UINT64_MAX;
        return true;
    }
    if (low == "thisyear" || low == "lastyear") {
        SYSTEMTIME yst = st;
        yst.wMonth = 1; yst.wDay = 1;
        if (low == "lastyear" && yst.wYear > 1601) yst.wYear -= 1;
        min_ft = local_midnight_to_utc_ft(yst);
        max_ft = UINT64_MAX;
        return true;
    }

    auto parse_ymd = [](std::string_view sv, u64& day_start, u64& day_end) -> bool {
        int y = 0, m = 1, d = 1;
        const std::string tmp(sv);
        const int n = std::sscanf(tmp.c_str(), "%d-%d-%d", &y, &m, &d);
        if (n < 1 || y < 1601 || y > 3000 || m < 1 || m > 12 || d < 1 || d > 31) return false;
        SYSTEMTIME t{};
        t.wYear = static_cast<WORD>(y);
        t.wMonth = static_cast<WORD>(m);
        t.wDay = static_cast<WORD>(d);
        day_start = local_midnight_to_utc_ft(t);
        if (n == 1) {
            t.wYear = static_cast<WORD>(y + 1);
            day_end = local_midnight_to_utc_ft(t) - 1;
        } else if (n == 2) {
            if (m == 12) { t.wYear++; t.wMonth = 1; } else t.wMonth++;
            day_end = local_midnight_to_utc_ft(t) - 1;
        } else {
            day_end = day_start + kDayTicks - 1;
        }
        return true;
    };

    const size_t dots = low.find("..");
    if (dots != std::string::npos) {
        u64 a0 = 0, a1 = 0, b0 = 0, b1 = UINT64_MAX;
        const std::string_view lhs = std::string_view(low).substr(0, dots);
        const std::string_view rhs = std::string_view(low).substr(dots + 2);
        min_ft = (!lhs.empty() && parse_ymd(lhs, a0, a1)) ? a0 : 0;
        max_ft = (!rhs.empty() && parse_ymd(rhs, b0, b1)) ? b1 : UINT64_MAX;
        return true;
    }

    u64 d0 = 0, d1 = 0;
    if (low.starts_with(">=") && parse_ymd(std::string_view(low).substr(2), d0, d1)) {
        min_ft = d0; max_ft = UINT64_MAX; return true;
    }
    if (low.starts_with(">") && parse_ymd(std::string_view(low).substr(1), d0, d1)) {
        min_ft = d1 + 1; max_ft = UINT64_MAX; return true;
    }
    if (low.starts_with("<=") && parse_ymd(std::string_view(low).substr(2), d0, d1)) {
        min_ft = 0; max_ft = d1; return true;
    }
    if (low.starts_with("<") && parse_ymd(std::string_view(low).substr(1), d0, d1)) {
        min_ft = 0; max_ft = d0 > 0 ? d0 - 1 : 0; return true;
    }
    if (parse_ymd(low, d0, d1)) {
        min_ft = d0; max_ft = d1; return true;
    }
    return false;
}

bool parse_u64_range(std::string_view expr, u64& min_v, u64& max_v, bool is_size) noexcept {
    auto parse_one = [&](std::string_view s, u64& v) -> bool {
        if (is_size) return parse_size_val(s, v);
        if (s.empty()) return false;
        u64 acc = 0;
        for (char c : s) {
            if (!std::isdigit(static_cast<unsigned char>(c))) return false;
            acc = acc * 10 + static_cast<u64>(c - '0');
        }
        v = acc;
        return true;
    };

    const size_t dots = expr.find("..");
    if (dots != std::string_view::npos) {
        u64 a = 0, b = UINT64_MAX;
        const auto lhs = expr.substr(0, dots);
        const auto rhs = expr.substr(dots + 2);
        min_v = lhs.empty() ? 0 : (parse_one(lhs, a) ? a : 0);
        max_v = rhs.empty() ? UINT64_MAX : (parse_one(rhs, b) ? b : UINT64_MAX);
        return true;
    }
    u64 v = 0;
    if (expr.starts_with(">=") && parse_one(expr.substr(2), v)) { min_v = v; max_v = UINT64_MAX; return true; }
    if (expr.starts_with(">")  && parse_one(expr.substr(1), v)) { min_v = v + 1; max_v = UINT64_MAX; return true; }
    if (expr.starts_with("<=") && parse_one(expr.substr(2), v)) { min_v = 0; max_v = v; return true; }
    if (expr.starts_with("<")  && parse_one(expr.substr(1), v)) { min_v = 0; max_v = v > 0 ? v - 1 : 0; return true; }
    if (parse_one(expr, v)) { min_v = v; max_v = v; return true; }
    return false;
}

bool is_pinyin_query_eligible(std::string_view s) noexcept {
    if (s.empty() || s.size() > 64) return false;
    bool has_alpha = false;
    for (char c : s) {
        if (static_cast<u8>(c) >= 0x80u) return false;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) has_alpha = true;
    }
    return has_alpha;
}

std::vector<std::string> tokenize(std::string_view raw) {
    std::vector<std::string> tokens;
    std::string cur;
    bool in_quote = false;
    for (size_t i = 0; i < raw.size(); ++i) {
        const char c = raw[i];
        if (c == '"') {
            in_quote = !in_quote;
            continue;
        }
        if (!in_quote && (c == '|' || c == '<' || c == '>')) {
            // Keep '>' / '<' inside functions like size:>50mb or dm:<=2026-01-01
            if ((c == '<' || c == '>') && !cur.empty() && cur.find(':') != std::string::npos) {
                cur.push_back(c);
                continue;
            }
            if (!cur.empty()) { tokens.push_back(std::move(cur)); cur.clear(); }
            if (c == '|') tokens.emplace_back("|");
            // '<' and '>' group boundaries ignored lightly when flat OR/AND applies
        } else if (!in_quote && (c == ' ' || c == '\t' || c == '\r' || c == '\n')) {
            if (!cur.empty()) { tokens.push_back(std::move(cur)); cur.clear(); }
        } else {
            cur.push_back(c);
        }
    }
    if (!cur.empty()) tokens.push_back(std::move(cur));
    return tokens;
}

void add_token_terms(std::string tok, const SearchOptions& opts,
                     AndClause& clause, ParsedQuery& pq) {
    if (tok.empty()) return;

    bool neg = false;
    if (tok[0] == '!' && tok.size() > 1) {
        neg = true;
        tok.erase(0, 1);
    }

    bool local_case   = opts.match_case;
    bool local_word   = opts.match_word;
    bool local_path   = opts.match_path;
    bool local_regex  = opts.use_regex;
    bool local_pinyin = opts.use_pinyin;
    bool local_exact  = false;

    // Peel chained Everything modifiers: e.g. case:path:foo, file:ext:cpp
    for (;;) {
        const size_t colon = tok.find(':');
        if (colon == std::string::npos || colon <= 1) break; // Ignore drive letters like "D:\..."

        const std::string pref = to_lower_ascii(std::string_view(tok).substr(0, colon));
        const std::string rest = tok.substr(colon + 1);

        if (pref == "case")   { local_case = true;   tok = rest; continue; }
        if (pref == "nocase") { local_case = false;  tok = rest; continue; }
        if (pref == "ww" || pref == "wholeword") { local_word = true; tok = rest; continue; }
        if (pref == "path")   { local_path = true;   tok = rest; continue; }
        if (pref == "regex")  { local_regex = true;  tok = rest; continue; }
        if (pref == "exact" || pref == "wfn") { local_exact = true; tok = rest; continue; }
        if (pref == "py" || pref == "pinyin") { local_pinyin = true; tok = rest; continue; }
        if (pref == "nopy" || pref == "nopinyin") { local_pinyin = false; tok = rest; continue; }

        if (pref == "file" || pref == "files") {
            QueryTerm t{};
            t.kind = TermKind::FileOnly;
            t.negated = neg;
            clause.terms.push_back(std::move(t));
            tok = rest;
            if (tok.empty()) return;
            continue;
        }
        if (pref == "folder" || pref == "folders" || pref == "dir") {
            QueryTerm t{};
            t.kind = TermKind::FolderOnly;
            t.negated = neg;
            clause.terms.push_back(std::move(t));
            tok = rest;
            if (tok.empty()) return;
            continue;
        }
        if (pref == "dupe") { pq.has_dupe = true; return; }
        if (pref == "sizedupe") { pq.has_sizedupe = true; return; }
        if (pref == "empty") {
            QueryTerm t{}; t.kind = TermKind::EmptyDir; t.negated = neg;
            clause.terms.push_back(std::move(t));
            return;
        }

        // Macros (audio:, video:, pic:, doc:, zip:, exe:, code:)
        QuickFilter macro_f = QuickFilter::All;
        if (pref == "audio") macro_f = QuickFilter::Audio;
        else if (pref == "video") macro_f = QuickFilter::Video;
        else if (pref == "pic" || pref == "picture" || pref == "image") macro_f = QuickFilter::Picture;
        else if (pref == "doc" || pref == "document") macro_f = QuickFilter::Document;
        else if (pref == "zip" || pref == "archive" || pref == "compressed") macro_f = QuickFilter::Archive;
        else if (pref == "exe" || pref == "executable") macro_f = QuickFilter::Executable;
        else if (pref == "code" || pref == "src") macro_f = QuickFilter::Code;
        if (macro_f != QuickFilter::All) {
            QueryTerm t{};
            t.kind = TermKind::ExtList;
            t.negated = neg;
            t.ext_list = get_filter_extensions(macro_f);
            clause.terms.push_back(std::move(t));
            tok = rest;
            if (tok.empty()) return;
            continue;
        }

        // Functions: ext:, size:, dm:, dc:, attrib:, len:, depth:, parents:, parent:, content:
        if (pref == "ext") {
            QueryTerm t{};
            t.kind = TermKind::ExtList;
            t.negated = neg;
            size_t p = 0;
            while (p < rest.size()) {
                size_t semi = rest.find(';', p);
                if (semi == std::string::npos) semi = rest.size();
                std::string e = to_lower_ascii(std::string_view(rest).substr(p, semi - p));
                if (!e.empty() && e[0] == '.') e.erase(0, 1);
                if (!e.empty()) t.ext_list.push_back(std::move(e));
                p = semi + 1;
            }
            if (!t.ext_list.empty()) clause.terms.push_back(std::move(t));
            return;
        }
        if (pref == "size") {
            QueryTerm t{};
            t.kind = TermKind::SizeRange;
            t.negated = neg;
            if (parse_u64_range(rest, t.min_u64, t.max_u64, true)) {
                clause.terms.push_back(std::move(t));
            }
            return;
        }
        if (pref == "dm" || pref == "datemodified") {
            QueryTerm t{};
            t.kind = TermKind::DateModRange;
            t.negated = neg;
            if (parse_date_expr(rest, t.min_u64, t.max_u64)) {
                clause.terms.push_back(std::move(t));
            }
            return;
        }
        if (pref == "dc" || pref == "datecreated") {
            QueryTerm t{};
            t.kind = TermKind::DateCreRange;
            t.negated = neg;
            if (parse_date_expr(rest, t.min_u64, t.max_u64)) {
                clause.terms.push_back(std::move(t));
            }
            return;
        }
        if (pref == "len") {
            QueryTerm t{};
            t.kind = TermKind::LenRange;
            t.negated = neg;
            if (parse_u64_range(rest, t.min_u64, t.max_u64, false)) {
                clause.terms.push_back(std::move(t));
            }
            return;
        }
        if (pref == "depth" || pref == "parents") {
            QueryTerm t{};
            t.kind = TermKind::DepthRange;
            t.negated = neg;
            if (parse_u64_range(rest, t.min_u64, t.max_u64, false)) {
                clause.terms.push_back(std::move(t));
            }
            return;
        }
        if (pref == "parent") {
            QueryTerm t{};
            t.kind = TermKind::ParentPath;
            t.negated = neg;
            std::string p = rest;
            std::replace(p.begin(), p.end(), '/', '\\');
            while (p.size() > 2 && p.back() == '\\') p.pop_back();
            t.text = p;
            t.text_lower = to_lower_ascii(p);
            clause.terms.push_back(std::move(t));
            return;
        }
        if (pref == "attrib" || pref == "attributes") {
            QueryTerm t{};
            t.kind = TermKind::AttribMask;
            t.negated = neg;
            for (char ch : rest) {
                switch (ascii_lower(ch)) {
                    case 'r': t.attr_mask |= FILE_ATTRIBUTE_READONLY; break;
                    case 'h': t.attr_mask |= FILE_ATTRIBUTE_HIDDEN; break;
                    case 's': t.attr_mask |= FILE_ATTRIBUTE_SYSTEM; break;
                    case 'd': t.attr_mask |= FILE_ATTRIBUTE_DIRECTORY; break;
                    case 'a': t.attr_mask |= FILE_ATTRIBUTE_ARCHIVE; break;
                    case 'c': t.attr_mask |= FILE_ATTRIBUTE_COMPRESSED; break;
                    case 'e': t.attr_mask |= FILE_ATTRIBUTE_ENCRYPTED; break;
                }
            }
            if (t.attr_mask != 0) clause.terms.push_back(std::move(t));
            return;
        }
        if (pref == "content") {
            if (!rest.empty()) {
                QueryTerm t{};
                t.kind = TermKind::ContentSearch;
                t.negated = neg;
                t.case_sensitive = local_case;
                t.text = rest;
                t.text_lower = to_lower_ascii(rest);
                clause.terms.push_back(std::move(t));
            }
            return;
        }

        // Unknown prefix -> treat entire token as literal (e.g., C:\foo or a:b)
        break;
    }

    if (tok.empty()) return;

    // Normalize slashes when matching paths (e.g. d:/engine/ -> d:\engine\)
    const bool has_slash = (tok.find('\\') != std::string::npos || tok.find('/') != std::string::npos);
    if (has_slash && !local_regex) {
        local_path = true;
        std::replace(tok.begin(), tok.end(), '/', '\\');
    }

    QueryTerm t{};
    t.negated        = neg;
    t.case_sensitive = local_case;
    t.whole_word     = local_word;
    t.match_path     = local_path;
    t.text           = tok;
    t.text_lower     = to_lower_ascii(tok);

    if (local_regex) {
        t.kind = TermKind::Regex;
        t.regex = std::make_shared<RegexEngine>();
        t.regex->compile(tok, local_case);
        clause.terms.push_back(std::move(t));
        return;
    }

    if (local_exact) {
        t.kind = TermKind::ExactName;
        if (!neg) pq.highlight_literals.push_back(tok);
        clause.terms.push_back(std::move(t));
        return;
    }

    if (tok.find('*') != std::string::npos || tok.find('?') != std::string::npos) {
        // Fast-path optimization: pure extension wildcard like "*.md" or "*.cpp" (when !match_path)
        // maps directly to O(1) interned ext_id lookup instead of per-entry wildcard matching!
        if (!local_path && !local_case && tok.size() >= 3 && tok[0] == '*' && tok[1] == '.') {
            std::string_view ext_cand = std::string_view(tok).substr(2);
            bool simple_ext = !ext_cand.empty() && ext_cand.size() <= 16;
            for (char ch : ext_cand) {
                if (ch == '*' || ch == '?' || ch == '.' || ch == '\\' || ch == '/') {
                    simple_ext = false;
                    break;
                }
            }
            if (simple_ext) {
                t.kind = TermKind::ExtList;
                t.ext_list.push_back(to_lower_ascii(ext_cand));
                clause.terms.push_back(std::move(t));
                return;
            }
        }
        t.kind = TermKind::Wildcard;
        clause.terms.push_back(std::move(t));
        return;
    }

    if (local_path) {
        t.kind = TermKind::PathSubstr;
        clause.terms.push_back(std::move(t));
        return;
    }

    t.kind = TermKind::Substring;
    t.allow_pinyin = local_pinyin && !local_case && !local_word && is_pinyin_query_eligible(tok);
    if (!neg) {
        pq.highlight_literals.push_back(tok);
        if (t.allow_pinyin) pq.highlight_pinyins.push_back(t.text_lower);
    }
    clause.terms.push_back(std::move(t));
}

} // namespace

ParsedQuery parse_everything_query(std::string_view raw, const SearchOptions& opts) {
    ParsedQuery pq;
    pq.raw_query = std::string(raw);
    pq.options = opts;

    const auto tokens = tokenize(raw);
    AndClause cur;
    for (const auto& tok : tokens) {
        if (tok == "|") {
            if (!cur.terms.empty()) {
                pq.or_clauses.push_back(std::move(cur));
                cur = AndClause{};
            }
        } else {
            add_token_terms(tok, opts, cur, pq);
        }
    }
    if (!cur.terms.empty()) {
        pq.or_clauses.push_back(std::move(cur));
    }

    // Cost-based predicate reordering inside every AND clause (cheapest first!)
    for (auto& clause : pq.or_clauses) {
        std::stable_sort(clause.terms.begin(), clause.terms.end(),
                         [](const QueryTerm& a, const QueryTerm& b) { return a.cost() < b.cost(); });
    }

    // Determine if query is eligible for incremental narrowing cache
    pq.is_simple_and_refinable =
        (pq.or_clauses.size() == 1) && !pq.has_dupe && !pq.has_sizedupe &&
        !opts.use_regex && !opts.match_word;
    if (pq.is_simple_and_refinable) {
        for (const auto& t : pq.or_clauses[0].terms) {
            if (t.negated || t.kind == TermKind::Regex || t.kind == TermKind::ContentSearch ||
                t.kind == TermKind::ExactName) {
                pq.is_simple_and_refinable = false;
                break;
            }
        }
    }

    return pq;
}

} // namespace hs

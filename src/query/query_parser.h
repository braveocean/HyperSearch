#pragma once

#include "core/types.h"
#include "core/pinyin.h"
#include "query/regex_engine.h"
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace hs {

enum class QuickFilter : u8 {
    All = 0,
    Code,
    Folder,
    Document,
    Picture,
    Video,
    Audio,
    Archive,
    Executable,
};

struct SearchOptions {
    bool        match_case   = false;
    bool        match_word   = false;
    bool        match_path   = false;
    bool        use_regex    = false;
    bool        use_pinyin   = true;
    u16         fuzzy_pinyin = kFuzzyDefault;
    QuickFilter filter       = QuickFilter::All;
};

enum class TermKind : u8 {
    Substring,      // Plain substring (with optional path/case/word/pinyin)
    ExactName,      // exact: / wfn:
    Wildcard,       // Contains * or ?
    Regex,          // regex:
    ExtList,        // ext:cpp;h or macro (audio:, pic:, ...)
    SizeRange,      // size:>10mb, size:1mb..50mb
    DateModRange,   // dm:today, dm:>=2026-01-01
    DateCreRange,   // dc:...
    FileOnly,       // file:
    FolderOnly,     // folder:
    PathSubstr,     // path:foo or token containing '\'
    ParentPath,     // parent:D:\Engine
    DepthRange,     // depth:3 or parents:<=2
    LenRange,       // len:>20
    AttribMask,     // attrib:h, attrib:r
    EmptyDir,       // empty:
    ContentSearch,  // content:foo (lazy mmap streaming search)
};

struct QueryTerm {
    TermKind kind = TermKind::Substring;
    bool     negated = false;
    bool     case_sensitive = false;
    bool     whole_word = false;
    bool     match_path = false;
    bool     allow_pinyin = false;

    std::string              text;        // original text
    std::string              text_lower;  // pre-lowercased for AVX2 SIMD
    std::vector<std::string> ext_list;    // lowercase extensions for ExtList
    u64                      min_u64 = 0;
    u64                      max_u64 = UINT64_MAX;
    u32                      attr_mask = 0;
    std::shared_ptr<RegexEngine> regex;

    // Estimated evaluation cost (lower runs first!)
    int cost() const noexcept;
};

// A query is an OR of AND-clauses (Disjunctive Normal Form at top level, supporting < > groups)
struct AndClause {
    std::vector<QueryTerm> terms;
};

struct ParsedQuery {
    std::string             raw_query;
    SearchOptions           options;
    std::vector<AndClause>  or_clauses; // Empty => match all (subject to QuickFilter)
    std::vector<std::string> highlight_literals;
    std::vector<std::string> highlight_pinyins;
    bool                    has_dupe = false;
    bool                    has_sizedupe = false;
    bool                    is_simple_and_refinable = false; // Eligible for narrowing cache
};

ParsedQuery parse_everything_query(std::string_view raw, const SearchOptions& opts);

// Helper: returns standard extensions for a QuickFilter or macro name ("pic", "video", etc.)
const std::vector<std::string>& get_filter_extensions(QuickFilter f);

} // namespace hs

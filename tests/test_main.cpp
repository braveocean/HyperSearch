#include "analyzer/cleanup_advisor.h"
#include "analyzer/disk_scanner.h"
#include "analyzer/disk_tree.h"
#include "analyzer/duplicate_finder.h"
#include "analyzer/treemap_layout.h"
#include "core/block_arena.h"
#include "core/compact_columns.h"
#include "core/pinyin.h"
#include "core/simd_search.h"
#include "core/single_instance.h"
#include "core/utf8.h"
#include "index/db_persistence.h"
#include "index/file_database.h"
#include "ntfs/dir_scanner.h"
#include "ntfs/mft_raw_reader.h"
#include "ntfs/mft_structures.h"
#include "ntfs/volume_utils.h"
#include "query/query_engine.h"
#include "query/regex_engine.h"
#include "updater/updater.h"

#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <string>
#include <vector>

namespace {

int g_failed = 0;
int g_passed = 0;

#define HS_EXPECT(cond, msg)                                                      \
    do {                                                                          \
        if (!(cond)) {                                                            \
            std::fprintf(stderr, "  [FAIL] %s:%d: %s\n", __FILE__, __LINE__, msg); \
            ++g_failed;                                                           \
        } else {                                                                  \
            ++g_passed;                                                           \
        }                                                                         \
    } while (0)

void test_simd_parity() {
    std::printf("Running test_simd_parity (AVX2=%s)...\n",
                hs::cpu_features().has_avx2 ? "ON" : "OFF");

    const std::string hay =
        "D:\\Engine\\Source\\Renderer\\Vulkan\\Pipeline\\VeryLongDirectoryName_2026\\Vulkan_Shader_Manager_Impl.cpp";

    const char* needles[] = {
        "vulkan", "VULKAN", "shader", "Manager", "Impl.cpp", "VeryLong",
        "d:\\engine", "2026", "not_present_xyz", "a", "Z", ".cpp", "Pipeline\\VeryLong"
    };
    for (const char* raw : needles) {
        const std::string low = hs::to_lower_ascii(raw);
        HS_EXPECT(hs::find_nocase_simd(hay, low) == hs::find_nocase_scalar(hay, low),
                  "AVX2 nocase must match scalar");
        HS_EXPECT(hs::find_case_simd(hay, raw) == hs::find_case_scalar(hay, raw),
                  "AVX2 case must match scalar");
    }

    HS_EXPECT(hs::wildcard_match("mft_raw_reader.cpp", "mft_*.cpp", false), "wildcard basic");
    HS_EXPECT(hs::wildcard_match("File1.txt", "file?.txt", false), "wildcard ?");
    HS_EXPECT(!hs::wildcard_match("File12.txt", "file?.txt", false), "wildcard ? negative");
    HS_EXPECT(hs::contains_whole_word("vulkan_shader_test.cpp", "shader", false), "whole word underscore");
    HS_EXPECT(hs::contains_whole_word("render-pass.hlsl", "pass", false), "whole word hyphen");
    HS_EXPECT(!hs::contains_whole_word("renderer.cpp", "render", false), "whole word negative");
}

void test_pinyin() {
    std::printf("Running test_pinyin (full + initial + polyphone + fuzzy)...\n");
    hs::init_pinyin_table();

    const std::string py1 = hs::extract_pinyin_initials("文件管理方案.docx");
    HS_EXPECT(py1 == "wjglfa.docx", "Pinyin initials for 文件管理方案.docx");

    const std::string py2 = hs::extract_pinyin_initials("项目架构设计.pdf");
    HS_EXPECT(py2 == "xmjgsj.pdf", "Pinyin initials for 项目架构设计.pdf");

    const std::string py3 = hs::extract_pinyin_initials("pure_ascii_file.cpp");
    HS_EXPECT(py3.empty(), "Pure ASCII should produce empty Pinyin (0 bytes overhead)");

    // Helper: verifies both match result AND zero-false-negative FuzzyCharFilter parity!
    auto check_match = [](const char* name, const char* q, hs::u16 flags, bool expected, const char* msg) {
        const bool got = hs::match_pinyin_fuzzy(name, q, flags);
        HS_EXPECT(got == expected, msg);
        if (got) {
            const hs::u32 mask = hs::compute_pinyin_char_mask(name);
            const auto flt = hs::build_fuzzy_char_filter(q, flags);
            HS_EXPECT(mask != 0 && flt.passes(mask), "FuzzyCharFilter must NEVER false-negative a matching entry");
        }
    };

    // 1. Initial Pinyin (简拼), Full Pinyin (全拼), Mixed & Prefix
    check_match("文件管理方案.docx", "wjgl",          hs::kFuzzyDefault, true,  "Initial: wjgl");
    check_match("文件管理方案.docx", "wj",            hs::kFuzzyDefault, true,  "Short 2-char initial: wj");
    check_match("文件管理方案.docx", "wenjianguanli", hs::kFuzzyDefault, true,  "Full Pinyin: wenjianguanli");
    check_match("文件管理方案.docx", "wenj",          hs::kFuzzyDefault, true,  "As-you-type prefix: wenj");
    check_match("文件管理方案.docx", "wenji",         hs::kFuzzyDefault, true,  "As-you-type mid-syllable: wenji");
    check_match("文件管理方案.docx", "wjguanli",      hs::kFuzzyDefault, true,  "Mixed initial+full: wjguanli");
    check_match("中文管理.txt",      "zhwgl",         0,                 true,  "Digraph initial zh: zhwgl");
    check_match("中文管理.txt",      "zwgl",          0,                 true,  "Single initial z without fuzzy: zwgl");
    check_match("设置.ini",          "sz",            0,                 true,  "2-char initial on sh/zh without fuzzy: sz");
    check_match("财务报表_2026.xlsx","cwbb_2026",     hs::kFuzzyDefault, true,  "Mixed Pinyin + ASCII suffix: cwbb_2026");
    check_match("文件管理方案.docx", "wengu",         hs::kFuzzyDefault, false, "Non-contiguous syllables must not match");
    check_match("pure_ascii.cpp",    "pure",          hs::kFuzzyDefault, false, "Pure ASCII returns false for pinyin matcher");

    // 2. Curated filename polyphones
    check_match("重命名工具.exe",    "chongmingming", hs::kFuzzyDefault, true,  "Polyphone 重->chong");
    check_match("重命名工具.exe",    "cmm",           hs::kFuzzyDefault, true,  "Polyphone initial 重->c");
    check_match("重要文档.docx",     "zhongyao",      hs::kFuzzyDefault, true,  "Polyphone 重->zhong");
    check_match("重要文档.docx",     "zywd",          hs::kFuzzyDefault, true,  "Polyphone initial 重->z");
    check_match("银行流水.xlsx",     "yinhang",       0,                 true,  "Polyphone 行->hang");
    check_match("运行日志.log",      "yunxing",       0,                 true,  "Polyphone 行->xing");
    check_match("调试参数.json",     "tiaoshi",       0,                 true,  "Polyphone 调->tiao");
    check_match("调度系统.cpp",      "diaodu",        0,                 true,  "Polyphone 调->diao");
    check_match("密钥管理.key",      "miyue",         0,                 true,  "Polyphone 钥->yue");
    check_match("密钥管理.key",      "miyao",         0,                 true,  "Polyphone 钥->yao");
    check_match("数据校验.py",       "jiaoyan",       0,                 true,  "Polyphone 校->jiao");
    check_match("学校通知.pdf",      "xuexiao",       0,                 true,  "Polyphone 校->xiao");

    // 3. ü (v / u) equivalence
    check_match("绿色主题.png",      "lvse",          0,                 true,  "ü with v: lvse -> 绿色");
    check_match("绿色主题.png",      "luse",          0,                 true,  "ü with u: luse -> 绿色");
    check_match("策略文档.md",       "celve",         0,                 true,  "üe with ve: celve -> 策略");
    check_match("策略文档.md",       "celue",         0,                 true,  "üe with ue: celue -> 策略");
    check_match("女生照片.jpg",      "nvsheng",       0,                 true,  "nv -> 女生");
    check_match("女生照片.jpg",      "nusheng",       0,                 true,  "nu -> 女生");

    // 4. All 12 Fuzzy Pinyin pairs (tested ON vs OFF in both directions!)
    check_match("中文文档.txt",      "zongwen",       hs::kFuzzyZ_Zh,    true,  "Fuzzy z=zh ON: zongwen -> 中文");
    check_match("中文文档.txt",      "zongwen",       0,                 false, "Fuzzy z=zh OFF: zongwen rejected");
    check_match("资源管理.txt",      "zhiyuan",       hs::kFuzzyZ_Zh,    true,  "Fuzzy z=zh ON: zhiyuan -> 资源");
    check_match("资源管理.txt",      "zhiyuan",       0,                 false, "Fuzzy z=zh OFF: zhiyuan rejected");

    check_match("程序设计.cpp",      "cengxu",        hs::kFuzzyC_Ch,    true,  "Fuzzy c=ch ON: cengxu -> 程序");
    check_match("程序设计.cpp",      "cengxu",        0,                 false, "Fuzzy c=ch OFF: cengxu rejected");
    check_match("财务报表.xlsx",     "chaiwu",        hs::kFuzzyC_Ch,    true,  "Fuzzy c=ch ON: chaiwu -> 财务");
    check_match("财务报表.xlsx",     "chaiwu",        0,                 false, "Fuzzy c=ch OFF: chaiwu rejected");

    check_match("设计方案.pdf",      "seji",          hs::kFuzzyS_Sh,    true,  "Fuzzy s=sh ON: seji -> 设计");
    check_match("设计方案.pdf",      "seji",          0,                 false, "Fuzzy s=sh OFF: seji rejected");
    check_match("搜索工具.exe",      "shousuo",       hs::kFuzzyS_Sh,    true,  "Fuzzy s=sh ON: shousuo -> 搜索");
    check_match("搜索工具.exe",      "shousuo",       0,                 false, "Fuzzy s=sh OFF: shousuo rejected");

    check_match("管理方案.doc",      "kuanli",        hs::kFuzzyG_K,     true,  "Fuzzy g=k ON: kuanli -> 管理");
    check_match("管理方案.doc",      "kuanli",        hs::kFuzzyDefault, false, "Fuzzy g=k default OFF: kuanli rejected");
    check_match("开发笔记.md",       "gaifa",         hs::kFuzzyG_K,     true,  "Fuzzy g=k ON: gaifa -> 开发");
    check_match("开发笔记.md",       "gaifa",         hs::kFuzzyDefault, false, "Fuzzy g=k default OFF: gaifa rejected");

    check_match("湖泊风景.jpg",      "fupo",          hs::kFuzzyH_F,     true,  "Fuzzy h=f ON: fupo -> 湖泊");
    check_match("湖泊风景.jpg",      "fupo",          hs::kFuzzyDefault, false, "Fuzzy h=f default OFF: fupo rejected");
    check_match("方案文档.docx",     "hangan",        hs::kFuzzyH_F,     true,  "Fuzzy h=f ON: hangan -> 方案");
    check_match("方案文档.docx",     "hangan",        hs::kFuzzyDefault, false, "Fuzzy h=f default OFF: hangan rejected");

    check_match("内存分析.txt",      "leicun",        hs::kFuzzyN_L,     true,  "Fuzzy n=l ON: leicun -> 内存");
    check_match("内存分析.txt",      "leicun",        hs::kFuzzyDefault, false, "Fuzzy n=l default OFF: leicun rejected");
    check_match("路由配置.ini",      "nuyou",         hs::kFuzzyN_L,     true,  "Fuzzy n=l ON: nuyou -> 路由");
    check_match("路由配置.ini",      "nuyou",         hs::kFuzzyDefault, false, "Fuzzy n=l default OFF: nuyou rejected");

    check_match("日志记录.log",      "lizhi",         hs::kFuzzyR_L,     true,  "Fuzzy r=l ON: lizhi -> 日志");
    check_match("日志记录.log",      "lizhi",         hs::kFuzzyDefault, false, "Fuzzy r=l default OFF: lizhi rejected");
    check_match("连接配置.txt",      "rianjie",       hs::kFuzzyR_L,     true,  "Fuzzy r=l ON: rianjie -> 连接");
    check_match("连接配置.txt",      "rianjie",       hs::kFuzzyDefault, false, "Fuzzy r=l default OFF: rianjie rejected");

    // Verify n=l and r=l together on 'l' (up to 6 variants with an=ang!)
    check_match("蓝色方案.txt",      "nangse",        hs::kFuzzyN_L | hs::kFuzzyR_L | hs::kFuzzyAn_Ang, true,
                "Combined n=l + r=l + an=ang: nangse -> 蓝色");
    check_match("蓝色方案.txt",      "rangse",        hs::kFuzzyN_L | hs::kFuzzyR_L | hs::kFuzzyAn_Ang, true,
                "Combined n=l + r=l + an=ang: rangse -> 蓝色");

    check_match("方案设计.docx",     "fanan",         hs::kFuzzyAn_Ang,  true,  "Fuzzy an=ang ON: fanan -> 方案");
    check_match("方案设计.docx",     "fanan",         0,                 false, "Fuzzy an=ang OFF: fanan rejected");
    check_match("方案设计.docx",     "fangang",       hs::kFuzzyAn_Ang,  true,  "Fuzzy an=ang ON: fangang -> 方案");
    check_match("方案设计.docx",     "fangang",       0,                 false, "Fuzzy an=ang OFF: fangang rejected");

    check_match("文件管理.docx",     "wengjian",      hs::kFuzzyEn_Eng,  true,  "Fuzzy en=eng ON: wengjian -> 文件");
    check_match("文件管理.docx",     "wengjian",      0,                 false, "Fuzzy en=eng OFF: wengjian rejected");
    check_match("性能报告.md",       "xingnenbao",    hs::kFuzzyEn_Eng,  true,  "Fuzzy en=eng ON: xingnenbao -> 性能报");
    check_match("性能报告.md",       "xingnenbao",    0,                 false, "Fuzzy en=eng OFF: xingnenbao rejected");

    check_match("性能报告.md",       "xinneng",       hs::kFuzzyIn_Ing,  true,  "Fuzzy in=ing ON: xinneng -> 性能");
    check_match("性能报告.md",       "xinneng",       0,                 false, "Fuzzy in=ing OFF: xinneng rejected");
    check_match("引擎架构.cpp",      "yingqing",      hs::kFuzzyIn_Ing,  true,  "Fuzzy in=ing ON: yingqing -> 引擎");
    check_match("引擎架构.cpp",      "yingqing",      0,                 false, "Fuzzy in=ing OFF: yingqing rejected");

    check_match("文件.docx",         "wenjiang",      hs::kFuzzyIan_Iang,true,  "Fuzzy ian=iang ON: wenjiang -> 文件");
    check_match("文件.docx",         "wenjiang",      0,                 false, "Fuzzy ian=iang OFF: wenjiang rejected on 文件.docx");
    check_match("项目架构.pdf",      "xianmu",        hs::kFuzzyIan_Iang,true,  "Fuzzy ian=iang ON: xianmu -> 项目");
    check_match("项目架构.pdf",      "xianmu",        0,                 false, "Fuzzy ian=iang OFF: xianmu rejected");

    check_match("管理方案.doc",      "guangli",       hs::kFuzzyUan_Uang,true,  "Fuzzy uan=uang ON: guangli -> 管理");
    check_match("管理方案.doc",      "guangli",       0,                 false, "Fuzzy uan=uang OFF: guangli rejected");
    check_match("创建文档.txt",      "chuanjian",     hs::kFuzzyUan_Uang,true,  "Fuzzy uan=uang ON: chuanjian -> 创建");
    check_match("创建文档.txt",      "chuanjian",     0,                 false, "Fuzzy uan=uang OFF: chuanjian rejected");

    // 5. UTF-8 byte highlight spans (initial, full, fuzzy, mixed + multi-token!)
    const auto sp_init = hs::find_pinyin_highlight_span("文件管理方案.docx", "wjgl");
    HS_EXPECT(sp_init.start == 0 && sp_init.length == 12, "Initial highlight UTF-8 byte span (4 CJK chars = 12 bytes)");

    const auto sp_full = hs::find_pinyin_highlight_span("文件管理方案.docx", "wenjianguanli");
    HS_EXPECT(sp_full.start == 0 && sp_full.length == 12, "Full Pinyin highlight UTF-8 byte span (4 CJK chars = 12 bytes)");

    const auto sp_fuzz = hs::find_pinyin_highlight_span("文件管理方案.docx", "wengjiang", hs::kFuzzyDefault);
    HS_EXPECT(sp_fuzz.start == 0 && sp_fuzz.length == 6, "Fuzzy full Pinyin highlight span (文件 = 6 bytes)");

    const auto sp_off = hs::find_pinyin_highlight_span("2026_文件管理.docx", "wenj");
    HS_EXPECT(sp_off.start == 5 && sp_off.length == 6, "Mid-filename Pinyin highlight span (offset 5, 6 bytes)");

    const auto hl_both = hs::QueryEngine::compute_highlights(
        "文件管理方案.docx", { "wenjian", "docx" }, { "wenjian", "docx" }, false, true, hs::kFuzzyDefault);
    HS_EXPECT(hl_both.size() == 2 && hl_both[0].start == 0 && hl_both[0].length == 6 &&
              hl_both[1].start == 19 && hl_both[1].length == 4,
              "Multi-token highlight marks BOTH Pinyin (文件) AND literal (docx)");
}

void test_ntfs_mft_parser() {
    std::printf("Running test_ntfs_mft_parser...\n");

    // 1. Test NTFS data-run decoding: 2 extents (len=16 @ LCN 0x100, len=32 @ LCN 0x100 - 0x20 = 0xE0)
    const hs::u8 runs[] = {
        0x21, 0x10, 0x00, 0x01,       // len=0x10 (1B), lcn_delta=+0x0100 (2B)
        0x11, 0x20, 0xE0,             // len=0x20 (1B), lcn_delta=-0x20 (1B signed = 0xE0)
        0x00
    };
    std::vector<hs::MftExtent> exts;
    HS_EXPECT(hs::decode_data_runs(runs, sizeof(runs), exts), "decode_data_runs succeeds");
    HS_EXPECT(exts.size() == 2, "2 extents decoded");
    if (exts.size() == 2) {
        HS_EXPECT(exts[0].lcn == 0x100 && exts[0].cluster_count == 0x10, "extent 0 values");
        HS_EXPECT(exts[1].lcn == 0xE0  && exts[1].cluster_count == 0x20, "extent 1 negative delta");
    }

    // 2. Synthesize a valid 1024-byte NTFS MFT FILE record with USA fixup, $SI, $FN, $DATA
    std::vector<hs::u8> rec(1024, 0);
    auto* hdr = reinterpret_cast<hs::MftRecordHeader*>(rec.data());
    hdr->magic = hs::kMftMagicFile;
    hdr->usa_offset = 48;
    hdr->usa_count  = 3; // USN + 2 sectors (512B * 2)
    hdr->attrs_offset = 56;
    hdr->flags = hs::kMftFlagInUse;
    hdr->bytes_used = 1024;
    hdr->bytes_allocated = 1024;
    hdr->record_number = 42;

    // USA fixup sequence
    auto* usa = reinterpret_cast<hs::u16*>(rec.data() + 48);
    usa[0] = 0x1234; // USN
    usa[1] = 0xAAAA; // original last 2 bytes of sector 0
    usa[2] = 0xBBBB; // original last 2 bytes of sector 1
    *reinterpret_cast<hs::u16*>(rec.data() + 510)  = 0x1234;
    *reinterpret_cast<hs::u16*>(rec.data() + 1022) = 0x1234;

    hs::u32 off = 56;

    // $STANDARD_INFORMATION (0x10)
    {
        auto* a = reinterpret_cast<hs::MftAttrHeader*>(rec.data() + off);
        a->type = hs::kAttrStandardInfo;
        a->length = 72;
        a->non_resident = 0;
        a->resident.value_offset = 24;
        a->resident.value_length = sizeof(hs::MftStandardInfo);
        auto* si = reinterpret_cast<hs::MftStandardInfo*>(rec.data() + off + 24);
        si->creation_time   = 134000000000000000ULL;
        si->modified_time   = 134100000000000000ULL;
        si->file_attributes = FILE_ATTRIBUTE_ARCHIVE;
        off += a->length;
    }

    // $FILE_NAME (0x30): "vulkan_core.cpp"
    {
        const wchar_t fname[] = L"vulkan_core.cpp";
        const hs::u8 nchars = 15;
        auto* a = reinterpret_cast<hs::MftAttrHeader*>(rec.data() + off);
        a->type = hs::kAttrFileName;
        a->length = 128;
        a->non_resident = 0;
        a->resident.value_offset = 24;
        a->resident.value_length = static_cast<hs::u32>(offsetof(hs::MftFileNameAttr, name) + nchars * 2);
        auto* fn = reinterpret_cast<hs::MftFileNameAttr*>(rec.data() + off + 24);
        fn->parent_dir_ref = 5;
        fn->name_length = nchars;
        fn->name_namespace = 1; // Win32
        std::memcpy(fn->name, fname, nchars * 2);
        off += a->length;
    }

    // $DATA (0x80, non-resident, 1234567 bytes)
    {
        auto* a = reinterpret_cast<hs::MftAttrHeader*>(rec.data() + off);
        a->type = hs::kAttrData;
        a->length = 72;
        a->non_resident = 1;
        a->name_length = 0;
        a->non_res.lowest_vcn = 0;
        a->non_res.data_size = 1234567ULL;
        off += a->length;
    }

    // End marker
    *reinterpret_cast<hs::u32*>(rec.data() + off) = hs::kAttrEnd;

    hs::ParsedMftRecord parsed;
    HS_EXPECT(hs::parse_mft_record(rec.data(), 1024, 512, 42, parsed), "parse_mft_record succeeds");
    HS_EXPECT(parsed.in_use && !parsed.is_dir, "record is live file");
    HS_EXPECT(parsed.data_size == 1234567ULL, "parsed non-resident $DATA size");
    HS_EXPECT(parsed.date_modified == 134100000000000000ULL, "parsed $SI modified time");
    HS_EXPECT(parsed.names.size() == 1 && parsed.names[0].name_utf8 == "vulkan_core.cpp", "parsed $FN name");
    HS_EXPECT(*reinterpret_cast<hs::u16*>(rec.data() + 510) == 0xAAAA, "USA sector 0 fixup restored");
    HS_EXPECT(*reinterpret_cast<hs::u16*>(rec.data() + 1022) == 0xBBBB, "USA sector 1 fixup restored");
}

void test_mft_allocated_and_hardlinks() {
    std::printf("Running test_mft_allocated_and_hardlinks...\n");

    auto init_mft_rec = [](hs::u32 rec_num) {
        std::vector<hs::u8> rec(1024, 0);
        auto* hdr = reinterpret_cast<hs::MftRecordHeader*>(rec.data());
        hdr->magic = hs::kMftMagicFile;
        hdr->usa_offset = 48;
        hdr->usa_count = 3;
        hdr->attrs_offset = 56;
        hdr->flags = hs::kMftFlagInUse;
        hdr->bytes_used = 1024;
        hdr->bytes_allocated = 1024;
        hdr->record_number = rec_num;

        auto* usa = reinterpret_cast<hs::u16*>(rec.data() + 48);
        usa[0] = 0x2468;
        usa[1] = 0x1111;
        usa[2] = 0x2222;
        *reinterpret_cast<hs::u16*>(rec.data() + 510) = 0x2468;
        *reinterpret_cast<hs::u16*>(rec.data() + 1022) = 0x2468;
        return rec;
    };

    auto append_si = [](std::vector<hs::u8>& rec, hs::u32& off) {
        auto* a = reinterpret_cast<hs::MftAttrHeader*>(rec.data() + off);
        a->type = hs::kAttrStandardInfo;
        a->length = 72;
        a->non_resident = 0;
        a->resident.value_offset = 24;
        a->resident.value_length = sizeof(hs::MftStandardInfo);
        auto* si = reinterpret_cast<hs::MftStandardInfo*>(rec.data() + off + 24);
        si->creation_time = 134000000000000000ULL;
        si->modified_time = 134100000000000000ULL;
        si->file_attributes = FILE_ATTRIBUTE_ARCHIVE;
        off += a->length;
    };

    auto append_fn = [](std::vector<hs::u8>& rec, hs::u32& off, hs::u64 parent_frn, hs::u8 ns, const wchar_t* wname) {
        const hs::u8 nchars = static_cast<hs::u8>(std::wcslen(wname));
        const hs::u32 val_len = static_cast<hs::u32>(offsetof(hs::MftFileNameAttr, name) + nchars * sizeof(wchar_t));
        const hs::u32 attr_len = ((24u + val_len + 7u) / 8u) * 8u;
        auto* a = reinterpret_cast<hs::MftAttrHeader*>(rec.data() + off);
        a->type = hs::kAttrFileName;
        a->length = attr_len;
        a->non_resident = 0;
        a->resident.value_offset = 24;
        a->resident.value_length = val_len;
        auto* fn = reinterpret_cast<hs::MftFileNameAttr*>(rec.data() + off + 24);
        fn->parent_dir_ref = parent_frn;
        fn->name_length = nchars;
        fn->name_namespace = ns;
        std::memcpy(fn->name, wname, nchars * sizeof(wchar_t));
        off += a->length;
    };

    // 1. Resident small file: data_size == 128, allocated_size == 0
    {
        auto rec = init_mft_rec(101);
        hs::u32 off = 56;
        append_si(rec, off);
        append_fn(rec, off, 5, 1, L"small.txt");

        auto* a = reinterpret_cast<hs::MftAttrHeader*>(rec.data() + off);
        a->type = hs::kAttrData;
        a->length = 24 + 128;
        a->non_resident = 0;
        a->name_length = 0;
        a->resident.value_offset = 24;
        a->resident.value_length = 128;
        off += a->length;
        *reinterpret_cast<hs::u32*>(rec.data() + off) = hs::kAttrEnd;

        hs::ParsedMftRecord parsed;
        HS_EXPECT(hs::parse_mft_record(rec.data(), 1024, 512, 101, parsed, 4096), "Resident record parses");
        HS_EXPECT(parsed.has_unnamed_data && parsed.data_size == 128, "Resident file data_size == 128");
        HS_EXPECT(parsed.allocated_size == 0, "Resident file allocated_size == 0");
        HS_EXPECT(!parsed.is_compressed_or_sparse, "Resident file not compressed/sparse");
    }

    // 2. Non-resident regular file (13000 / 16384) + named ADS (4096) => data_size == 13000, allocated_size == 20480
    {
        auto rec = init_mft_rec(102);
        hs::u32 off = 56;
        append_si(rec, off);
        append_fn(rec, off, 5, 1, L"regular.bin");

        {
            auto* a = reinterpret_cast<hs::MftAttrHeader*>(rec.data() + off);
            a->type = hs::kAttrData;
            a->length = 72;
            a->non_resident = 1;
            a->name_length = 0;
            a->non_res.lowest_vcn = 0;
            a->non_res.highest_vcn = 3;
            a->non_res.data_runs_offset = 64;
            a->non_res.allocated_size = 16384;
            a->non_res.data_size = 13000;
            a->non_res.initialized_size = 13000;
            off += a->length;
        }
        {
            const wchar_t ads_name[] = L"ads";
            auto* a = reinterpret_cast<hs::MftAttrHeader*>(rec.data() + off);
            a->type = hs::kAttrData;
            a->length = 80;
            a->non_resident = 1;
            a->name_length = 3;
            a->name_offset = 64;
            a->non_res.lowest_vcn = 0;
            a->non_res.highest_vcn = 0;
            a->non_res.data_runs_offset = 72;
            a->non_res.allocated_size = 4096;
            a->non_res.data_size = 512;
            a->non_res.initialized_size = 512;
            std::memcpy(rec.data() + off + 64, ads_name, 6);
            off += a->length;
        }
        *reinterpret_cast<hs::u32*>(rec.data() + off) = hs::kAttrEnd;

        hs::ParsedMftRecord parsed;
        HS_EXPECT(hs::parse_mft_record(rec.data(), 1024, 512, 102, parsed, 4096), "Non-resident + ADS parses");
        HS_EXPECT(parsed.has_unnamed_data && parsed.data_size == 13000, "Regular file data_size == 13000");
        HS_EXPECT(parsed.has_allocated && parsed.allocated_size == 20480, "Regular + ADS allocated_size == 20480");
        HS_EXPECT(!parsed.is_compressed_or_sparse, "Regular + ADS not compressed/sparse");
    }

    // 3. Sparse/compressed non-resident file with compressed_size = 8192 at offset 64
    {
        auto rec = init_mft_rec(103);
        hs::u32 off = 56;
        append_si(rec, off);
        append_fn(rec, off, 5, 1, L"compressed.dat");

        auto* a = reinterpret_cast<hs::MftAttrHeader*>(rec.data() + off);
        a->type = hs::kAttrData;
        a->length = 80;
        a->non_resident = 1;
        a->name_length = 0;
        a->flags = 0x8000u;
        a->non_res.lowest_vcn = 0;
        a->non_res.highest_vcn = 255;
        a->non_res.data_runs_offset = 72;
        a->non_res.compression_unit = 4;
        a->non_res.allocated_size = 1048576ULL;
        a->non_res.data_size = 1000000ULL;
        a->non_res.initialized_size = 1000000ULL;
        const hs::u64 comp_sz = 8192ULL;
        std::memcpy(rec.data() + off + 64, &comp_sz, sizeof(comp_sz));
        off += a->length;
        *reinterpret_cast<hs::u32*>(rec.data() + off) = hs::kAttrEnd;

        hs::ParsedMftRecord parsed;
        HS_EXPECT(hs::parse_mft_record(rec.data(), 1024, 512, 103, parsed, 4096), "Compressed/sparse record parses");
        HS_EXPECT(parsed.is_compressed_or_sparse, "is_compressed_or_sparse == true");
        HS_EXPECT(parsed.data_size == 1000000ULL, "Compressed/sparse data_size == 1000000");
        HS_EXPECT(parsed.has_allocated && parsed.allocated_size == 8192ULL, "Compressed/sparse allocated_size == 8192");
    }

    // 4. Sparse non-resident file WITHOUT compressed_size (data_runs_offset = 64):
    //    2 non-sparse clusters + 10 sparse clusters + 1 non-sparse cluster => 3 * 4096 = 12288
    {
        auto rec = init_mft_rec(104);
        hs::u32 off = 56;
        append_si(rec, off);
        append_fn(rec, off, 5, 1, L"sparse_runs.bin");

        auto* a = reinterpret_cast<hs::MftAttrHeader*>(rec.data() + off);
        a->type = hs::kAttrData;
        a->length = 80;
        a->non_resident = 1;
        a->name_length = 0;
        a->flags = 0x8000u;
        a->non_res.lowest_vcn = 0;
        a->non_res.highest_vcn = 12;
        a->non_res.data_runs_offset = 64;
        a->non_res.compression_unit = 0;
        a->non_res.allocated_size = 13ULL * 4096ULL;
        a->non_res.data_size = 50000ULL;
        a->non_res.initialized_size = 50000ULL;

        const hs::u8 sparse_runs[] = {
            0x11, 0x02, 0x10, // 2 clusters @ LCN 0x10
            0x01, 0x0A,       // 10 sparse clusters
            0x11, 0x01, 0x10, // 1 cluster @ LCN 0x20
            0x00
        };
        std::memcpy(rec.data() + off + 64, sparse_runs, sizeof(sparse_runs));
        off += a->length;
        *reinterpret_cast<hs::u32*>(rec.data() + off) = hs::kAttrEnd;

        hs::ParsedMftRecord parsed;
        HS_EXPECT(hs::parse_mft_record(rec.data(), 1024, 512, 104, parsed, 4096), "Sparse runs record parses");
        HS_EXPECT(parsed.is_compressed_or_sparse, "Sparse runs is_compressed_or_sparse == true");
        HS_EXPECT(parsed.has_allocated && parsed.allocated_size == 12288ULL,
                  "Sparse runs allocated_size == 3 * 4096 (12288)");
    }

    // 5. Multi-link hardlink record (2 Win32 $FILE_NAME links under different parents + 1 DOS 8.3 link)
    {
        auto rec = init_mft_rec(105);
        hs::u32 off = 56;
        append_si(rec, off);
        append_fn(rec, off, 10, 1, L"hardlink_one.txt");
        append_fn(rec, off, 20, 1, L"hardlink_two.txt");
        append_fn(rec, off, 10, 2, L"HARDLI~1.TXT");
        *reinterpret_cast<hs::u32*>(rec.data() + off) = hs::kAttrEnd;

        hs::ParsedMftRecord parsed;
        HS_EXPECT(hs::parse_mft_record(rec.data(), 1024, 512, 105, parsed, 4096), "Multi-link hardlink record parses");
        HS_EXPECT(parsed.names.size() == 3, "All 3 $FILE_NAME links extracted");
        if (parsed.names.size() == 3) {
            HS_EXPECT(parsed.names[0].parent_frn == 10 && parsed.names[0].ns == 1 &&
                      parsed.names[0].name_utf8 == "hardlink_one.txt", "Link 0 parent/ns/name accurate");
            HS_EXPECT(parsed.names[1].parent_frn == 20 && parsed.names[1].ns == 1 &&
                      parsed.names[1].name_utf8 == "hardlink_two.txt", "Link 1 parent/ns/name accurate");
            HS_EXPECT(parsed.names[2].parent_frn == 10 && parsed.names[2].ns == 2 &&
                      parsed.names[2].name_utf8 == "HARDLI~1.TXT", "Link 2 DOS 8.3 parent/ns/name accurate");
        }
    }

    // 6. query_volume_space("C:", true) & folder normalization + DirScanner allocated tracking
    {
        const auto vs = hs::query_volume_space("C:", true);
        HS_EXPECT(vs.is_whole_volume == true, "query_volume_space preserves is_whole_volume");
        HS_EXPECT(vs.total_bytes > 0, "query_volume_space(C:) total_bytes > 0");
        HS_EXPECT(vs.cluster_size >= 512, "query_volume_space(C:) cluster_size >= 512");
        HS_EXPECT(vs.used_bytes <= vs.total_bytes, "query_volume_space(C:) used_bytes <= total_bytes");

        const auto vs_sub = hs::query_volume_space("C:\\Windows", false);
        HS_EXPECT(!vs_sub.is_whole_volume && vs_sub.total_bytes == vs.total_bytes &&
                  vs_sub.cluster_size == vs.cluster_size,
                  "query_volume_space normalizes subfolder to same volume geometry");

        hs::MftScanOptions mopts{};
        hs::DirScanOptions dopts{};
        HS_EXPECT(!mopts.include_system_meta && !mopts.track_allocated, "MftScanOptions defaults preserve search behavior");
        HS_EXPECT(!dopts.track_allocated && dopts.cluster_size == 4096, "DirScanOptions defaults preserve search behavior");
        HS_EXPECT(sizeof(hs::RawRecord) == 64 &&
                  hs::kRawFlagHardlinkDup == 0x01u &&
                  hs::kRawFlagSystemMeta == 0x02u &&
                  hs::kRawFlagCompressed == 0x04u,
                  "RawRecord layout and flags match spec");

        wchar_t tmp_base[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, tmp_base);
        const std::wstring tmp_dir = std::wstring(tmp_base) + L"hs_dir_alloc_test";
        CreateDirectoryW(tmp_dir.c_str(), nullptr);
        const std::wstring f1 = tmp_dir + L"\\one_byte.bin";
        const std::wstring f0 = tmp_dir + L"\\zero_byte.bin";
        {
            HANDLE hf1 = CreateFileW(f1.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (hf1 != INVALID_HANDLE_VALUE) {
                const char b = 'x';
                DWORD wr = 0;
                WriteFile(hf1, &b, 1, &wr, nullptr);
                CloseHandle(hf1);
            }
            HANDLE hf0 = CreateFileW(f0.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (hf0 != INVALID_HANDLE_VALUE) {
                CloseHandle(hf0);
            }
        }

        hs::VolumeInfo vi{};
        vi.drive_letter = 0;
        vi.root_path = hs::utf16_to_utf8(tmp_dir);
        vi.fs_name = "FOLDER";

        const auto sc_default = hs::DirScanner::scan_root(vi, 2);
        const auto sc_alloc   = hs::DirScanner::scan_root(vi, 2, nullptr, nullptr, hs::DirScanOptions{ true, 4096 });
        DeleteFileW(f1.c_str());
        DeleteFileW(f0.c_str());
        RemoveDirectoryW(tmp_dir.c_str());

        HS_EXPECT(sc_default.success && sc_alloc.success && sc_alloc.access_denied_dirs == 0,
                  "DirScanner temp folder scan succeeds");
        hs::u64 def_alloc_sum = 0;
        hs::u64 one_alloc = 0;
        hs::u64 zero_alloc = 999;
        for (const auto& r : sc_default.records) def_alloc_sum += r.allocated_size;
        for (const auto& r : sc_alloc.records) {
            const auto nm = sc_alloc.names.get(r.name_off, r.name_len);
            if (nm == "one_byte.bin") one_alloc = r.allocated_size;
            else if (nm == "zero_byte.bin") zero_alloc = r.allocated_size;
        }
        HS_EXPECT(def_alloc_sum == 0, "DirScanner default options keep allocated_size == 0");
        HS_EXPECT(one_alloc == 4096 && zero_alloc == 0, "DirScanner track_allocated rounds 1B->4096 and 0B->0");
    }

    // 7. Real-world NTFS FRN 8 ($BadClus) named "$Bad" stream: unflagged 100% sparse full-volume run!
    {
        auto rec = init_mft_rec(8);
        hs::u32 off = 56;
        append_si(rec, off);
        append_fn(rec, off, 5, 3, L"$BadClus");

        // Unnamed resident 0-byte $DATA
        {
            auto* a = reinterpret_cast<hs::MftAttrHeader*>(rec.data() + off);
            a->type = hs::kAttrData;
            a->length = 24;
            a->non_resident = 0;
            a->name_length = 0;
            a->resident.value_length = 0;
            a->resident.value_offset = 24;
            off += a->length;
        }
        // Named "$Bad" non-resident $DATA with flags=0, compression_unit=0, allocated_size=952GB, 100% sparse data run
        {
            const wchar_t bad_name[] = L"$Bad";
            auto* a = reinterpret_cast<hs::MftAttrHeader*>(rec.data() + off);
            a->type = hs::kAttrData;
            a->length = 80;
            a->non_resident = 1;
            a->name_length = 4;
            a->name_offset = 64;
            a->flags = 0; // NTFS does NOT set ATTR_FLAG_SPARSE on $BadClus:$Bad!
            a->non_res.lowest_vcn = 0;
            a->non_res.highest_vcn = 249274367ULL;
            a->non_res.data_runs_offset = 72;
            a->non_res.compression_unit = 0;
            a->non_res.allocated_size = 249274368ULL * 4096ULL; // ~951 GB
            a->non_res.data_size      = 249274368ULL * 4096ULL;
            std::memcpy(rec.data() + off + 64, bad_name, 8);
            // Data run: header=0x04 (len=4 bytes, off=0 bytes -> SPARSE!), cluster_len=249274368, end=0x00
            const hs::u8 runs[] = { 0x04, 0x00, 0xA0, 0xDB, 0x0E, 0x00 };
            std::memcpy(rec.data() + off + 72, runs, sizeof(runs));
            off += a->length;
        }
        *reinterpret_cast<hs::u32*>(rec.data() + off) = hs::kAttrEnd;

        hs::ParsedMftRecord parsed;
        HS_EXPECT(hs::parse_mft_record(rec.data(), 1024, 512, 8, parsed, 4096), "$BadClus record parses");
        HS_EXPECT(parsed.data_size == 0ULL && parsed.allocated_size == 0ULL,
                  "Healthy $BadClus:$Bad sparse stream reports 0 B allocated instead of full volume size");
    }

    // 7b. FRN 8 ($BadClus) with 3 actual physical bad clusters amidst sparse volume runs
    {
        auto rec = init_mft_rec(8);
        hs::u32 off = 56;
        append_si(rec, off);
        append_fn(rec, off, 5, 3, L"$BadClus");

        const wchar_t bad_name[] = L"$Bad";
        auto* a = reinterpret_cast<hs::MftAttrHeader*>(rec.data() + off);
        a->type = hs::kAttrData;
        a->length = 88;
        a->non_resident = 1;
        a->name_length = 4;
        a->name_offset = 64;
        a->flags = 0;
        a->non_res.lowest_vcn = 0;
        a->non_res.highest_vcn = 34ULL;
        a->non_res.data_runs_offset = 72;
        a->non_res.compression_unit = 0;
        a->non_res.allocated_size = 35ULL * 4096ULL;
        a->non_res.data_size      = 35ULL * 4096ULL;
        std::memcpy(rec.data() + off + 64, bad_name, 8);
        // 16 sparse + 3 real at LCN 32 + 16 sparse + terminator
        const hs::u8 runs[] = { 0x01, 0x10, 0x11, 0x03, 0x20, 0x01, 0x10, 0x00 };
        std::memcpy(rec.data() + off + 72, runs, sizeof(runs));
        off += a->length;
        *reinterpret_cast<hs::u32*>(rec.data() + off) = hs::kAttrEnd;

        hs::ParsedMftRecord parsed;
        HS_EXPECT(hs::parse_mft_record(rec.data(), 1024, 512, 8, parsed, 4096), "$BadClus with bad sectors parses");
        HS_EXPECT(parsed.allocated_size == 3ULL * 4096ULL,
                  "$BadClus with 3 physical bad clusters counts only non-sparse clusters (12288 B)");
    }
}

void test_regex_engine() {
    std::printf("Running test_regex_engine...\n");
    hs::RegexEngine re;
    HS_EXPECT(re.compile("^mft_.*\\.h$", false), "compile ^mft_.*\\.h$");
    HS_EXPECT(re.literal_prefilter() == "mft_", "AVX2 literal prefilter extracted");
    HS_EXPECT(re.search("mft_parser.h"), "match mft_parser.h");
    HS_EXPECT(re.search("MFT_RAW_READER.H"), "nocase match MFT_RAW_READER.H");
    HS_EXPECT(!re.search("my_mft_parser.h"), "anchored ^ rejects prefix");
    HS_EXPECT(!re.search("mft_parser.cpp"), "anchored $ rejects .cpp");

    hs::RegexEngine re2;
    HS_EXPECT(re2.compile("(vulkan|dx12)_[a-z]+_[0-9]{2,4}\\.cpp", false), "compile alternation + quantifiers");
    HS_EXPECT(re2.search("vulkan_pass_042.cpp"), "match vulkan_pass_042.cpp");
    HS_EXPECT(re2.search("dx12_node_99.cpp"), "match dx12_node_99.cpp");
    HS_EXPECT(!re2.search("opengl_pass_042.cpp"), "reject opengl");

    // Pathological backtracking regex (must stay instant in Thompson NFA!)
    hs::RegexEngine evil;
    HS_EXPECT(evil.compile("a?a?a?a?a?a?a?a?a?a?a?a?a?a?a?a?a?a?a?a?aaaaaaaaaaaaaaaaaaaa", true),
              "compile pathological regex");
    HS_EXPECT(evil.search("aaaaaaaaaaaaaaaaaaaa"), "Thompson NFA handles evil pattern linearly");
}

void test_database_query_and_persistence() {
    std::printf("Running test_database_query_and_persistence...\n");
    hs::FileDatabase db;
    db.build_synthetic(100, 5000);
    HS_EXPECT(db.live_dir_count() == 101, "100 dirs + root");
    HS_EXPECT(db.live_file_count() == 5005, "5000 files + 5 hero files");

    hs::QueryEngine qe(db);
    hs::SearchOptions opts{};
    hs::SortSpec sort{ hs::SortColumn::Name, true };

    // 1. Substring + AVX2 Arena fast path
    auto r1 = qe.execute("vulkan_renderer", opts, sort);
    HS_EXPECT(r1.entries.size() == 1, "find vulkan_renderer.cpp");

    // 2. Chinese Pinyin initial + full + fuzzy search + narrowing + toggle invalidation
    auto r_py = qe.execute("wjgl", opts, sort);
    HS_EXPECT(r_py.entries.size() >= 1, "Pinyin initial search wjgl finds 文件管理方案.docx");

    auto r_full = qe.execute("wenjianguanli", opts, sort);
    HS_EXPECT(r_full.entries.size() >= 1, "Full Pinyin search wenjianguanli finds 文件管理方案.docx");

    auto r_fuzzy_on = qe.execute("wengjiang", opts, sort);
    HS_EXPECT(r_fuzzy_on.entries.size() >= 1, "Fuzzy Pinyin wengjiang finds 文件管理方案.docx with default fuzzy");

    hs::SearchOptions opts_strict = opts;
    opts_strict.fuzzy_pinyin = 0;
    auto r_fuzzy_off = qe.execute("wengjiang", opts_strict, sort);
    HS_EXPECT(r_fuzzy_off.entries.empty(), "Strict Pinyin (fuzzy=0) rejects wengjiang");

    auto r_mix = qe.execute("cwbb_2026", opts, sort);
    HS_EXPECT(r_mix.entries.size() >= 1, "Mixed Pinyin+ASCII cwbb_2026 finds 财务报表_2026.xlsx");

    // Incremental narrowing on full Pinyin typing sequence
    qe.invalidate_cache();
    auto r_p1 = qe.execute("wen", opts, sort);
    auto r_p2 = qe.execute("wenj", opts, sort);
    auto r_p3 = qe.execute("wenjianguanli", opts, sort);
    HS_EXPECT(r_p2.used_narrowing && r_p3.used_narrowing, "Full Pinyin typing uses narrowing cache");
    HS_EXPECT(r_p3.entries.size() >= 1 && r_p3.entries.size() <= r_p2.entries.size() && r_p2.entries.size() <= r_p1.entries.size(),
              "Full Pinyin narrowing is monotonic and finds 文件管理方案.docx");

    // Toggling fuzzy_pinyin must invalidate narrowing cache!
    qe.invalidate_cache();
    (void)qe.execute("wengj", opts_strict, sort); // caches 0 entries for strict
    auto r_toggle = qe.execute("wengjian", opts, sort); // fuzzy ON must NOT narrow from strict's 0 cache!
    HS_EXPECT(!r_toggle.used_narrowing && r_toggle.entries.size() >= 1,
              "Changing fuzzy_pinyin invalidates narrowing cache and finds 文件管理方案.docx");

    // 3. Extension filter + OR + NOT
    auto r_ext = qe.execute("ext:cpp;h vulkan !test", opts, sort);
    HS_EXPECT(!r_ext.entries.empty(), "ext:cpp;h vulkan !test finds results");
    for (auto ref : r_ext.entries) {
        const auto ext = db.get_ext_name(ref);
        const auto nm  = db.get_name_str(ref);
        HS_EXPECT((ext == "cpp" || ext == "h"), "ext filter respected");
        HS_EXPECT(!hs::contains_nocase_simd(nm, "test"), "!test respected");
    }

    // 4. Size filter
    auto r_sz = qe.execute("size:>50mb", opts, sort);
    for (auto ref : r_sz.entries) {
        HS_EXPECT(!ref.is_dir() && db.get_size(ref) > 50ULL * 1048576ULL, "size:>50mb respected");
    }

    // 5. Incremental narrowing cache
    auto r_n1 = qe.execute("vul", opts, sort);
    auto r_n2 = qe.execute("vulk", opts, sort);
    HS_EXPECT(r_n2.used_narrowing, "Narrowing cache engaged on vul -> vulk");
    HS_EXPECT(r_n2.entries.size() <= r_n1.entries.size(), "Narrowing monotonic");

    // 6. Folder-only & Path filter & *.ext fast-path
    auto r_dir = qe.execute("folder:render", opts, sort);
    HS_EXPECT(!r_dir.entries.empty(), "folder:render finds dirs");
    for (auto ref : r_dir.entries) HS_EXPECT(ref.is_dir(), "folder: returns dirs only");

    auto r_md = qe.execute("*.md", opts, sort);
    HS_EXPECT(!r_md.entries.empty(), "*.md fast-path matches .md files");
    for (auto ref : r_md.entries) {
        HS_EXPECT(!ref.is_dir() && db.get_ext_name(ref) == "md", "*.md returns only .md files");
    }

    // 7. Binary persistence roundtrip (.db Front-Coding)
    wchar_t tmp[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, tmp);
    const std::wstring db_file = std::wstring(tmp) + L"hs_unit_test.db";
    HS_EXPECT(hs::DbPersistence::save(db, db_file), "DbPersistence::save succeeds");

    hs::FileDatabase db2;
    HS_EXPECT(hs::DbPersistence::load(db2, db_file), "DbPersistence::load succeeds");
    DeleteFileW(db_file.c_str());

    HS_EXPECT(db2.live_dir_count() == db.live_dir_count(), "Loaded dir count matches");
    HS_EXPECT(db2.live_file_count() == db.live_file_count(), "Loaded file count matches");
    hs::QueryEngine qe2(db2);
    auto r_py2 = qe2.execute("xmjg", opts, sort);
    HS_EXPECT(r_py2.entries.size() >= 1, "Loaded v3 DB retains initial Pinyin (xmjg -> 项目架构设计.pdf)");
    HS_EXPECT(r_py2.used_arena_avx2, "Pinyin-enabled ASCII query engages Bloom+AVX2 fast path");
    auto r_py2_full = qe2.execute("xianmujiagou", opts, sort);
    HS_EXPECT(r_py2_full.entries.size() >= 1, "Loaded v3 DB retains fuzzy full Pinyin (xianmujiagou -> 项目架构设计.pdf)");

    // 8. VirtualAll parity (clean + after live delete, rename, USN create)
    {
        auto v_clean = qe2.execute("", opts, sort, nullptr, 0, true);
        auto m_clean = qe2.execute("", opts, sort, nullptr, 0, false);
        HS_EXPECT(v_clean.used_virtual_all, "Empty unfiltered query uses VirtualAll");
        HS_EXPECT(v_clean.count() == m_clean.entries.size(), "VirtualAll count matches materialized");
        bool all_eq = true;
        for (size_t i = 0; i < m_clean.entries.size(); ++i) {
            if (v_clean.entry_at(db2, i) != m_clean.entries[i]) { all_eq = false; break; }
        }
        HS_EXPECT(all_eq, "VirtualAll row-by-row matches materialized Name ASC");

        // Mutate: delete 2 files, rename 1 file, create 1 file via USN
        db2.mark_entry_deleted(hs::EntryRef::make_file(10));
        db2.mark_entry_deleted(hs::EntryRef::make_file(500));
        db2.update_entry_name(hs::EntryRef::make_file(100), "aaa_renamed_top.cpp");
        std::vector<hs::FsChangeEvent> batch;
        hs::FsChangeEvent ev{};
        ev.volume_id = 0;
        ev.kind = hs::FsChangeKind::Create;
        ev.frn = 9999999ULL;
        ev.parent_frn = 5;
        ev.name = "mmm_created_live.txt";
        ev.file_size = 5000000000ULL; // > 4GB overflow test!
        ev.date_modified = 134200000000000000ULL;
        ev.attrs = FILE_ATTRIBUTE_ARCHIVE;
        batch.push_back(ev);
        HS_EXPECT(db2.apply_changes(batch, 0, 12345) == 1, "USN create applied cleanly");

        auto v_mut = qe2.execute("", opts, sort, nullptr, 0, true);
        auto m_mut = qe2.execute("", opts, sort, nullptr, 0, false);
        HS_EXPECT(v_mut.used_virtual_all, "VirtualAll stays active with live dead+delta+rename");
        HS_EXPECT(v_mut.count() == m_mut.entries.size(), "Mutated VirtualAll count matches materialized");
        bool sorted_ok = true;
        std::string prev_nm, cur_nm;
        const size_t dc = db2.live_dir_count();
        for (size_t i = dc; i < v_mut.count(); ++i) {
            const auto r = v_mut.entry_at(db2, i);
            if (!db2.is_alive(r) || r.is_dir()) { sorted_ok = false; break; }
            db2.get_name(r, cur_nm);
            if (i > dc && hs::compare_nocase_ascii(prev_nm, cur_nm) > 0) { sorted_ok = false; break; }
            prev_nm = cur_nm;
        }
        HS_EXPECT(sorted_ok, "Mutated VirtualAll files remain strictly sorted & alive");

        // Verify >4GB file size roundtrips through size32 overflow & v2 save/load!
        auto r_big = qe2.execute("mmm_created_live", opts, sort);
        HS_EXPECT(r_big.entries.size() == 1, "Live-created delta file found via Bloom+AVX2");
        if (!r_big.entries.empty()) {
            HS_EXPECT(db2.get_size(r_big.entries[0]) == 5000000000ULL, ">4GB file size preserved exactly");
        }
        const std::wstring db_file2 = std::wstring(tmp) + L"hs_unit_test_v2_compact.db";
        HS_EXPECT(hs::DbPersistence::save(db2, db_file2), "Save compacts & persists v2");
        hs::FileDatabase db3;
        HS_EXPECT(hs::DbPersistence::load(db3, db_file2), "Reload compacted v2 succeeds");
        DeleteFileW(db_file2.c_str());
        hs::QueryEngine qe3(db3);
        auto r_big3 = qe3.execute("mmm_created_live", opts, sort);
        HS_EXPECT(r_big3.entries.size() == 1 && db3.get_size(r_big3.entries[0]) == 5000000000ULL,
                  ">4GB file size survives v2 save/load");
        auto r_ren3 = qe3.execute("aaa_renamed_top", opts, sort);
        HS_EXPECT(r_ren3.entries.size() == 1, "Renamed file survives compaction + v2 reload");
    }

    // 9. PathSubstr SplitSlash (d:\engine without trailing slash) & DirOnly (d:\engine_0\) & PathOrName parity
    {
        auto r_split = qe.execute("d:\\engine_0", opts, sort);
        size_t expected = 0;
        std::string fp;
        for (hs::u32 i = 0; i < db.dirs().size(); ++i) {
            if (!db.dirs().is_alive(i)) continue;
            db.get_entry_full_path(hs::EntryRef::make_dir(i), fp);
            if (hs::contains_nocase_simd(fp, "d:\\engine_0")) ++expected;
        }
        for (hs::u32 i = 0; i < db.files().size(); ++i) {
            if (!db.files().is_alive(i)) continue;
            db.get_entry_full_path(hs::EntryRef::make_file(i), fp);
            if (hs::contains_nocase_simd(fp, "d:\\engine_0")) ++expected;
        }
        HS_EXPECT(r_split.entries.size() == expected && expected > 0,
                  "SplitSlash PathSubstr (d:\\engine_0) matches brute-force full-path count exactly");

        auto r_dironly = qe.execute("d:\\engine_0\\", opts, sort);
        size_t exp_dironly = 0;
        for (hs::u32 i = 0; i < db.dirs().size(); ++i) {
            if (!db.dirs().is_alive(i)) continue;
            db.get_entry_full_path(hs::EntryRef::make_dir(i), fp);
            fp.push_back('\\');
            if (hs::contains_nocase_simd(fp, "d:\\engine_0\\")) ++exp_dironly;
        }
        for (hs::u32 i = 0; i < db.files().size(); ++i) {
            if (!db.files().is_alive(i)) continue;
            db.get_entry_full_path(hs::EntryRef::make_file(i), fp);
            if (hs::contains_nocase_simd(fp, "d:\\engine_0\\")) ++exp_dironly;
        }
        HS_EXPECT(r_dironly.entries.size() == exp_dironly && exp_dironly > 0,
                  "DirOnly PathSubstr (d:\\engine_0\\) matches brute-force count exactly");

        auto r_zdrive = qe.execute("z:\\nonexistent\\", opts, sort);
        HS_EXPECT(r_zdrive.entries.empty(), "Drive-prefix filter skips non-matching volumes cleanly");

        auto r_empty = qe.execute("empty:", opts, sort);
        for (auto ref : r_empty.entries) HS_EXPECT(ref.is_dir(), "empty: returns only dirs");
    }
}

void test_block_arena_and_bloom_simd() {
    std::printf("Running test_block_arena_and_bloom_simd...\n");
    std::vector<std::string> names;
    names.reserve(500);
    for (int i = 0; i < 498; ++i) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "asset_prefix_%04d_item.cpp", i);
        names.emplace_back(buf);
    }
    // Include a >255-byte filename to verify 16-bit extended length encoding!
    names.emplace_back(std::string(310, 'z') + ".txt");
    names.emplace_back("zzz_中文测试文件名.docx");
    std::sort(names.begin(), names.end(), [](const std::string& a, const std::string& b) {
        return hs::compare_nocase_ascii(a, b) < 0;
    });

    hs::BlockNameArena::Builder bld;
    bld.reserve(static_cast<hs::u32>(names.size()));
    for (const auto& s : names) bld.append(s);
    hs::BlockNameArena arena;
    bld.finish(arena);

    HS_EXPECT(arena.entry_count() == names.size(), "BlockNameArena entry count");
    bool decode_ok = true;
    std::string out;
    for (size_t i = 0; i < names.size(); ++i) {
        arena.get_entry(static_cast<hs::u32>(i), out);
        if (out != names[i]) { decode_ok = false; break; }
    }
    HS_EXPECT(decode_ok, "BlockNameArena random decode matches all 500 names including >255B");

    const hs::u32 lb = arena.lower_bound_nocase("asset_prefix_0250_item.cpp");
    arena.get_entry(lb, out);
    HS_EXPECT(out == "asset_prefix_0250_item.cpp", "BlockNameArena lower_bound_nocase exact match");

    // Verify AVX2 VPTEST Bloom256 scan matches scalar bitmask check 100%
    const hs::Bloom256 qmask = hs::compute_bigram_bloom256_nocase("0250");
    hs::u32 simd_hits[64];
    size_t next_b = 0;
    const size_t n_simd = hs::scan_bloom256_range_simd(
        reinterpret_cast<const hs::u64*>(arena.block_blooms()), 0, arena.block_count(),
        qmask.w, simd_hits, 64, next_b);
    size_t n_scalar = 0;
    bool found_target_block = false;
    for (hs::u32 b = 0; b < arena.block_count(); ++b) {
        if (arena.block_blooms()[b].contains_all(qmask)) {
            if (b == (lb >> hs::BlockNameArena::kBlockShift)) found_target_block = true;
            ++n_scalar;
        }
    }
    HS_EXPECT(n_simd == n_scalar && found_target_block, "AVX2 VPTEST Bloom256 scan matches scalar with zero false negatives");

    // Verify BlockNameArena v4 ext stripping (exact lowercase stripped, mixed-case .PNG preserved verbatim!)
    {
        std::vector<std::string> fnames = {
            "alpha_001.cpp", "alpha_001.meta", "alpha_001.PNG", "alpha_002.cpp",
            "alpha_002.meta", "beta_long_prefix_" + std::string(150, 'x') + "_1.json",
            "beta_long_prefix_" + std::string(150, 'x') + "_2.json", ".gitignore"
        };
        std::sort(fnames.begin(), fnames.end(), [](const std::string& a, const std::string& b) {
            return hs::compare_nocase_ascii(a, b) < 0;
        });
        hs::ExtInterner ext_i;
        std::vector<hs::u16> fexts;
        hs::BlockNameArena::Builder fb;
        for (const auto& s : fnames) {
            const hs::u16 eid = ext_i.intern(hs::FileDatabase::extract_ext(s));
            fexts.push_back(eid);
            fb.append(s, ext_i.name(eid));
        }
        hs::BlockNameArena farena;
        fb.finish(farena);
        auto ext_lk = [&](hs::u32 idx) noexcept { return ext_i.name(fexts[idx]); };
        bool ext_rt_ok = true;
        char sbuf[1024];
        for (hs::u32 i = 0; i < fnames.size(); ++i) {
            farena.get_entry(i, out, ext_lk);
            const auto sv = farena.get_entry_buf(i, sbuf, sizeof(sbuf), ext_lk);
            if (out != fnames[i] || sv != fnames[i]) { ext_rt_ok = false; break; }
        }
        HS_EXPECT(ext_rt_ok, "BlockNameArena v4 ext-strip + mixed-case .PNG + >126 shared prefix roundtrip exact");

        const hs::u32 lb2 = farena.lower_bound_nocase("alpha_001.PNG", ext_lk);
        farena.get_entry(lb2, out, ext_lk);
        HS_EXPECT(out == "alpha_001.PNG", "BlockNameArena v4 lower_bound_nocase with ext_lookup exact");
    }

    // Verify scan_u8_eq_simd AVX2 parity against scalar across 1000 elements
    {
        std::vector<hs::u8> arr(1000, 0);
        std::vector<hs::u32> expected;
        for (hs::u32 i = 0; i < 1000; ++i) {
            arr[i] = static_cast<hs::u8>((i * 37u) % 251u);
            if (arr[i] == 42u) expected.push_back(i);
        }
        std::vector<hs::u32> got;
        hs::u32 tmp_idx[64];
        size_t pos = 0;
        while (pos < arr.size()) {
            size_t next = pos;
            const size_t cnt = hs::scan_u8_eq_simd(arr.data(), pos, arr.size(), 42u, tmp_idx, 64, next);
            pos = next;
            got.insert(got.end(), tmp_idx, tmp_idx + cnt);
        }
        HS_EXPECT(got == expected, "AVX2 scan_u8_eq_simd matches scalar 100%");
    }

    // Verify CompactCtimeColumn, CompactSizeColumn, and CompactExtColumn exact lossless behavior
    {
        constexpr hs::u32 N = 300;
        std::vector<hs::u32> mt(N);
        std::vector<hs::u64> ct(N);
        for (hs::u32 i = 0; i < N; ++i) {
            const hs::u64 base_ft = hs::kFiletimeEpoch1970 + static_cast<hs::u64>(1700000000ULL + i * 10ULL) * hs::kFiletimeTicksPerSec;
            mt[i] = hs::pack_filetime32(base_ft);
            ct[i] = (i % 5 == 0) ? (base_ft - 3600ULL * hs::kFiletimeTicksPerSec) : base_ft;
        }
        ct[123] = 50000000000ULL; // pre-1970 overflow!
        hs::CompactCtimeColumn ccol;
        ccol.build_from_u64(N, ct.data(), mt.data());
        bool ct_ok = true;
        for (hs::u32 i = 0; i < N; ++i) {
            if (ccol.get_ctime(i, mt[i]) != ct[i]) { ct_ok = false; break; }
        }
        HS_EXPECT(ct_ok, "CompactCtimeColumn rank-indexed sparse lookup 100% lossless (incl. overflow)");

        std::vector<hs::u64> sz(N);
        for (hs::u32 i = 0; i < N; ++i) {
            if (i % 9 == 0) sz[i] = 100000ULL + i * 1024ULL;
            else sz[i] = i * 100ULL;
        }
        sz[77] = 6000000000ULL; // >4GB overflow!
        hs::CompactSizeColumn scol;
        scol.build_from_getter(N, [&](hs::u32 i) { return sz[i]; }, 16);
        bool sz_ok = true;
        for (hs::u32 i = 0; i < N; ++i) {
            if (scol.get_size(i) != sz[i]) { sz_ok = false; break; }
        }
        scol.update_live(10, 500000ULL);   // small -> large
        scol.update_live(9, 1234ULL);      // large -> small
        scol.update_live(18, 7000000000ULL); // large -> >4GB
        HS_EXPECT(sz_ok && scol.get_size(10) == 500000ULL && scol.get_size(9) == 1234ULL &&
                  scol.get_size(18) == 7000000000ULL,
                  "CompactSizeColumn rank-indexed + live modify small/large/>4GB 100% lossless");

        hs::CompactExtColumn ecol;
        ecol.build_from_getter(N, [](hs::u32 i) -> hs::u16 {
            return (i % 50 == 0) ? static_cast<hs::u16>(300 + i) : static_cast<hs::u16>(i % 200);
        }, 16);
        bool ext_ok = true;
        for (hs::u32 i = 0; i < N; ++i) {
            const hs::u16 exp = (i % 50 == 0) ? static_cast<hs::u16>(300 + i) : static_cast<hs::u16>(i % 200);
            if (ecol.get_ext_id(i) != exp) { ext_ok = false; break; }
        }
        ecol.update_live(5, 999);
        ecol.update_live(50, 7);
        HS_EXPECT(ext_ok && ecol.get_ext_id(5) == 999 && ecol.get_ext_id(50) == 7,
                  "CompactExtColumn u8 + rare fallback + live update 100% lossless");
    }
}

void test_updater_json_and_semver() {
    std::printf("Running test_updater_json_and_semver...\n");
    const auto v010 = hs::SelfUpdater::parse_semver("v0.1.0");
    const auto v020 = hs::SelfUpdater::parse_semver("v0.2.0");
    const auto v100 = hs::SelfUpdater::parse_semver("1.0.0");
    HS_EXPECT(v020 > v010 && v100 > v020 && !(v010 > v020), "SemVer ordering");

    const char* sample_json = R"({
      "tag_name": "v0.2.0",
      "html_url": "https://github.com/braveocean/HyperSearch/releases/tag/v0.2.0",
      "body": "## What's New\n- Faster AVX2 scan\n- Bug fixes",
      "assets": [
        {
          "name": "HyperSearch.exe",
          "size": 1548288,
          "browser_download_url": "https://github.com/braveocean/HyperSearch/releases/download/v0.2.0/HyperSearch.exe"
        },
        {
          "name": "SHA256SUMS.txt",
          "size": 180,
          "browser_download_url": "https://github.com/braveocean/HyperSearch/releases/download/v0.2.0/SHA256SUMS.txt"
        }
      ]
    })";

    const auto rel = hs::SelfUpdater::parse_github_release_json(sample_json, v010);
    HS_EXPECT(rel.found && rel.update_available, "Release parsed and flagged newer");
    HS_EXPECT(rel.tag_name == "v0.2.0", "tag_name parsed");
    HS_EXPECT(rel.exe_asset_name == "HyperSearch.exe", "exe asset matched");
    HS_EXPECT(rel.exe_size_bytes == 1548288, "exe asset size parsed");
    HS_EXPECT(!rel.sha256sums_url.empty(), "SHA256SUMS.txt asset detected");

    const char* sums =
        "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef  HyperSearch.exe\n"
        "ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff  hs.exe\n";
    HS_EXPECT(hs::SelfUpdater::extract_expected_sha256(sums, "HyperSearch.exe") ==
              "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
              "SHA256SUMS extraction");
}

void test_disk_tree_aggregation_and_deduction() {
    std::printf("Running test_disk_tree_aggregation_and_deduction...\n");

    auto make_scan = [](bool include_dlc) {
        hs::RawScanResult scan;
        scan.volume.volume_id = 0;
        scan.volume.drive_letter = L'D';
        scan.volume.root_path = "D:";
        scan.volume.fs_name = "NTFS";
        scan.volume.is_ntfs = true;
        scan.volume.used_raw_mft = true;
        scan.root_frn = 5;
        scan.elapsed_ms = 12.5;
        scan.access_denied_dirs = 1;
        scan.success = true;

        auto push_rec = [&](hs::u64 frn, hs::u64 parent_frn, std::string_view nm,
                            bool is_dir, hs::u64 logical, hs::u64 alloc, hs::u8 flags,
                            hs::u64 mtime) {
            hs::RawRecord r{};
            r.frn = frn;
            r.parent_frn = parent_frn;
            r.file_size = logical;
            r.allocated_size = alloc;
            r.date_modified = mtime;
            r.name_off = scan.names.append(nm);
            r.name_len = static_cast<hs::u16>(nm.size());
            r.is_dir = is_dir ? 1 : 0;
            r.flags = flags;
            r.attrs = is_dir ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_ARCHIVE;
            scan.records.push_back(r);
        };

        // Intentionally push Docs before Games to verify child sorting puts Games first
        push_rec(5, 5, "D:", true, 0, 0, 0, 100);
        push_rec(10, 5, "Docs", true, 0, 0, 0, 200);
        push_rec(11, 5, "Games", true, 0, 0, 0, 300);
        push_rec(20, 11, "big.pak", false, 500000ULL, 524288ULL, 0, 400);
        push_rec(20, 11, "big_link.pak", false, 500000ULL, 0ULL, hs::kRawFlagHardlinkDup, 400);
        push_rec(21, 10, "notes.txt", false, 1000ULL, 4096ULL, 0, 250);
        if (include_dlc) {
            push_rec(12, 11, "DLC", true, 0, 0, 0, 500);
            push_rec(22, 12, "patch.pak", false, 200000ULL, 204800ULL, 0, 510);
            push_rec(23, 12, "movie.mp4", false, 300000ULL, 307200ULL, 0, 520);
        }
        return scan;
    };

    hs::VolumeSpaceInfo space;
    space.total_bytes = 10000000ULL;
    space.free_bytes = 8000000ULL;
    space.used_bytes = 2000000ULL;
    space.cluster_size = 4096ULL;
    space.volume_label = "Data";
    space.is_whole_volume = true;

    auto tree = hs::DiskTree::build(make_scan(true), space);
    HS_EXPECT(tree != nullptr, "DiskTree::build returns non-null");
    if (!tree) return;

    const hs::u32 root_id = tree->root_id();
    const auto& root = tree->node(root_id);

    // 2. Root aggregation (hardlink dup NOT double-counted in allocated_size)
    HS_EXPECT(root.allocated_size == 524288ULL + 204800ULL + 307200ULL + 4096ULL,
              "Root allocated_size excludes hardlink duplicate");
    HS_EXPECT(root.logical_size == 500000ULL + 500000ULL + 200000ULL + 300000ULL + 1000ULL,
              "Root logical_size sums all files");
    HS_EXPECT(root.file_count == 5u && root.folder_count == 3u,
              "Root file_count == 5 and folder_count == 3");
    HS_EXPECT(tree->used_raw_mft() && tree->access_denied_dirs() == 1u && tree->scan_ms() == 12.5,
              "Tree preserves scan metadata");

    // 3. Root children sorted descending, get_full_path_str, ext_stats
    auto root_children = tree->children_of(root_id);
    HS_EXPECT(root_children.size() == 2 &&
              tree->name(root_children[0]) == "Games" &&
              tree->name(root_children[1]) == "Docs",
              "Root children sorted descending (Games before Docs)");

    hs::u32 games_id = root_children[0];
    hs::u32 docs_id = root_children[1];
    hs::u32 dlc_id = hs::kInvalidId;
    for (hs::u32 cid : tree->children_of(games_id)) {
        if (tree->name(cid) == "DLC") { dlc_id = cid; break; }
    }
    HS_EXPECT(dlc_id != hs::kInvalidId, "Found DLC directory");
    HS_EXPECT(tree->get_full_path_str(dlc_id) == "D:\\Games\\DLC",
              "get_full_path_str(dlc_id) == D:\\Games\\DLC");
    HS_EXPECT(tree->get_full_path_str(root_id) == "D:\\",
              "get_full_path_str(root_id) == D:\\");

    const auto& exts = tree->ext_stats();
    HS_EXPECT(exts.size() == 3 &&
              tree->ext_name(exts[0].ext_id) == "pak" &&
              exts[0].allocated_size == 729088ULL &&
              exts[0].file_count == 3u,
              "ext_stats ranks pak first with 729088 allocated and 3 files");

    // Verify files_by_size descending
    HS_EXPECT(tree->files_by_size().size() == 5 &&
              tree->name(tree->files_by_size()[0]) == "big.pak",
              "files_by_size sorted descending with big.pak first");

    // 4. Delete DLC subtree and compare against fresh DiskTree without DLC
    const hs::DeletionDelta dlc_delta = tree->mark_deleted(dlc_id);
    HS_EXPECT(dlc_delta.logical_freed == 500000ULL &&
              dlc_delta.allocated_freed == 512000ULL &&
              dlc_delta.files_removed == 2u &&
              dlc_delta.folders_removed == 1u,
              "mark_deleted(DLC) returns exact DeletionDelta");
    HS_EXPECT(!tree->is_alive(dlc_id), "DLC marked dead");
    HS_EXPECT(tree->space().used_bytes == 2000000ULL - 512000ULL &&
              tree->space().free_bytes == 8000000ULL + 512000ULL,
              "VolumeSpaceInfo updated after deletion");

    auto fresh_no_dlc = hs::DiskTree::build(make_scan(false), space);
    HS_EXPECT(fresh_no_dlc != nullptr, "Fresh DiskTree without DLC built");
    if (fresh_no_dlc) {
        const auto& fr = fresh_no_dlc->node(fresh_no_dlc->root_id());
        const auto& cur_root = tree->node(root_id);
        HS_EXPECT(cur_root.allocated_size == fr.allocated_size &&
                  cur_root.logical_size == fr.logical_size &&
                  cur_root.file_count == fr.file_count &&
                  cur_root.folder_count == fr.folder_count,
                  "Mutated root matches fresh DiskTree without DLC 100%");

        bool ext_match = (tree->ext_stats().size() == fresh_no_dlc->ext_stats().size());
        if (ext_match) {
            for (size_t i = 0; i < tree->ext_stats().size(); ++i) {
                const auto& a = tree->ext_stats()[i];
                const auto& b = fresh_no_dlc->ext_stats()[i];
                if (tree->ext_name(a.ext_id) != fresh_no_dlc->ext_name(b.ext_id) ||
                    a.allocated_size != b.allocated_size ||
                    a.logical_size != b.logical_size ||
                    a.file_count != b.file_count ||
                    a.color_idx != b.color_idx) {
                    ext_match = false;
                    break;
                }
            }
        }
        HS_EXPECT(ext_match, "Mutated ext_stats matches fresh DiskTree without DLC 100%");
    }

    // 5. Delete single file notes.txt -> Docs drops to 0 bytes, 0 files, txt disappears
    hs::u32 notes_id = hs::kInvalidId;
    for (hs::u32 cid : tree->children_of(docs_id)) {
        if (tree->name(cid) == "notes.txt") { notes_id = cid; break; }
    }
    HS_EXPECT(notes_id != hs::kInvalidId, "Found notes.txt");
    const hs::DeletionDelta notes_delta = tree->mark_deleted(notes_id);
    HS_EXPECT(notes_delta.logical_freed == 1000ULL &&
              notes_delta.allocated_freed == 4096ULL &&
              notes_delta.files_removed == 1u &&
              notes_delta.folders_removed == 0u,
              "mark_deleted(notes.txt) delta exact");
    HS_EXPECT(tree->node(docs_id).allocated_size == 0ULL &&
              tree->node(docs_id).logical_size == 0ULL &&
              tree->node(docs_id).file_count == 0u,
              "Docs drops to 0 bytes and 0 files");
    bool has_txt = false;
    for (const auto& es : tree->ext_stats()) {
        if (tree->ext_name(es.ext_id) == "txt") { has_txt = true; break; }
    }
    HS_EXPECT(!has_txt, "txt extension removed from ext_stats when file_count reaches 0");

    // 6. Virtual system meta node cannot be deleted
    const hs::u64 root_alloc_before_v = tree->node(root_id).allocated_size;
    const hs::u32 v_id = tree->append_virtual_node("[系统保留 / 卷影副本]", 1048576ULL, hs::kDiskNodeSystemMeta);
    HS_EXPECT(v_id != hs::kInvalidId &&
              tree->node(v_id).is_virtual() &&
              tree->node(v_id).is_system_meta() &&
              tree->node(root_id).allocated_size == root_alloc_before_v + 1048576ULL,
              "append_virtual_node adds virtual node to root");
    const hs::DeletionDelta v_delta = tree->mark_deleted(v_id);
    HS_EXPECT(v_delta.allocated_freed == 0ULL &&
              v_delta.logical_freed == 0ULL &&
              v_delta.files_removed == 0u &&
              v_delta.folders_removed == 0u &&
              tree->is_alive(v_id),
              "mark_deleted refuses to delete virtual/system_meta node");

    // 7. CSV export with UTF-8 BOM, RFC 4180 quoting (comma & quotes), and Chinese headers
    {
        hs::RawScanResult csv_scan;
        csv_scan.volume.root_path = "E:";
        csv_scan.root_frn = 1;
        csv_scan.success = true;
        hs::RawRecord f{};
        f.frn = 2;
        f.parent_frn = 1;
        const std::string special_name = "sales, \"Q4\".csv";
        f.name_off = csv_scan.names.append(special_name);
        f.name_len = static_cast<hs::u16>(special_name.size());
        f.file_size = 1234;
        f.allocated_size = 4096;
        f.is_dir = 0;
        csv_scan.records.push_back(f);

        auto csv_tree = hs::DiskTree::build(std::move(csv_scan), hs::VolumeSpaceInfo{});
        HS_EXPECT(csv_tree != nullptr, "CSV test DiskTree built with synthesized root");
        HS_EXPECT(csv_tree->node(csv_tree->root_id()).allocated_size == 4096ULL,
                  "Synthesized root aggregates child file");

        wchar_t tmp_dir[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, tmp_dir);
        const std::wstring csv_path = std::wstring(tmp_dir) + L"hs_disk_tree_test.csv";
        HS_EXPECT(csv_tree->export_tree_csv(csv_path), "export_tree_csv succeeds");

        std::string content;
        FILE* fp = _wfopen(csv_path.c_str(), L"rb");
        if (fp) {
            char buf[4096];
            size_t n = 0;
            while ((n = std::fread(buf, 1, sizeof(buf), fp)) > 0) {
                content.append(buf, n);
            }
            std::fclose(fp);
        }
        DeleteFileW(csv_path.c_str());

        HS_EXPECT(content.size() >= 3 &&
                  static_cast<unsigned char>(content[0]) == 0xEF &&
                  static_cast<unsigned char>(content[1]) == 0xBB &&
                  static_cast<unsigned char>(content[2]) == 0xBF,
                  "CSV starts with UTF-8 BOM");
        HS_EXPECT(content.find("路径,类型,实际占用(字节),逻辑大小(字节),占比(%),文件数,目录数,修改时间") != std::string::npos,
                  "CSV includes Chinese header");
        HS_EXPECT(content.find("\"E:\\sales, \"\"Q4\"\".csv\"") != std::string::npos,
                  "CSV properly quotes filename containing comma and quotes per RFC 4180");

        const std::wstring nodes_csv_path = std::wstring(tmp_dir) + L"hs_disk_tree_nodes_test.csv";
        HS_EXPECT(csv_tree->export_nodes_csv(nodes_csv_path, { csv_tree->files_by_size()[0] }),
                  "export_nodes_csv succeeds");
        DeleteFileW(nodes_csv_path.c_str());
    }

    // 8. Corrupted NTFS parent cycle breaking + palette determinism
    {
        hs::RawScanResult cyc_scan;
        cyc_scan.volume.root_path = "F:";
        cyc_scan.root_frn = 5;
        cyc_scan.success = true;
        auto push_cyc = [&](hs::u64 frn, hs::u64 pfrn, std::string_view nm, bool is_dir, hs::u64 alloc) {
            hs::RawRecord r{};
            r.frn = frn;
            r.parent_frn = pfrn;
            r.name_off = cyc_scan.names.append(nm);
            r.name_len = static_cast<hs::u16>(nm.size());
            r.is_dir = is_dir ? 1 : 0;
            r.file_size = alloc;
            r.allocated_size = alloc;
            cyc_scan.records.push_back(r);
        };
        push_cyc(100, 101, "LoopA", true, 0);
        push_cyc(101, 100, "LoopB", true, 0);
        push_cyc(102, 101, "in_cycle.bin", false, 8192);

        auto cyc_tree = hs::DiskTree::build(std::move(cyc_scan), hs::VolumeSpaceInfo{});
        HS_EXPECT(cyc_tree != nullptr &&
                  cyc_tree->node(cyc_tree->root_id()).allocated_size == 8192ULL &&
                  cyc_tree->node(cyc_tree->root_id()).file_count == 1u &&
                  cyc_tree->node(cyc_tree->root_id()).folder_count == 2u,
                  "Parent cycle broken and all nodes aggregated into root");

        HS_EXPECT(hs::DiskTree::classify_ext_color("mp4") == hs::DiskTree::classify_ext_color("mkv") &&
                  hs::DiskTree::classify_ext_color("mp4") != hs::DiskTree::classify_ext_color("pak") &&
                  hs::DiskTree::classify_ext_color("dll") != hs::DiskTree::classify_ext_color("exe") &&
                  hs::DiskTree::classify_ext_color("safetensors") != hs::DiskTree::kNoExtColorIdx &&
                  hs::DiskTree::classify_ext_color("vhdx") != hs::DiskTree::classify_ext_color("zip") &&
                  hs::DiskTree::classify_ext_color("") == hs::DiskTree::kNoExtColorIdx &&
                  hs::DiskTree::palette_rgb(0, true) != hs::DiskTree::palette_rgb(0, false),
                  "Palette and extension color classification are deterministic and vivid");
    }
}

void test_disk_scanner_folder_and_placeholder() {
    std::printf("Running test_disk_scanner_folder_and_placeholder...\n");

    wchar_t tmp_base[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, tmp_base);
    const std::wstring root_w = std::wstring(tmp_base) + L"hs_disk_scanner_test_" +
                                std::to_wstring(GetCurrentProcessId());
    const std::wstring sub_a_w = root_w + L"\\sub_a";
    const std::wstring sub_b_w = root_w + L"\\sub_b";
    const std::wstring big_w = sub_a_w + L"\\big.bin";
    const std::wstring tiny_w = sub_a_w + L"\\tiny.txt";
    const std::wstring empty_w = sub_b_w + L"\\empty.dat";

    auto cleanup_tmp = [&]() {
        DeleteFileW(big_w.c_str());
        DeleteFileW(tiny_w.c_str());
        DeleteFileW(empty_w.c_str());
        RemoveDirectoryW(sub_a_w.c_str());
        RemoveDirectoryW(sub_b_w.c_str());
        RemoveDirectoryW(root_w.c_str());
    };
    cleanup_tmp();

    HS_EXPECT(CreateDirectoryW(root_w.c_str(), nullptr) != 0, "Created temp root dir");
    HS_EXPECT(CreateDirectoryW(sub_a_w.c_str(), nullptr) != 0, "Created sub_a dir");
    HS_EXPECT(CreateDirectoryW(sub_b_w.c_str(), nullptr) != 0, "Created sub_b dir");

    auto write_bytes = [](const std::wstring& path, hs::u32 size_bytes) -> bool {
        HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                               FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        bool ok = true;
        if (size_bytes > 0) {
            std::vector<char> buf(size_bytes, 'A');
            DWORD written = 0;
            ok = (WriteFile(h, buf.data(), size_bytes, &written, nullptr) != 0) && (written == size_bytes);
        }
        CloseHandle(h);
        return ok;
    };

    HS_EXPECT(write_bytes(big_w, 16384u), "Wrote sub_a\\big.bin (16384 bytes)");
    HS_EXPECT(write_bytes(tiny_w, 123u), "Wrote sub_a\\tiny.txt (123 bytes)");
    HS_EXPECT(write_bytes(empty_w, 0u), "Wrote sub_b\\empty.dat (0 bytes)");

    const std::string root_utf8 = hs::utf16_to_utf8(root_w);
    const hs::DiskScanTarget target = hs::DiskScanner::make_folder_target(root_utf8);
    HS_EXPECT(!target.is_whole_volume && target.drive_letter == 0 && target.fs_name == "FOLDER",
              "make_folder_target classifies subfolder properly");

    const hs::DiskScanResult res = hs::DiskScanner::scan(target);
    HS_EXPECT(res.success && !res.cancelled && res.tree != nullptr,
              "DiskScanner::scan succeeds on folder target");
    if (res.tree) {
        const auto& root = res.tree->node(res.tree->root_id());
        HS_EXPECT(root.file_count == 3u && root.folder_count == 2u,
                  "Scanned folder root has 3 files and 2 folders");
        HS_EXPECT(root.logical_size == 16507ULL && root.allocated_size >= 16384ULL,
                  "Scanned folder root has logical_size == 16507 and allocated_size >= 16384");
    }

    const hs::DiskScanTarget c_target = hs::DiskScanner::make_folder_target("C:\\");
    HS_EXPECT(c_target.is_whole_volume && c_target.drive_letter == L'C',
              "make_folder_target(\"C:\\\\\") detects whole volume C:");

    // Cancellation test
    const std::atomic<bool> cancel_true{ true };
    const hs::DiskScanResult cancelled_res = hs::DiskScanner::scan(target, nullptr, &cancel_true);
    HS_EXPECT(!cancelled_res.success && cancelled_res.cancelled,
              "DiskScanner::scan respects cancel_flag");

    cleanup_tmp();

    // Reconcile unattributed space tests
    constexpr hs::u64 kMB = 1024ULL * 1024ULL;
    auto make_synthetic_tree = [&](hs::u64 root_alloc, hs::u64 used_bytes, bool whole_vol) {
        hs::RawScanResult raw;
        raw.volume.root_path = whole_vol ? "D:" : "D:\\Folder";
        raw.volume.drive_letter = whole_vol ? L'D' : 0;
        raw.volume.fs_name = whole_vol ? "NTFS" : "FOLDER";
        raw.volume.is_ntfs = whole_vol;
        raw.root_frn = 1;
        raw.success = true;

        hs::RawRecord f{};
        f.frn = 2;
        f.parent_frn = 1;
        const std::string fname = "payload.bin";
        f.name_off = raw.names.append(fname);
        f.name_len = static_cast<hs::u16>(fname.size());
        f.file_size = root_alloc;
        f.allocated_size = root_alloc;
        f.is_dir = 0;
        raw.records.push_back(f);

        hs::VolumeSpaceInfo sp{};
        sp.total_bytes = 100ULL * kMB;
        sp.used_bytes = used_bytes;
        sp.free_bytes = (sp.total_bytes > used_bytes) ? (sp.total_bytes - used_bytes) : 0ULL;
        sp.cluster_size = 4096ULL;
        sp.is_whole_volume = whole_vol;
        return hs::DiskTree::build(std::move(raw), sp);
    };

    {
        auto tree = make_synthetic_tree(10ULL * kMB, 60ULL * kMB, true);
        HS_EXPECT(tree != nullptr, "Synthetic whole-volume tree built (diff 50 MB)");
        if (tree) {
            hs::DiskScanner::reconcile_unattributed_space(*tree);
            const auto children = tree->children_of(tree->root_id());
            hs::u32 v_id = hs::kInvalidId;
            for (hs::u32 cid : children) {
                if (tree->name(cid) == "[系统保留 / 卷影副本]") {
                    v_id = cid;
                    break;
                }
            }
            HS_EXPECT(v_id != hs::kInvalidId,
                      "reconcile_unattributed_space adds [系统保留 / 卷影副本] when diff > 16 MB");
            if (v_id != hs::kInvalidId) {
                const auto& vn = tree->node(v_id);
                HS_EXPECT(vn.allocated_size == 50ULL * kMB && vn.is_virtual() && vn.is_system_meta(),
                          "Virtual placeholder has 50 MB allocated and virtual+system_meta flags");
            }
            HS_EXPECT(tree->node(tree->root_id()).allocated_size == 60ULL * kMB,
                      "Root allocated_size becomes 60 MB after reconciliation");
        }
    }

    {
        auto tree = make_synthetic_tree(10ULL * kMB, 15ULL * kMB, true);
        HS_EXPECT(tree != nullptr, "Synthetic whole-volume tree built (diff 5 MB <= 16 MB)");
        if (tree) {
            hs::DiskScanner::reconcile_unattributed_space(*tree);
            bool found_virtual = false;
            for (hs::u32 cid : tree->children_of(tree->root_id())) {
                if (tree->node(cid).is_virtual()) found_virtual = true;
            }
            HS_EXPECT(!found_virtual && tree->node(tree->root_id()).allocated_size == 10ULL * kMB,
                      "No virtual placeholder added when diff <= 16 MB threshold");
        }
    }

    {
        auto tree = make_synthetic_tree(10ULL * kMB, 90ULL * kMB, false);
        HS_EXPECT(tree != nullptr, "Synthetic non-whole-volume tree built");
        if (tree) {
            hs::DiskScanner::reconcile_unattributed_space(*tree);
            bool found_virtual = false;
            for (hs::u32 cid : tree->children_of(tree->root_id())) {
                if (tree->node(cid).is_virtual()) found_virtual = true;
            }
            HS_EXPECT(!found_virtual && tree->node(tree->root_id()).allocated_size == 10ULL * kMB,
                      "No virtual placeholder added when is_whole_volume is false");
        }
    }
}

void test_cleanup_advisor_and_safety() {
    std::printf("Running test_cleanup_advisor_and_safety...\n");

    // 1. Safety assessments
    HS_EXPECT(hs::assess_deletion_safety("C:\\", hs::kDiskNodeDir | hs::kDiskNodeAlive) ==
                  hs::DeletionSafety::ReadOnlyBlocked,
              "Drive root C:\\ is ReadOnlyBlocked");
    HS_EXPECT(hs::assess_deletion_safety("C:\\$MFT", hs::kDiskNodeSystemMeta | hs::kDiskNodeAlive) ==
                  hs::DeletionSafety::ReadOnlyBlocked,
              "C:\\$MFT with kDiskNodeSystemMeta is ReadOnlyBlocked");
    HS_EXPECT(hs::assess_deletion_safety("C:\\[系统保留 / 卷影副本]",
                                         hs::kDiskNodeVirtual | hs::kDiskNodeSystemMeta | hs::kDiskNodeAlive) ==
                  hs::DeletionSafety::ReadOnlyBlocked,
              "Virtual placeholder is ReadOnlyBlocked");
    HS_EXPECT(hs::assess_deletion_safety("C:\\Windows\\System32\\ntoskrnl.exe", hs::kDiskNodeAlive) ==
                  hs::DeletionSafety::CriticalProtected,
              "Windows\\System32\\ntoskrnl.exe is CriticalProtected");
    HS_EXPECT(hs::assess_deletion_safety("C:\\Windows", hs::kDiskNodeDir | hs::kDiskNodeAlive) ==
                  hs::DeletionSafety::CriticalProtected,
              "C:\\Windows is CriticalProtected");
    HS_EXPECT(hs::assess_deletion_safety("C:\\pagefile.sys", hs::kDiskNodeAlive) ==
                  hs::DeletionSafety::CriticalProtected,
              "C:\\pagefile.sys is CriticalProtected");
    HS_EXPECT(hs::assess_deletion_safety("C:\\Program Files", hs::kDiskNodeDir | hs::kDiskNodeAlive) ==
                  hs::DeletionSafety::CriticalProtected,
              "C:\\Program Files is CriticalProtected");
    HS_EXPECT(hs::assess_deletion_safety("C:\\Windows\\Temp", hs::kDiskNodeDir | hs::kDiskNodeAlive) ==
                  hs::DeletionSafety::Safe,
              "C:\\Windows\\Temp is Safe");
    HS_EXPECT(hs::assess_deletion_safety("D:\\Repo\\.git", hs::kDiskNodeDir | hs::kDiskNodeAlive) ==
                  hs::DeletionSafety::Caution,
              "D:\\Repo\\.git is Caution");
    HS_EXPECT(hs::assess_deletion_safety("D:\\Proj\\node_modules", hs::kDiskNodeDir | hs::kDiskNodeAlive) ==
                  hs::DeletionSafety::Safe,
              "D:\\Proj\\node_modules is Safe");

    // Additional safety edge cases
    HS_EXPECT(hs::assess_deletion_safety("C:\\Users\\Alice\\AppData\\Roaming", hs::kDiskNodeDir | hs::kDiskNodeAlive) ==
                  hs::DeletionSafety::Caution,
              "AppData\\Roaming root is Caution");
    HS_EXPECT(hs::assess_deletion_safety("C:\\Users\\Alice\\Documents", hs::kDiskNodeDir | hs::kDiskNodeAlive) ==
                  hs::DeletionSafety::Caution,
              "Documents root is Caution");
    HS_EXPECT(hs::assess_deletion_safety("C:\\Users\\Alice\\Desktop", hs::kDiskNodeDir | hs::kDiskNodeAlive) ==
                  hs::DeletionSafety::Caution,
              "Desktop root is Caution");
    HS_EXPECT(hs::assess_deletion_safety("C:\\$Recycle.Bin",
                                         hs::kDiskNodeDir | hs::kDiskNodeAlive | hs::kDiskNodeSystemMeta) ==
                  hs::DeletionSafety::Caution,
              "Root $Recycle.Bin with SystemMeta is Caution");
    HS_EXPECT(hs::assess_deletion_safety("C:\\$Recycle.Bin",
                                         hs::kDiskNodeDir | hs::kDiskNodeAlive) ==
                  hs::DeletionSafety::Caution,
              "Root $Recycle.Bin without SystemMeta is Caution");
    HS_EXPECT(hs::assess_deletion_safety("C:\\$Recycle.Bin\\S-1-5-21\\old.tmp",
                                         hs::kDiskNodeAlive | hs::kDiskNodeSystemMeta) ==
                  hs::DeletionSafety::Safe,
              "Item inside $Recycle.Bin is not ReadOnlyBlocked");
    HS_EXPECT(hs::assess_deletion_safety("C:\\$Extend", hs::kDiskNodeDir | hs::kDiskNodeAlive) ==
                  hs::DeletionSafety::ReadOnlyBlocked,
              "C:\\$Extend is ReadOnlyBlocked even without SystemMeta flag");
    HS_EXPECT(hs::assess_deletion_safety("C:\\$Extend\\$UsnJrnl", hs::kDiskNodeAlive) ==
                  hs::DeletionSafety::ReadOnlyBlocked,
              "C:\\$Extend\\$UsnJrnl is ReadOnlyBlocked even without SystemMeta flag");

    HS_EXPECT(hs::deletion_safety_label(hs::DeletionSafety::Safe) == "可安全清理" &&
                  hs::deletion_safety_label(hs::DeletionSafety::Caution) == "请谨慎核实" &&
                  hs::deletion_safety_label(hs::DeletionSafety::CriticalProtected) == "系统关键保护" &&
                  hs::deletion_safety_label(hs::DeletionSafety::ReadOnlyBlocked) == "系统只读禁止",
              "deletion_safety_label returns expected Chinese labels");
    HS_EXPECT(hs::cleanup_category_label(hs::CleanupCategory::SystemTemp) == "系统临时与回收站" &&
                  hs::cleanup_category_label(hs::CleanupCategory::AppAndGpuCache) == "浏览器与显卡缓存" &&
                  hs::cleanup_category_label(hs::CleanupCategory::DevBuildCache) == "开发与引擎构建缓存" &&
                  hs::cleanup_category_label(hs::CleanupCategory::LargeJunkFiles) == "大体积冗余文件",
              "cleanup_category_label returns expected Chinese labels");

    // 2. Synthetic DiskTree cleanup advisor test
    constexpr hs::u64 kMB = 1024ULL * 1024ULL;
    hs::RawScanResult scan;
    scan.volume.volume_id = 0;
    scan.volume.drive_letter = L'C';
    scan.volume.root_path = "C:";
    scan.volume.fs_name = "NTFS";
    scan.volume.is_ntfs = true;
    scan.root_frn = 5;
    scan.success = true;

    auto push_rec = [&](hs::u64 frn, hs::u64 parent_frn, std::string_view nm,
                        bool is_dir, hs::u64 bytes, hs::u8 flags = 0) {
        hs::RawRecord r{};
        r.frn = frn;
        r.parent_frn = parent_frn;
        r.file_size = bytes;
        r.allocated_size = bytes;
        r.name_off = scan.names.append(nm);
        r.name_len = static_cast<hs::u16>(nm.size());
        r.is_dir = is_dir ? 1 : 0;
        r.flags = flags;
        r.attrs = is_dir ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_ARCHIVE;
        scan.records.push_back(r);
    };

    push_rec(5, 5, "C:", true, 0);

    // C:\Windows\Temp\a.tmp (50 MB)
    push_rec(10, 5, "Windows", true, 0);
    push_rec(11, 10, "Temp", true, 0);
    push_rec(12, 11, "a.tmp", false, 50ULL * kMB);

    // C:\Proj\node_modules\pkg\node_modules\inner\big.js (200 MB total)
    push_rec(20, 5, "Proj", true, 0);
    push_rec(21, 20, "node_modules", true, 0);
    push_rec(22, 21, "pkg", true, 0);
    push_rec(23, 22, "node_modules", true, 0);
    push_rec(24, 23, "inner", true, 0);
    push_rec(25, 24, "big.js", false, 200ULL * kMB);

    // C:\Users\me\AppData\Local\NVIDIA\DXCache\s.bin (80 MB)
    push_rec(30, 5, "Users", true, 0);
    push_rec(31, 30, "me", true, 0);
    push_rec(32, 31, "AppData", true, 0);
    push_rec(33, 32, "Local", true, 0);
    push_rec(34, 33, "NVIDIA", true, 0);
    push_rec(35, 34, "DXCache", true, 0);
    push_rec(36, 35, "s.bin", false, 80ULL * kMB);

    // C:\Users\me\Downloads\ubuntu.iso (150 MB)
    push_rec(40, 31, "Downloads", true, 0);
    push_rec(41, 40, "ubuntu.iso", false, 150ULL * kMB);

    // C:\Users\me\Videos\movie.mp4 (500 MB -> NOT flagged)
    push_rec(50, 31, "Videos", true, 0);
    push_rec(51, 50, "movie.mp4", false, 500ULL * kMB);

    auto tree = hs::DiskTree::build(std::move(scan), hs::VolumeSpaceInfo{});
    HS_EXPECT(tree != nullptr, "CleanupAdvisor synthetic DiskTree built");
    if (!tree) return;

    const hs::CleanupReport report = hs::CleanupAdvisor::analyze(*tree);
    HS_EXPECT(report.items.size() == 4, "CleanupReport has exactly 4 items (nested node_modules deduplicated, movie.mp4 ignored)");
    if (report.items.size() == 4) {
        HS_EXPECT(report.items[0].allocated_size == 200ULL * kMB &&
                      report.items[0].category == hs::CleanupCategory::DevBuildCache &&
                      report.items[0].safety == hs::DeletionSafety::Safe &&
                      tree->get_full_path_str(report.items[0].node_id) == "C:\\Proj\\node_modules",
                  "Item 0 is outer C:\\Proj\\node_modules (200 MB, DevBuildCache)");
        HS_EXPECT(report.items[1].allocated_size == 150ULL * kMB &&
                      report.items[1].category == hs::CleanupCategory::LargeJunkFiles &&
                      report.items[1].safety == hs::DeletionSafety::Safe &&
                      report.items[1].file_count == 1u &&
                      tree->get_full_path_str(report.items[1].node_id) == "C:\\Users\\me\\Downloads\\ubuntu.iso",
                  "Item 1 is ubuntu.iso (150 MB, LargeJunkFiles)");
        HS_EXPECT(report.items[2].allocated_size == 80ULL * kMB &&
                      report.items[2].category == hs::CleanupCategory::AppAndGpuCache &&
                      report.items[2].safety == hs::DeletionSafety::Safe &&
                      tree->get_full_path_str(report.items[2].node_id) == "C:\\Users\\me\\AppData\\Local\\NVIDIA\\DXCache",
                  "Item 2 is NVIDIA DXCache (80 MB, AppAndGpuCache)");
        HS_EXPECT(report.items[3].allocated_size == 50ULL * kMB &&
                      report.items[3].category == hs::CleanupCategory::SystemTemp &&
                      report.items[3].safety == hs::DeletionSafety::Safe &&
                      tree->get_full_path_str(report.items[3].node_id) == "C:\\Windows\\Temp",
                  "Item 3 is C:\\Windows\\Temp (50 MB, SystemTemp)");
    }

    HS_EXPECT(report.category_bytes[static_cast<size_t>(hs::CleanupCategory::SystemTemp)] == 50ULL * kMB,
              "SystemTemp category_bytes == 50 MB");
    HS_EXPECT(report.category_bytes[static_cast<size_t>(hs::CleanupCategory::AppAndGpuCache)] == 80ULL * kMB,
              "AppAndGpuCache category_bytes == 80 MB");
    HS_EXPECT(report.category_bytes[static_cast<size_t>(hs::CleanupCategory::DevBuildCache)] == 200ULL * kMB,
              "DevBuildCache category_bytes == 200 MB");
    HS_EXPECT(report.category_bytes[static_cast<size_t>(hs::CleanupCategory::LargeJunkFiles)] == 150ULL * kMB,
              "LargeJunkFiles category_bytes == 150 MB");
    HS_EXPECT(report.total_reclaimable_bytes == 480ULL * kMB,
              "total_reclaimable_bytes == 480 MB");

    // 3. Additional rule coverage ($Recycle.Bin, DevBuildCache variants, LargeJunkFiles dmp/hardlink/dead)
    {
        hs::RawScanResult scan2;
        scan2.volume.volume_id = 0;
        scan2.volume.drive_letter = L'D';
        scan2.volume.root_path = "D:";
        scan2.volume.fs_name = "NTFS";
        scan2.volume.is_ntfs = true;
        scan2.root_frn = 5;
        scan2.success = true;

        auto push2 = [&](hs::u64 frn, hs::u64 parent_frn, std::string_view nm,
                         bool is_dir, hs::u64 bytes, hs::u8 flags = 0) {
            hs::RawRecord r{};
            r.frn = frn;
            r.parent_frn = parent_frn;
            r.file_size = bytes;
            r.allocated_size = (flags & hs::kRawFlagHardlinkDup) ? 0ULL : bytes;
            r.name_off = scan2.names.append(nm);
            r.name_len = static_cast<hs::u16>(nm.size());
            r.is_dir = is_dir ? 1 : 0;
            r.flags = flags;
            r.attrs = is_dir ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_ARCHIVE;
            scan2.records.push_back(r);
        };

        push2(5, 5, "D:", true, 0);
        // D:\$Recycle.Bin (SystemMeta dir, should emit with Caution!)
        push2(10, 5, "$Recycle.Bin", true, 0, hs::kRawFlagSystemMeta);
        push2(11, 10, "S-1-5-21", true, 0, hs::kRawFlagSystemMeta);
        push2(12, 11, "trashed.zip", false, 30ULL * kMB, hs::kRawFlagSystemMeta);

        // D:\MyGame\Intermediate with MyGame.uproject sibling
        push2(20, 5, "MyGame", true, 0);
        push2(21, 20, "MyGame.uproject", false, 1024);
        push2(22, 20, "Intermediate", true, 0);
        push2(23, 22, "obj.o", false, 40ULL * kMB);

        // D:\CppApp\build with CMakeCache.txt child
        push2(30, 5, "CppApp", true, 0);
        push2(31, 30, "build", true, 0);
        push2(32, 31, "CMakeCache.txt", false, 4096);
        push2(33, 31, "app.obj", false, 20ULL * kMB);

        // D:\RustApp\target\debug with Cargo.toml in RustApp
        push2(40, 5, "RustApp", true, 0);
        push2(41, 40, "Cargo.toml", false, 512);
        push2(42, 40, "target", true, 0);
        push2(43, 42, "debug", true, 0);
        push2(44, 43, "app.pdb", false, 25ULL * kMB);

        // D:\Logs\crash.dmp (120 MB) + hardlink dup (ignored)
        push2(50, 5, "Logs", true, 0);
        push2(51, 50, "crash.dmp", false, 120ULL * kMB);
        push2(51, 50, "crash_hl.dmp", false, 120ULL * kMB, hs::kRawFlagHardlinkDup);

        // D:\$Extend\$UsnJrnl (SystemMeta non-Recycle.Bin -> skipped)
        push2(60, 5, "$Extend", true, 0, hs::kRawFlagSystemMeta);
        push2(61, 60, "huge.log", false, 200ULL * kMB, hs::kRawFlagSystemMeta);

        auto tree2 = hs::DiskTree::build(std::move(scan2), hs::VolumeSpaceInfo{});
        HS_EXPECT(tree2 != nullptr, "Extra CleanupAdvisor DiskTree built");
        if (tree2) {
            const auto rep2 = hs::CleanupAdvisor::analyze(*tree2);
            HS_EXPECT(rep2.items.size() == 5, "Extra CleanupReport has 5 items ($Extend skipped, hardlink skipped)");
            bool found_recycle_caution = false;
            bool recycle_assess_caution = false;
            for (const auto& it : rep2.items) {
                if (tree2->name(it.node_id) == "$Recycle.Bin") {
                    found_recycle_caution = (it.category == hs::CleanupCategory::SystemTemp &&
                                             it.safety == hs::DeletionSafety::Caution);
                    recycle_assess_caution = (hs::assess_deletion_safety(
                        tree2->get_full_path_str(it.node_id),
                        tree2->node(it.node_id).flags) == hs::DeletionSafety::Caution);
                }
            }
            HS_EXPECT(found_recycle_caution, "$Recycle.Bin emitted as SystemTemp with Caution safety");
            HS_EXPECT(recycle_assess_caution,
                      "$Recycle.Bin emitted by CleanupAdvisor has assess_deletion_safety == Caution");
        }
    }
}

void test_duplicate_finder_three_stage() {
    std::printf("Running test_duplicate_finder_three_stage...\n");

    wchar_t tmp_base[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, tmp_base);
    const std::wstring root_w = std::wstring(tmp_base) + L"hs_dup_finder_test_" +
                                std::to_wstring(GetCurrentProcessId());
    const std::wstring dup_a_w = root_w + L"\\dup_a.bin";
    const std::wstring dup_b_w = root_w + L"\\dup_b.bin";
    const std::wstring tail_diff_w = root_w + L"\\head_same_tail_diff.bin";
    const std::wstring gap_diff_w = root_w + L"\\head_mid_tail_same_gap_diff.bin";
    const std::wstring small_w = root_w + L"\\small.bin";
    const std::wstring short_dup_a_w = root_w + L"\\short_dup_a.bin";
    const std::wstring short_dup_b_w = root_w + L"\\short_dup_b.bin";

    auto cleanup_tmp = [&]() {
        DeleteFileW(dup_a_w.c_str());
        DeleteFileW(dup_b_w.c_str());
        DeleteFileW(tail_diff_w.c_str());
        DeleteFileW(gap_diff_w.c_str());
        DeleteFileW(small_w.c_str());
        DeleteFileW(short_dup_a_w.c_str());
        DeleteFileW(short_dup_b_w.c_str());
        RemoveDirectoryW(root_w.c_str());
    };
    cleanup_tmp();

    HS_EXPECT(CreateDirectoryW(root_w.c_str(), nullptr) != 0, "Created temp duplicate test dir");

    constexpr size_t kFileBytes = 256u * 1024u;
    std::vector<hs::u8> base_buf(kFileBytes);
    for (size_t i = 0; i < kFileBytes; ++i) {
        base_buf[i] = static_cast<hs::u8>((i * 131u + (i >> 8) * 17u) & 0xFFu);
    }

    auto write_buf = [](const std::wstring& path, const std::vector<hs::u8>& data) -> bool {
        HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                               FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        DWORD written = 0;
        const BOOL ok = WriteFile(h, data.data(), static_cast<DWORD>(data.size()), &written, nullptr);
        CloseHandle(h);
        return ok != 0 && written == static_cast<DWORD>(data.size());
    };

    HS_EXPECT(write_buf(dup_a_w, base_buf), "Wrote dup_a.bin (256 KB)");
    HS_EXPECT(write_buf(dup_b_w, base_buf), "Wrote dup_b.bin (256 KB)");

    {
        auto tail_diff = base_buf;
        tail_diff.back() ^= 0xFFu;
        HS_EXPECT(write_buf(tail_diff_w, tail_diff), "Wrote head_same_tail_diff.bin (256 KB)");
    }

    {
        auto gap_diff = base_buf;
        gap_diff[80u * 1024u] ^= 0xFFu;
        HS_EXPECT(write_buf(gap_diff_w, gap_diff), "Wrote head_mid_tail_same_gap_diff.bin (256 KB)");
    }

    {
        std::vector<hs::u8> small_buf(16u * 1024u, 0x5Au);
        HS_EXPECT(write_buf(small_w, small_buf), "Wrote small.bin (16 KB)");
    }

    const std::string root_utf8 = hs::utf16_to_utf8(root_w);
    const hs::DiskScanResult res = hs::DiskScanner::scan(hs::DiskScanner::make_folder_target(root_utf8));
    HS_EXPECT(res.success && res.tree != nullptr, "Scanned duplicate test folder");
    if (!res.tree) {
        cleanup_tmp();
        return;
    }

    const auto candidates = hs::DuplicateFinder::collect_candidates(*res.tree, 100ULL * 1024ULL);
    HS_EXPECT(candidates.size() == 4u, "collect_candidates returns 4 files >= 100 KB (small.bin excluded)");

    const auto groups = hs::DuplicateFinder::find_duplicates(candidates, { 100ULL * 1024ULL, 2u });
    HS_EXPECT(groups.size() == 1u, "find_duplicates returns exactly 1 duplicate group");
    if (groups.size() == 1u) {
        const auto& g = groups[0];
        HS_EXPECT(g.node_ids.size() == 2u, "Duplicate group has 2 members");
        if (g.node_ids.size() == 2u) {
            const std::string_view n0 = res.tree->name(g.node_ids[0]);
            const std::string_view n1 = res.tree->name(g.node_ids[1]);
            const bool names_match =
                (n0 == "dup_a.bin" && n1 == "dup_b.bin") ||
                (n0 == "dup_b.bin" && n1 == "dup_a.bin");
            HS_EXPECT(names_match,
                      "Duplicate group contains only dup_a.bin and dup_b.bin (gap diff eliminated by Stage 3)");
        }
        HS_EXPECT(g.logical_size == 256ULL * 1024ULL && g.wasted_bytes > 0ULL,
                  "Duplicate group logical_size == 256 KB and wasted_bytes > 0");

        // Verify SHA-256 digest matches SelfUpdater::compute_file_sha256
        static constexpr char kHex[] = "0123456789abcdef";
        std::string hex;
        hex.reserve(64);
        for (hs::u8 b : g.sha256) {
            hex.push_back(kHex[b >> 4]);
            hex.push_back(kHex[b & 0x0Fu]);
        }
        HS_EXPECT(hex == hs::SelfUpdater::compute_file_sha256(dup_a_w),
                  "DuplicateGroup sha256 matches full-file BCrypt SHA-256");
    }

    // Progress callback check across all 3 stages
    {
        bool saw_s1 = false;
        bool saw_s2 = false;
        bool saw_s3 = false;
        const auto groups_cb = hs::DuplicateFinder::find_duplicates(
            candidates,
            { 100ULL * 1024ULL, 2u },
            [&](const hs::DuplicateProgress& p) {
                if (p.stage == 1u) saw_s1 = true;
                if (p.stage == 2u) saw_s2 = true;
                if (p.stage == 3u) saw_s3 = true;
            },
            nullptr);
        HS_EXPECT(groups_cb.size() == 1u && saw_s1 && saw_s2 && saw_s3,
                  "Progress callback emits stages 1, 2, and 3");
    }

    // Cancellation check
    {
        const std::atomic<bool> cancel_true{ true };
        const auto cancelled = hs::DuplicateFinder::find_duplicates(
            candidates, { 100ULL * 1024ULL, 2u }, nullptr, &cancel_true);
        HS_EXPECT(cancelled.empty(), "find_duplicates returns empty when cancel_flag is true");
    }

    // Direct Stage 2 promotion check for files <= 192 KB (no Stage 3 needed)
    {
        std::vector<hs::u8> short_buf(128u * 1024u, 0x3Cu);
        short_buf[64u * 1024u] = 0x7Eu;
        HS_EXPECT(write_buf(short_dup_a_w, short_buf), "Wrote short_dup_a.bin (128 KB)");
        HS_EXPECT(write_buf(short_dup_b_w, short_buf), "Wrote short_dup_b.bin (128 KB)");

        const auto res_short = hs::DiskScanner::scan(hs::DiskScanner::make_folder_target(root_utf8));
        HS_EXPECT(res_short.success && res_short.tree != nullptr, "Re-scanned folder with 128 KB duplicates");
        if (res_short.tree) {
            const auto cands_short = hs::DuplicateFinder::collect_candidates(*res_short.tree, 100ULL * 1024ULL);
            bool saw_s3_for_short = false;
            // Filter to only the 128 KB candidates so Stage 3 isn't triggered by 256 KB files
            std::vector<hs::DuplicateCandidate> only_short;
            for (const auto& c : cands_short) {
                if (c.logical_size == 128ULL * 1024ULL) only_short.push_back(c);
            }
            const auto groups_short = hs::DuplicateFinder::find_duplicates(
                only_short,
                { 100ULL * 1024ULL, 2u },
                [&](const hs::DuplicateProgress& p) {
                    if (p.stage == 3u) saw_s3_for_short = true;
                });
            HS_EXPECT(groups_short.size() == 1u && !saw_s3_for_short &&
                          groups_short[0].logical_size == 128ULL * 1024ULL,
                      "Files <= 192 KB promote directly from Stage 2 without Stage 3");
        }
    }

    cleanup_tmp();

    // Synthetic DiskTree filter test: excludes dirs, hardlinks, system_meta, virtual, dead, and allocated_size == 0
    {
        hs::RawScanResult raw;
        raw.volume.volume_id = 0;
        raw.volume.drive_letter = L'D';
        raw.volume.root_path = "D:";
        raw.volume.fs_name = "NTFS";
        raw.volume.is_ntfs = true;
        raw.root_frn = 1;
        raw.success = true;

        auto push_rec = [&](hs::u64 frn, hs::u64 parent_frn, std::string_view nm,
                            bool is_dir, hs::u64 logical, hs::u64 alloc, hs::u8 flags = 0) {
            hs::RawRecord r{};
            r.frn = frn;
            r.parent_frn = parent_frn;
            r.name_off = raw.names.append(nm);
            r.name_len = static_cast<hs::u16>(nm.size());
            r.is_dir = is_dir ? 1 : 0;
            r.file_size = logical;
            r.allocated_size = alloc;
            r.flags = flags;
            raw.records.push_back(r);
        };

        const hs::u64 kSz = 200ULL * 1024ULL;
        push_rec(1, 1, "D:", true, 0, 0);
        push_rec(2, 1, "keep_a.bin", false, kSz, kSz);
        push_rec(3, 1, "keep_b.bin", false, kSz, kSz);
        push_rec(4, 1, "hardlink.bin", false, kSz, kSz, hs::kRawFlagHardlinkDup);
        push_rec(5, 1, "$SysMeta.bin", false, kSz, kSz, hs::kRawFlagSystemMeta);
        push_rec(6, 1, "cloud_placeholder.bin", false, kSz, 0);
        push_rec(7, 1, "to_delete.bin", false, kSz, kSz);

        auto tree = hs::DiskTree::build(std::move(raw), hs::VolumeSpaceInfo{});
        HS_EXPECT(tree != nullptr, "Synthetic duplicate filter DiskTree built");
        if (tree) {
            tree->append_virtual_node("virtual.bin", kSz);
            for (hs::u32 i = 0; i < tree->node_count(); ++i) {
                if (tree->name(i) == "to_delete.bin") {
                    tree->mark_deleted(i);
                    break;
                }
            }
            const auto filtered = hs::DuplicateFinder::collect_candidates(*tree, 100ULL * 1024ULL);
            HS_EXPECT(filtered.size() == 2u,
                      "collect_candidates excludes dirs, hardlinks, system_meta, virtual, dead, and 0-alloc placeholders");
        }
    }
}

void test_treemap_layout_invariants() {
    std::printf("Running test_treemap_layout_invariants...\n");

    auto make_base_scan = []() {
        hs::RawScanResult scan;
        scan.volume.volume_id = 0;
        scan.volume.drive_letter = L'D';
        scan.volume.root_path = "D:";
        scan.volume.fs_name = "NTFS";
        scan.volume.is_ntfs = true;
        scan.root_frn = 5;
        scan.success = true;
        return scan;
    };

    auto push_rec = [](hs::RawScanResult& scan, hs::u64 frn, hs::u64 parent_frn,
                       std::string_view nm, bool is_dir, hs::u64 logical, hs::u64 alloc) {
        hs::RawRecord r{};
        r.frn = frn;
        r.parent_frn = parent_frn;
        r.file_size = logical;
        r.allocated_size = alloc;
        r.name_off = scan.names.append(nm);
        r.name_len = static_cast<hs::u16>(nm.size());
        r.is_dir = is_dir ? 1 : 0;
        r.attrs = is_dir ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_ARCHIVE;
        scan.records.push_back(r);
    };

    auto verify_layout_invariants = [](const std::vector<hs::TreemapRect>& rects,
                                       float w, float h, const char* label) {
        bool all_finite_bounds = true;
        for (const auto& r : rects) {
            if (!std::isfinite(r.x0) || !std::isfinite(r.y0) ||
                !std::isfinite(r.x1) || !std::isfinite(r.y1) ||
                r.x0 < 0.0f || r.y0 < 0.0f ||
                r.x0 >= r.x1 || r.y0 >= r.y1 ||
                r.x1 > w || r.y1 > h) {
                all_finite_bounds = false;
                break;
            }
        }
        HS_EXPECT(all_finite_bounds, label);

        std::vector<size_t> leaves;
        leaves.reserve(rects.size());
        for (size_t i = 0; i < rects.size(); ++i) {
            const bool is_leaf = (i + 1 == rects.size()) || (rects[i + 1].depth <= rects[i].depth);
            if (is_leaf) {
                leaves.push_back(i);
            }
        }

        bool no_leaf_overlap = true;
        for (size_t i = 0; i < leaves.size() && no_leaf_overlap; ++i) {
            const auto& a = rects[leaves[i]];
            for (size_t j = i + 1; j < leaves.size(); ++j) {
                const auto& b = rects[leaves[j]];
                const float ox = std::min(a.x1, b.x1) - std::max(a.x0, b.x0);
                const float oy = std::min(a.y1, b.y1) - std::max(a.y0, b.y0);
                if (ox > 1e-3f && oy > 1e-3f) {
                    no_leaf_overlap = false;
                    break;
                }
            }
        }
        HS_EXPECT(no_leaf_overlap, "No two treemap leaf rects overlap");

        bool containers_enclose_descendants = true;
        for (size_t i = 0; i < rects.size() && containers_enclose_descendants; ++i) {
            const auto& parent = rects[i];
            const bool is_leaf = (i + 1 == rects.size()) || (rects[i + 1].depth <= parent.depth);
            if (is_leaf) continue;
            for (size_t j = i + 1; j < rects.size() && rects[j].depth > parent.depth; ++j) {
                const auto& child = rects[j];
                if (child.x0 < parent.x0 - 1e-4f || child.y0 < parent.y0 - 1e-4f ||
                    child.x1 > parent.x1 + 1e-4f || child.y1 > parent.y1 + 1e-4f) {
                    containers_enclose_descendants = false;
                    break;
                }
            }
        }
        HS_EXPECT(containers_enclose_descendants, "Treemap containers strictly enclose deeper descendants");
    };

    // 1. Normal multi-level DiskTree on 800 x 300
    {
        hs::RawScanResult scan = make_base_scan();
        push_rec(scan, 5, 5, "D:", true, 0, 0);
        push_rec(scan, 10, 5, "Videos", true, 0, 0);
        push_rec(scan, 11, 5, "Archive", true, 0, 0);
        push_rec(scan, 12, 11, "Nested", true, 0, 0);
        push_rec(scan, 13, 5, "EmptyDir", true, 0, 0);
        push_rec(scan, 100, 10, "huge.mkv", false, 50000000ULL, 50000000ULL);
        push_rec(scan, 101, 10, "clip.mp4", false, 15000000ULL, 15000000ULL);
        push_rec(scan, 102, 11, "backup.7z", false, 20000000ULL, 20000000ULL);
        push_rec(scan, 103, 12, "small.txt", false, 5000000ULL, 5000000ULL);
        push_rec(scan, 104, 5, "app.exe", false, 10000000ULL, 10000000ULL);

        hs::VolumeSpaceInfo space{};
        space.total_bytes = 200000000ULL;
        space.used_bytes = 100000000ULL;
        space.free_bytes = 100000000ULL;
        auto tree = hs::DiskTree::build(std::move(scan), space);
        HS_EXPECT(tree != nullptr, "Treemap normal DiskTree built");
        if (tree) {
            std::vector<hs::TreemapRect> rects;
            hs::compute_squarified_treemap(*tree, tree->root_id(), 800.0f, 300.0f, rects);
            HS_EXPECT(!rects.empty(), "Normal multi-level treemap produces non-empty rects");
            verify_layout_invariants(rects, 800.0f, 300.0f,
                                     "All normal treemap rects finite and within 800x300");

            hs::u32 huge_id = hs::kInvalidId;
            hs::u32 small_id = hs::kInvalidId;
            hs::u32 empty_dir_id = hs::kInvalidId;
            for (hs::u32 id = 0; id < tree->node_count(); ++id) {
                if (tree->name(id) == "huge.mkv") huge_id = id;
                else if (tree->name(id) == "small.txt") small_id = id;
                else if (tree->name(id) == "EmptyDir") empty_dir_id = id;
            }
            HS_EXPECT(huge_id != hs::kInvalidId && small_id != hs::kInvalidId && empty_dir_id != hs::kInvalidId,
                      "Found test file and empty dir node IDs");

            float huge_area = -1.0f;
            float small_area = -1.0f;
            for (const auto& r : rects) {
                if (!r.is_grouped && r.node_id == huge_id) {
                    huge_area = (r.x1 - r.x0) * (r.y1 - r.y0);
                } else if (!r.is_grouped && r.node_id == small_id) {
                    small_area = (r.x1 - r.x0) * (r.y1 - r.y0);
                }
            }
            HS_EXPECT(huge_area > 0.0f && small_area > 0.0f && huge_area > small_area,
                      "Largest file rect has strictly larger area than smallest file rect");

            // Edge case: width = 0, height = 300 -> empty
            std::vector<hs::TreemapRect> zero_w_rects;
            hs::compute_squarified_treemap(*tree, tree->root_id(), 0.0f, 300.0f, zero_w_rects);
            HS_EXPECT(zero_w_rects.empty(), "width == 0 produces empty treemap rects");

            // Edge case: empty directory (0 bytes) -> empty
            std::vector<hs::TreemapRect> empty_dir_rects;
            hs::compute_squarified_treemap(*tree, empty_dir_id, 800.0f, 300.0f, empty_dir_rects);
            HS_EXPECT(empty_dir_rects.empty(), "Empty directory (0 bytes) produces empty treemap rects");
        }
    }

    // 2. Extreme skew (1 file of 10 GB + 200 tiny files of 4 KB on 800 x 300)
    {
        hs::RawScanResult scan = make_base_scan();
        push_rec(scan, 5, 5, "D:", true, 0, 0);
        constexpr hs::u64 kTenGb = 10ULL * 1024ULL * 1024ULL * 1024ULL;
        push_rec(scan, 10, 5, "giant.iso", false, kTenGb, kTenGb);
        for (int i = 0; i < 200; ++i) {
            char name_buf[32];
            std::snprintf(name_buf, sizeof(name_buf), "tiny_%03d.dat", i);
            push_rec(scan, static_cast<hs::u64>(100 + i), 5, name_buf, false, 4096ULL, 4096ULL);
        }

        hs::VolumeSpaceInfo space{};
        auto tree = hs::DiskTree::build(std::move(scan), space);
        HS_EXPECT(tree != nullptr, "Treemap extreme skew DiskTree built");
        if (tree) {
            std::vector<hs::TreemapRect> rects;
            hs::compute_squarified_treemap(*tree, tree->root_id(), 800.0f, 300.0f, rects);
            const bool has_grouped = std::any_of(rects.begin(), rects.end(),
                                                 [](const hs::TreemapRect& r) { return r.is_grouped; });
            HS_EXPECT(has_grouped, "Extreme skew coalesces tiny tail into grouped tile");
            HS_EXPECT(!rects.empty() && rects.size() < 40u,
                      "Extreme skew rects count stays < 40");
            verify_layout_invariants(rects, 800.0f, 300.0f,
                                     "Extreme skew rects finite and within 800x300");
        }
    }

    // 3. Resident-only directory (5 files with allocated_size == 0 and logical_size = 500..2500)
    {
        hs::RawScanResult scan = make_base_scan();
        push_rec(scan, 5, 5, "D:", true, 0, 0);
        for (int i = 0; i < 5; ++i) {
            char name_buf[32];
            std::snprintf(name_buf, sizeof(name_buf), "res_%d.txt", i);
            const hs::u64 lsz = static_cast<hs::u64>((i + 1) * 500);
            push_rec(scan, static_cast<hs::u64>(50 + i), 5, name_buf, false, lsz, 0ULL);
        }

        hs::VolumeSpaceInfo space{};
        auto tree = hs::DiskTree::build(std::move(scan), space);
        HS_EXPECT(tree != nullptr, "Treemap resident-only DiskTree built");
        if (tree) {
            std::vector<hs::TreemapRect> rects;
            hs::compute_squarified_treemap(*tree, tree->root_id(), 800.0f, 300.0f, rects);
            HS_EXPECT(!rects.empty(),
                      "Resident-only directory falls back to logical_size and produces rects");
            verify_layout_invariants(rects, 800.0f, 300.0f,
                                     "Resident-only rects finite and within 800x300");

            // Invalid root_node_id produces empty rects
            std::vector<hs::TreemapRect> invalid_rects;
            hs::compute_squarified_treemap(*tree, hs::kInvalidId, 800.0f, 300.0f, invalid_rects);
            HS_EXPECT(invalid_rects.empty(), "Invalid root_node_id produces empty treemap rects");
        }
    }

    // 4. Deep nesting subdivision (default max_depth=24 reaches depth 6 file) + explicit max_depth=4 cap
    {
        hs::RawScanResult scan = make_base_scan();
        push_rec(scan, 5, 5, "D:", true, 0, 0);
        hs::u64 parent = 5;
        for (int d = 0; d < 6; ++d) {
            char dname[16];
            std::snprintf(dname, sizeof(dname), "L%d", d);
            const hs::u64 dir_frn = static_cast<hs::u64>(20 + d);
            push_rec(scan, dir_frn, parent, dname, true, 0, 0);
            parent = dir_frn;
        }
        push_rec(scan, 99, parent, "deep.mp4", false, 10485760ULL, 10485760ULL);

        hs::VolumeSpaceInfo space{};
        auto tree = hs::DiskTree::build(std::move(scan), space);
        HS_EXPECT(tree != nullptr, "Treemap deep-nesting DiskTree built");
        if (tree) {
            // Default options subdivide deep paths (like C:\Users\name\AppData\Local\Temp\...) down to files!
            std::vector<hs::TreemapRect> deep_rects;
            hs::compute_squarified_treemap(*tree, tree->root_id(), 800.0f, 300.0f, deep_rects);
            bool found_deep_file = false;
            for (const auto& r : deep_rects) {
                if (!r.is_dir && !r.is_grouped && tree->name(r.node_id) == "deep.mp4") {
                    found_deep_file = (r.color_idx == hs::DiskTree::classify_ext_color("mp4"));
                }
            }
            HS_EXPECT(found_deep_file,
                      "Default TreemapOptions subdivides 6+ deep folders down to individual colored files");
            verify_layout_invariants(deep_rects, 800.0f, 300.0f,
                                     "Deep-nesting default rects finite and within 800x300");

            // Explicit max_depth=4 strictly bounds depth < 4 and collapsed dir inherits dominant file color (not gray!)
            hs::TreemapOptions capped{};
            capped.max_depth = 4;
            std::vector<hs::TreemapRect> rects;
            hs::compute_squarified_treemap(*tree, tree->root_id(), 800.0f, 300.0f, rects, capped);
            HS_EXPECT(!rects.empty(), "Capped deep-nesting tree produces bounded treemap rects");
            bool depth_ok = true;
            for (const auto& r : rects) {
                if (r.depth >= 4u) {
                    depth_ok = false;
                    break;
                }
            }
            HS_EXPECT(depth_ok, "Explicit max_depth=4 bounds treemap depth strictly < 4");
            HS_EXPECT(rects.back().color_idx == hs::DiskTree::classify_ext_color("mp4"),
                      "Un-subdivided directory inherits dominant child's vivid color instead of flat gray");
            verify_layout_invariants(rects, 800.0f, 300.0f,
                                     "Capped deep-nesting rects finite and within 800x300");
        }
    }
}

void test_extend_system_meta_propagation_and_recycle_bin() {
    std::printf("Running test_extend_system_meta_propagation_and_recycle_bin...\n");

    constexpr hs::u64 kMB = 1024ULL * 1024ULL;
    hs::RawScanResult scan;
    scan.volume.volume_id = 0;
    scan.volume.drive_letter = L'C';
    scan.volume.root_path = "C:";
    scan.volume.fs_name = "NTFS";
    scan.volume.is_ntfs = true;
    scan.root_frn = 5;
    scan.success = true;

    auto push_rec = [&](hs::u64 frn, hs::u64 parent_frn, std::string_view nm,
                        bool is_dir, hs::u64 bytes, hs::u8 flags = 0) {
        hs::RawRecord r{};
        r.frn = frn;
        r.parent_frn = parent_frn;
        r.file_size = bytes;
        r.allocated_size = bytes;
        r.name_off = scan.names.append(nm);
        r.name_len = static_cast<hs::u16>(nm.size());
        r.is_dir = is_dir ? 1 : 0;
        r.flags = flags;
        r.attrs = is_dir ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_ARCHIVE;
        scan.records.push_back(r);
    };

    push_rec(5, 5, "C:", true, 0);
    // ONLY $Extend has kRawFlagSystemMeta; $UsnJrnl & nested $RmMetadata/$TxfLog have flags = 0
    push_rec(11, 5, "$Extend", true, 0, hs::kRawFlagSystemMeta);
    push_rec(12, 11, "$UsnJrnl", false, 32ULL * kMB, 0);
    push_rec(13, 11, "$RmMetadata", true, 0, 0);
    push_rec(14, 13, "$TxfLog", false, 16ULL * kMB, 0);

    // $Recycle.Bin without kRawFlagSystemMeta (matching Raw $MFT and DirScanner behavior)
    push_rec(20, 5, "$Recycle.Bin", true, 0, 0);
    push_rec(21, 20, "S-1-5-21-1000", true, 0, 0);
    push_rec(22, 21, "$R1234.bin", false, 40ULL * kMB, 0);
    push_rec(23, 21, "$I1234.bin", false, 4096ULL, 0);

    // Normal user file
    push_rec(30, 5, "user_data.bin", false, 32ULL * kMB, 0);

    auto tree = hs::DiskTree::build(std::move(scan), hs::VolumeSpaceInfo{});
    HS_EXPECT(tree != nullptr, "$Extend + $Recycle.Bin synthetic DiskTree built");
    if (!tree) return;

    hs::u32 extend_id = hs::kInvalidId;
    hs::u32 usn_id = hs::kInvalidId;
    hs::u32 rm_id = hs::kInvalidId;
    hs::u32 txf_id = hs::kInvalidId;
    hs::u32 recycle_id = hs::kInvalidId;
    hs::u32 rfile_id = hs::kInvalidId;
    hs::u32 ifile_id = hs::kInvalidId;

    for (hs::u32 i = 0; i < tree->node_count(); ++i) {
        const std::string_view nm = tree->name(i);
        if (nm == "$Extend") extend_id = i;
        else if (nm == "$UsnJrnl") usn_id = i;
        else if (nm == "$RmMetadata") rm_id = i;
        else if (nm == "$TxfLog") txf_id = i;
        else if (nm == "$Recycle.Bin") recycle_id = i;
        else if (nm == "$R1234.bin") rfile_id = i;
        else if (nm == "$I1234.bin") ifile_id = i;
    }

    HS_EXPECT(extend_id != hs::kInvalidId && usn_id != hs::kInvalidId &&
                  rm_id != hs::kInvalidId && txf_id != hs::kInvalidId,
              "Found all $Extend subtree nodes");

    if (usn_id != hs::kInvalidId && txf_id != hs::kInvalidId) {
        HS_EXPECT(tree->node(usn_id).is_system_meta(),
                  "$UsnJrnl inherits kDiskNodeSystemMeta from parent $Extend");
        HS_EXPECT(tree->node(rm_id).is_system_meta() && tree->node(txf_id).is_system_meta(),
                  "Multi-level $Extend descendants inherit kDiskNodeSystemMeta");

        HS_EXPECT(hs::assess_deletion_safety("C:\\$Extend\\$UsnJrnl", tree->node(usn_id).flags) ==
                      hs::DeletionSafety::ReadOnlyBlocked,
                  "assess_deletion_safety returns ReadOnlyBlocked for C:\\$Extend\\$UsnJrnl");

        const hs::DeletionDelta blocked_delta = tree->mark_deleted(usn_id);
        HS_EXPECT(blocked_delta.allocated_freed == 0 && blocked_delta.files_removed == 0 &&
                      tree->is_alive(usn_id),
                  "DiskTree::mark_deleted refuses $UsnJrnl with inherited kDiskNodeSystemMeta");

        const auto dup_cands = hs::DuplicateFinder::collect_candidates(*tree, 1024ULL);
        bool any_extend_cand = false;
        for (const auto& c : dup_cands) {
            if (c.node_id == usn_id || c.node_id == txf_id) {
                any_extend_cand = true;
            }
        }
        HS_EXPECT(!any_extend_cand,
                  "DuplicateFinder::collect_candidates excludes inherited $Extend metadata files");
    }

    HS_EXPECT(recycle_id != hs::kInvalidId && rfile_id != hs::kInvalidId && ifile_id != hs::kInvalidId,
              "Found all $Recycle.Bin nodes");
    if (recycle_id != hs::kInvalidId) {
        HS_EXPECT(!tree->node(recycle_id).is_system_meta(),
                  "$Recycle.Bin without kRawFlagSystemMeta is not marked system_meta");
        HS_EXPECT(hs::assess_deletion_safety(tree->get_full_path_str(recycle_id),
                                             tree->node(recycle_id).flags) == hs::DeletionSafety::Caution,
                  "$Recycle.Bin has DeletionSafety::Caution");

        const hs::CleanupReport rep = hs::CleanupAdvisor::analyze(*tree);
        bool emitted_caution = false;
        for (const auto& item : rep.items) {
            if (item.node_id == recycle_id) {
                emitted_caution = (item.category == hs::CleanupCategory::SystemTemp &&
                                   item.safety == hs::DeletionSafety::Caution);
            }
        }
        HS_EXPECT(emitted_caution, "CleanupAdvisor::analyze emits non-system-meta $Recycle.Bin as Caution");

        const hs::DeletionDelta d1 = tree->mark_deleted(rfile_id);
        const hs::DeletionDelta d2 = tree->mark_deleted(ifile_id);
        HS_EXPECT(d1.allocated_freed == 40ULL * kMB && d2.allocated_freed == 4096ULL &&
                      tree->node(recycle_id).allocated_size == 0ULL,
                  "Deducting emptied $R/$I files inside $Recycle.Bin reduces $Recycle.Bin size to 0");
    }
}

void test_single_instance_relaunch_handoff() {
    std::printf("Running test_single_instance_relaunch_handoff...\n");

    // 1. Startup flag parsing
    {
        const auto a = hs::parse_startup_args(L"--relaunch --force-rebuild --open-analyzer --wait-pid 4242");
        HS_EXPECT(a.is_relaunch(), "relaunch flags set is_relaunch()");
        HS_EXPECT(a.force_rebuild && a.open_analyzer && !a.start_minimized && a.wait_pid == 4242u,
                  "parse_startup_args extracts force_rebuild, open_analyzer, and wait_pid");

        const auto b = hs::parse_startup_args(L"--startup");
        HS_EXPECT(b.start_minimized && !b.is_relaunch() && !b.open_analyzer && b.wait_pid == 0u,
                  "parse_startup_args handles --startup without relaunch");

        const auto c = hs::parse_startup_args(L"--updated-cleanup");
        HS_EXPECT(c.updated_cleanup && c.is_relaunch(),
                  "--updated-cleanup enables relaunch handoff");
    }

    // 2. Real Win32 Mutex handoff across threads (simulates old instance exiting while elevated instance starts)
    const std::wstring mutex_name = L"Local\\HyperSearchTestSingleInst_" +
                                    std::to_wstring(GetCurrentProcessId());
    hs::SingleInstanceGuard old_guard;
    HS_EXPECT(old_guard.acquire(mutex_name.c_str(), false, 0, 0),
              "Initial instance acquires single-instance mutex");

    // Normal duplicate launch (non-relaunch) must fail immediately while old instance holds mutex
    bool dup_acquired = true;
    std::thread t_dup([&]() {
        hs::SingleInstanceGuard dup_guard;
        dup_acquired = dup_guard.acquire(mutex_name.c_str(), false, 0, 0);
    });
    t_dup.join();
    HS_EXPECT(!dup_acquired, "Non-relaunch duplicate instance does not acquire held mutex");

    // Relaunching elevated instance waits cleanly for old_guard.release() and acquires ownership
    std::atomic<bool> relaunch_acquired{ false };
    std::atomic<bool> waiter_started{ false };
    std::thread t_relaunch([&]() {
        waiter_started.store(true, std::memory_order_release);
        hs::SingleInstanceGuard new_guard;
        const bool ok = new_guard.acquire(mutex_name.c_str(), true, 0, 5000);
        relaunch_acquired.store(ok, std::memory_order_release);
        new_guard.release();
    });
    while (!waiter_started.load(std::memory_order_acquire)) {
        Sleep(1);
    }
    Sleep(80);
    old_guard.release();
    t_relaunch.join();
    HS_EXPECT(relaunch_acquired.load(),
              "Relaunching instance waits for old instance release and cleanly acquires mutex");

    // 3. FsMonitor::stop() stress test on idle directory (must never deadlock!)
    {
        wchar_t tmp_base[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, tmp_base);
        const std::wstring mon_dir = std::wstring(tmp_base) + L"hs_fsmon_stop_test_" +
                                     std::to_wstring(GetCurrentProcessId());
        CreateDirectoryW(mon_dir.c_str(), nullptr);

        hs::VolumeInfo vol{};
        vol.volume_id = 0;
        vol.drive_letter = 0;
        vol.root_path = hs::utf16_to_utf8(mon_dir);
        vol.fs_name = "FOLDER";
        vol.is_ntfs = false;

        std::vector<hs::VolumeInfo> vols = { vol };
        hs::FsMonitor mon;
        bool all_fast = true;
        for (int iter = 0; iter < 6; ++iter) {
            mon.start(vols, [](const std::vector<hs::FsChangeEvent>&, hs::u8, hs::i64) {});
            if (iter % 2 == 1) Sleep(15); // test both immediate-stop race and active ReadDirectoryChangesW stop
            const auto t0 = GetTickCount64();
            mon.stop();
            if (GetTickCount64() - t0 > 2000ULL) {
                all_fast = false;
                break;
            }
        }
        RemoveDirectoryW(mon_dir.c_str());
        HS_EXPECT(all_fast && !mon.is_running(),
                  "FsMonitor::stop() exits promptly on idle directory without hanging");
    }
}

} // namespace

int main() {
    SetConsoleOutputCP(CP_UTF8);
    test_simd_parity();
    test_block_arena_and_bloom_simd();
    test_pinyin();
    test_ntfs_mft_parser();
    test_mft_allocated_and_hardlinks();
    test_regex_engine();
    test_database_query_and_persistence();
    test_updater_json_and_semver();
    test_disk_tree_aggregation_and_deduction();
    test_disk_scanner_folder_and_placeholder();
    test_cleanup_advisor_and_safety();
    test_duplicate_finder_three_stage();
    test_treemap_layout_invariants();
    test_extend_system_meta_propagation_and_recycle_bin();
    test_single_instance_relaunch_handoff();

    std::printf("\n========================================\n");
    std::printf("Unit Tests Completed: %d passed, %d failed\n", g_passed, g_failed);
    std::printf("========================================\n");
    return g_failed == 0 ? 0 : 1;
}

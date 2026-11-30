#include "core/simd_search.h"
#include "core/thread_pool.h"
#include "core/utf8.h"
#include "index/db_persistence.h"
#include "index/file_database.h"
#include "ntfs/dir_scanner.h"
#include "ntfs/mft_raw_reader.h"
#include "query/query_engine.h"

#include <windows.h>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <string>
#include <vector>

using Clock = std::chrono::steady_clock;

static double ms_since(Clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
}

int main(int argc, char** argv) {
    SetConsoleOutputCP(CP_UTF8);

    hs::u32 num_files = 1000000;
    bool scan_live = false;
    std::string live_root;

    for (int i = 1; i < argc; ++i) {
        std::string_view a(argv[i]);
        if (a == "--files" && i + 1 < argc) {
            num_files = static_cast<hs::u32>(std::strtoul(argv[++i], nullptr, 10));
        } else if (a == "--live" && i + 1 < argc) {
            scan_live = true;
            live_root = argv[++i];
        }
    }

    std::printf("=============================================================\n");
    std::printf(" HyperSearch v%s Performance Benchmark\n", HS_VERSION_STR);
    std::printf(" CPU AVX2: %s | SSE4.2: %s | Worker Threads: %u\n",
                hs::cpu_features().has_avx2 ? "YES" : "NO",
                hs::cpu_features().has_sse42 ? "YES" : "NO",
                hs::ThreadPool::global().thread_count());
    std::printf("=============================================================\n\n");

    hs::FileDatabase db;

    // 1. Build 1,000,000-file synthetic index (100k dirs + 900k files = 1M objects)
    const hs::u32 num_dirs = num_files / 10;
    const hs::u32 files_part = num_files - num_dirs;
    auto t0 = Clock::now();
    db.build_synthetic(num_dirs, files_part);
    const double build_ms = ms_since(t0);
    const size_t est_ram = db.estimated_memory_bytes();
    const hs::u64 proc_ram = hs::get_process_memory_bytes();

    std::printf("[1] Synthetic 1M Index Build (%u dirs + %u files = %u objects)\n",
                db.live_dir_count(), db.live_file_count(), db.total_live_count());
    std::printf("    Build + Pre-Sort + FastSort : %7.2f ms\n", build_ms);
    std::printf("    SoA Estimated Memory        : %7.2f MB (%.1f bytes/entry)\n",
                est_ram / 1048576.0, static_cast<double>(est_ram) / db.total_live_count());
    std::printf("    Process Private Bytes       : %7.2f MB\n\n", proc_ram / 1048576.0);

    // 2. Binary Persistence (.db Front-Coding) Save & Load
    wchar_t tmp[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, tmp);
    const std::wstring db_path = std::wstring(tmp) + L"hs_bench_1m.db";

    t0 = Clock::now();
    const bool saved = hs::DbPersistence::save(db, db_path);
    const double save_ms = ms_since(t0);

    WIN32_FILE_ATTRIBUTE_DATA fad{};
    GetFileAttributesExW(db_path.c_str(), GetFileExInfoStandard, &fad);
    const hs::u64 db_bytes = (static_cast<hs::u64>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;

    hs::FileDatabase db_loaded;
    t0 = Clock::now();
    const bool loaded = hs::DbPersistence::load(db_loaded, db_path);
    const double load_ms = ms_since(t0);
    DeleteFileW(db_path.c_str());

    std::printf("[2] Binary Snapshot Persistence (Front-Coding + mmap load)\n");
    std::printf("    Save (.db) : %7.2f ms | Disk Size: %.2f MB (%s)\n",
                save_ms, db_bytes / 1048576.0, saved ? "OK" : "FAIL");
    std::printf("    Load (.db) : %7.2f ms | Entries: %u (%s)\n\n",
                load_ms, db_loaded.total_live_count(), loaded ? "OK" : "FAIL");

    // 3. Query Latency Suite on 1,000,000 entries
    hs::QueryEngine qe(db);
    hs::SearchOptions opts{};
    hs::SortSpec sort_name{ hs::SortColumn::Name, true };

    struct BenchQuery { const char* label; const char* query; bool pinyin; };
    const BenchQuery queries[] = {
        { "Rare substring (AVX2 Arena)",    "vulkan_renderer",             false },
        { "Common substring (AVX2 Arena)",  "shader_manager",              false },
        { "Broad substring (40K+ hits)",    "vulkan",                      false },
        { "Multi-term AND + NOT",           "vulkan manager !test",        false },
        { "Extension + Substring",          "ext:cpp;h vulkan",            false },
        { "Path-scoped (L1 Dir Bitset)",    "d:\\engine_0\\ ext:cpp;h",    false },
        { "Size filter (> 100 MB)",         "size:>100mb",                 false },
        { "Wildcard (*.hlsl)",              "vulkan_*.hlsl",               false },
        { "Regex (AVX2 prefilter + NFA)",   "regex:^mft_parser_.*\\.cpp$", false },
        { "Chinese Pinyin initials",        "wjgl",                        true  },
        { "Folder only",                    "folder:render",               false },
        { "OR expression",                  "vulkan_renderer | wjgl",      true  },
    };

    std::printf("[3] Query Latency across %u Objects (cold per query, cache invalidated)\n",
                db.total_live_count());
    std::printf("    %-34s | %10s | %9s | %s\n", "Query Pattern", "Matches", "Latency", "Engine Path");
    std::printf("    -----------------------------------+------------+-----------+----------------\n");

    for (const auto& bq : queries) {
        qe.invalidate_cache();
        opts.use_pinyin = bq.pinyin;
        // Run 3 iterations and take median
        double times[3];
        size_t hits = 0;
        const char* path_tag = "";
        for (int r = 0; r < 3; ++r) {
            qe.invalidate_cache();
            auto res = qe.execute(bq.query, opts, sort_name);
            times[r] = res.elapsed_ms;
            hits = res.entries.size();
            path_tag = res.used_narrowing ? "Narrowing"
                     : (res.used_arena_avx2 ? "AVX2 Arena" : "Parallel SoA");
        }
        std::sort(times, times + 3);
        std::printf("    %-34s | %10zu | %6.2f ms | %s\n", bq.label, hits, times[1], path_tag);
    }

    // 4. Incremental Narrowing Benchmark (typing v -> vu -> vul -> vulk -> vulkan)
    std::printf("\n[4] As-You-Type Incremental Narrowing Cache\n");
    qe.invalidate_cache();
    opts.use_pinyin = false;
    const char* steps[] = { "vu", "vul", "vulk", "vulka", "vulkan", "vulkan_p", "vulkan_pa", "vulkan_par" };
    for (const char* s : steps) {
        auto res = qe.execute(s, opts, sort_name);
        std::printf("    Query \"%-12s\" -> %7zu matches in %6.3f ms (%s)\n",
                    s, res.entries.size(), res.elapsed_ms,
                    res.used_narrowing ? "NARROWING HIT" : "FULL SCAN");
    }

    // 5. Fast Sort Switching on 1M results
    std::printf("\n[5] Fast Sort Switching (Unfiltered 1M Objects)\n");
    for (auto col : { hs::SortColumn::Name, hs::SortColumn::Size, hs::SortColumn::DateModified }) {
        qe.invalidate_cache();
        const auto res = qe.execute("", opts, hs::SortSpec{ col, col == hs::SortColumn::Name });
        const char* cname = (col == hs::SortColumn::Name) ? "Name ASC"
                          : (col == hs::SortColumn::Size) ? "Size DESC" : "DateModified DESC";
        std::printf("    %-20s -> %7zu entries emitted in %6.2f ms\n",
                    cname, res.entries.size(), res.elapsed_ms);
    }

    // 6. Optional live filesystem scan benchmark
    if (scan_live && !live_root.empty()) {
        std::printf("\n[6] Live Local Scan Benchmark (%s)\n", live_root.c_str());
        hs::VolumeInfo v{};
        v.volume_id = 0;
        v.drive_letter = static_cast<wchar_t>(live_root[0]);
        v.root_path = live_root;
        v.fs_name = "FOLDER";

        hs::RawScanResult sc = hs::DirScanner::scan_root(v);
        std::printf("    DirScanner scanned %zu entries in %.2f ms (%.0f entries/sec)\n",
                    sc.records.size(), sc.elapsed_ms,
                    sc.elapsed_ms > 0 ? (sc.records.size() * 1000.0 / sc.elapsed_ms) : 0.0);
    }

    return 0;
}

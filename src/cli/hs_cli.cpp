#include "core/settings.h"
#include "core/simd_search.h"
#include "core/utf8.h"
#include "index/db_persistence.h"
#include "index/file_database.h"
#include "ntfs/dir_scanner.h"
#include "ntfs/mft_raw_reader.h"
#include "ntfs/usn_enum_reader.h"
#include "ntfs/usn_monitor.h"
#include "query/query_engine.h"
#include "updater/updater.h"

#include <windows.h>
#include <cstdio>
#include <iostream>
#include <string>
#include <vector>

int main(int argc, char** argv) {
    SetConsoleOutputCP(CP_UTF8);

    size_t limit = 50;
    bool force_rebuild = false;
    bool check_update = false;
    hs::SearchOptions opts{};
    opts.fuzzy_pinyin = hs::load_app_settings().fuzzy_pinyin;
    hs::SortSpec sort{ hs::SortColumn::Name, true };
    std::string query;

    for (int i = 1; i < argc; ++i) {
        std::string_view arg(argv[i]);
        if (arg == "--help" || arg == "-h") {
            std::printf(
                "HyperSearch CLI v%s (hs.exe)\n"
                "Usage: hs [options] <everything query>\n"
                "Options:\n"
                "  -n <count>         Max results to print (default: 50)\n"
                "  --case             Case-sensitive search\n"
                "  --regex            Regex search\n"
                "  --path             Match full path\n"
                "  --no-pinyin        Disable Chinese Pinyin (initial + full + fuzzy) matching\n"
                "  --no-fuzzy         Disable fuzzy Pinyin rules (exact Pinyin only)\n"
                "  --sort <col>       Sort by: name, size, dm, path, ext\n"
                "  --desc             Sort descending\n"
                "  --rebuild          Force full disk rescan\n"
                "  --check-update     Check GitHub Releases for latest version\n",
                HS_VERSION_STR);
            return 0;
        } else if (arg == "-n" && i + 1 < argc) {
            limit = static_cast<size_t>(std::strtoull(argv[++i], nullptr, 10));
        } else if (arg == "--case") {
            opts.match_case = true;
        } else if (arg == "--regex") {
            opts.use_regex = true;
        } else if (arg == "--path") {
            opts.match_path = true;
        } else if (arg == "--no-pinyin") {
            opts.use_pinyin = false;
        } else if (arg == "--no-fuzzy") {
            opts.fuzzy_pinyin = 0;
        } else if (arg == "--desc") {
            sort.ascending = false;
        } else if (arg == "--sort" && i + 1 < argc) {
            std::string_view col(argv[++i]);
            if (col == "size") sort.column = hs::SortColumn::Size;
            else if (col == "dm") sort.column = hs::SortColumn::DateModified;
            else if (col == "path") sort.column = hs::SortColumn::Path;
            else if (col == "ext") sort.column = hs::SortColumn::Extension;
            else sort.column = hs::SortColumn::Name;
        } else if (arg == "--rebuild") {
            force_rebuild = true;
        } else if (arg == "--check-update") {
            check_update = true;
        } else {
            if (!query.empty()) query.push_back(' ');
            query.append(arg);
        }
    }

    if (check_update) {
        std::printf("Checking GitHub Releases (%s/%s)...\n", HS_GITHUB_OWNER, HS_GITHUB_REPO);
        const auto rel = hs::SelfUpdater::check_latest_release();
        if (!rel.found) {
            std::printf("Check failed: %s\n", rel.error_msg.c_str());
            return 1;
        }
        std::printf("Current: v%s | Latest: %s | Update available: %s\n",
                    HS_VERSION_STR, rel.tag_name.c_str(), rel.update_available ? "YES" : "NO");
        if (!rel.exe_download_url.empty()) {
            std::printf("Asset: %s (%s)\nURL: %s\n",
                        rel.exe_asset_name.c_str(),
                        hs::format_size_bytes(rel.exe_size_bytes).c_str(),
                        rel.exe_download_url.c_str());
        }
        return 0;
    }

    hs::enable_volume_privileges();
    hs::FileDatabase db;
    const std::wstring db_path = hs::DbPersistence::default_db_path();

    bool loaded = false;
    if (!force_rebuild && hs::DbPersistence::load(db, db_path)) {
        loaded = true;
        for (auto v : db.volumes()) {
            if (v.is_ntfs && v.usn_journal_id != 0) {
                std::vector<hs::FsChangeEvent> delta;
                hs::i64 usn = v.next_usn;
                if (hs::catch_up_usn_journal(v, usn, delta) && !delta.empty()) {
                    db.apply_changes(delta, v.volume_id, usn);
                }
            }
        }
    }

    if (!loaded) {
        auto vols = hs::enumerate_local_volumes(false);
        std::vector<hs::RawScanResult> scans;
        const bool elevated = hs::is_process_elevated();
        for (const auto& v : vols) {
            hs::RawScanResult sc;
            if (v.is_ntfs && elevated) {
                sc = hs::MftRawReader::scan_volume(v);
                if (!sc.success) sc = hs::UsnEnumReader::scan_volume(v);
            }
            if (!sc.success) sc = hs::DirScanner::scan_root(v);
            scans.push_back(std::move(sc));
        }
        db.build_from_scans(std::move(scans));
        hs::DbPersistence::save(db, db_path);
    }

    hs::QueryEngine engine(db);
    const auto res = engine.execute(query, opts, sort, nullptr, 0, /*allow_virtual_all=*/true);

    std::string full;
    const size_t n = std::min(limit, res.count());
    {
        std::shared_lock<std::shared_mutex> lk(db.mutex());
        for (size_t i = 0; i < n; ++i) {
            db.get_entry_full_path(res.entry_at(db, i), full);
            std::printf("%s\n", full.c_str());
        }
    }
    std::fprintf(stderr, "[HyperSearch] %zu / %u matches in %.2f ms (AVX2=%s)\n",
                 res.count(), db.total_live_count(), res.elapsed_ms,
                 hs::cpu_features().has_avx2 ? "ON" : "OFF");
    return 0;
}

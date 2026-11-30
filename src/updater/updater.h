#pragma once

#include "core/types.h"
#include <atomic>
#include <functional>
#include <string>
#include <string_view>

namespace hs {

struct SemVer {
    int major = 0;
    int minor = 0;
    int patch = 0;

    bool operator>(const SemVer& o) const noexcept {
        if (major != o.major) return major > o.major;
        if (minor != o.minor) return minor > o.minor;
        return patch > o.patch;
    }
    bool operator==(const SemVer&) const noexcept = default;
};

struct ReleaseInfo {
    bool        found = false;
    bool        update_available = false;
    std::string tag_name;            // e.g. "v0.2.0"
    std::string html_url;            // GitHub release page
    std::string release_notes;       // Markdown body
    std::string exe_asset_name;      // e.g. "HyperSearch.exe"
    std::string exe_download_url;    // Direct download URL
    u64         exe_size_bytes = 0;
    std::string sha256sums_url;      // Optional SHA256SUMS.txt asset URL
    std::string error_msg;
};

using DownloadProgressCb = std::function<void(u64 downloaded, u64 total)>;

class SelfUpdater {
public:
    static SemVer parse_semver(std::string_view s) noexcept;
    static SemVer current_version() noexcept;
    static std::string current_version_string();

    // Pure parser for GitHub `/releases/latest` JSON (exposed for unit tests)
    static ReleaseInfo parse_github_release_json(std::string_view json, SemVer current);

    // Computes lowercase hex SHA-256 of a local file using Windows BCrypt CNG
    static std::string compute_file_sha256(const std::wstring& path);

    // Parses a standard `SHA256SUMS.txt` file and returns expected hex hash for `filename`
    static std::string extract_expected_sha256(std::string_view sums_text, std::string_view filename);

    // Queries https://api.github.com/repos/braveocean/HyperSearch/releases/latest
    static ReleaseInfo check_latest_release(
        std::string_view owner = HS_GITHUB_OWNER,
        std::string_view repo  = HS_GITHUB_REPO);

    // Downloads the release executable to `%TEMP%`, verifies SHA-256 (if SHA256SUMS.txt exists),
    // and returns the verified staged path on success.
    static bool download_and_verify(
        const ReleaseInfo& info,
        std::wstring& out_staged_path,
        std::string& out_error,
        const DownloadProgressCb& progress_cb = nullptr,
        const std::atomic<bool>* cancel_flag = nullptr);

    // Atomically replaces running HyperSearch.exe (rename self -> .old, move staged -> self)
    // and launches the updated binary with `--updated-cleanup`.
    static bool apply_and_restart(const std::wstring& staged_exe_path, std::string& out_error);

    // Deletes leftover `.exe.old` from a previous successful self-update (call on startup)
    static void cleanup_previous_binary() noexcept;
};

} // namespace hs

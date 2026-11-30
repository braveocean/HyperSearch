#include "updater/updater.h"
#include "core/utf8.h"

#include <windows.h>
#include <winhttp.h>
#include <bcrypt.h>
#include <shellapi.h>
#include <cstdio>
#include <cstring>
#include <vector>

namespace hs {

namespace {

// Minimal, safe JSON string unescaper & field extractor (zero external JSON dependency)
std::string unescape_json_string(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '\\' && i + 1 < raw.size()) {
            const char nx = raw[++i];
            switch (nx) {
                case 'n':  out.push_back('\n'); break;
                case 'r':  out.push_back('\r'); break;
                case 't':  out.push_back('\t'); break;
                case '"':  out.push_back('"');  break;
                case '\\': out.push_back('\\'); break;
                case '/':  out.push_back('/');  break;
                case 'u': {
                    if (i + 4 < raw.size()) {
                        unsigned int code = 0;
                        const std::string hex(raw.substr(i + 1, 4));
                        if (std::sscanf(hex.c_str(), "%x", &code) == 1) {
                            wchar_t wc = static_cast<wchar_t>(code);
                            out.append(utf16_to_utf8(&wc, 1));
                            i += 4;
                        }
                    }
                    break;
                }
                default: out.push_back(nx); break;
            }
        } else {
            out.push_back(raw[i]);
        }
    }
    return out;
}

bool read_json_string_at(std::string_view json, size_t& pos, std::string& out) {
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' || json[pos] == '\r' || json[pos] == '\n')) ++pos;
    if (pos >= json.size() || json[pos] != '"') return false;
    ++pos;
    const size_t start = pos;
    while (pos < json.size()) {
        if (json[pos] == '\\') { pos += 2; continue; }
        if (json[pos] == '"') {
            out = unescape_json_string(json.substr(start, pos - start));
            ++pos;
            return true;
        }
        ++pos;
    }
    return false;
}

bool read_json_u64_at(std::string_view json, size_t& pos, u64& out) {
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' || json[pos] == '\r' || json[pos] == '\n')) ++pos;
    u64 val = 0;
    bool any = false;
    while (pos < json.size() && json[pos] >= '0' && json[pos] <= '9') {
        any = true;
        val = val * 10 + static_cast<u64>(json[pos++] - '0');
    }
    if (any) out = val;
    return any;
}

bool extract_json_str_field(std::string_view scope, std::string_view key, std::string& out) {
    const std::string needle = "\"" + std::string(key) + "\"";
    size_t pos = scope.find(needle);
    while (pos != std::string_view::npos) {
        size_t p = pos + needle.size();
        while (p < scope.size() && (scope[p] == ' ' || scope[p] == '\t' || scope[p] == '\r' || scope[p] == '\n')) ++p;
        if (p < scope.size() && scope[p] == ':') {
            ++p;
            return read_json_string_at(scope, p, out);
        }
        pos = scope.find(needle, pos + 1);
    }
    return false;
}

bool extract_json_u64_field(std::string_view scope, std::string_view key, u64& out) {
    const std::string needle = "\"" + std::string(key) + "\"";
    size_t pos = scope.find(needle);
    while (pos != std::string_view::npos) {
        size_t p = pos + needle.size();
        while (p < scope.size() && (scope[p] == ' ' || scope[p] == '\t')) ++p;
        if (p < scope.size() && scope[p] == ':') {
            ++p;
            return read_json_u64_at(scope, p, out);
        }
        pos = scope.find(needle, pos + 1);
    }
    return false;
}

bool http_get_to_string(const std::wstring& url, std::string& out_body,
                        std::string& out_err, DWORD& out_status) {
    out_body.clear();
    out_status = 0;

    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256] = {};
    wchar_t path[2048] = {};
    uc.lpszHostName = host;
    uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = 2048;

    if (!WinHttpCrackUrl(url.c_str(), static_cast<DWORD>(url.size()), 0, &uc)) {
        out_err = "Invalid URL";
        return false;
    }

    const std::wstring ua = L"HyperSearch/" + utf8_to_utf16(HS_VERSION_STR);
    HINTERNET hSession = WinHttpOpen(ua.c_str(), WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                     WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) {
        out_err = "WinHttpOpen failed";
        return false;
    }

    WinHttpSetTimeouts(hSession, 10000, 10000, 15000, 30000);

    HINTERNET hConnect = WinHttpConnect(hSession, host, uc.nPort, 0);
    if (!hConnect) {
        WinHttpCloseHandle(hSession);
        out_err = "WinHttpConnect failed";
        return false;
    }

    const DWORD flags = (uc.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET hReq = WinHttpOpenRequest(hConnect, L"GET", path, nullptr,
                                        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!hReq) {
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        out_err = "WinHttpOpenRequest failed";
        return false;
    }

    const wchar_t* headers = L"Accept: application/vnd.github+json\r\nX-GitHub-Api-Version: 2022-11-28\r\n";
    BOOL ok = WinHttpSendRequest(hReq, headers, static_cast<DWORD>(-1), WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
              WinHttpReceiveResponse(hReq, nullptr);

    if (!ok) {
        out_err = "HTTP request failed, err=" + std::to_string(GetLastError());
        WinHttpCloseHandle(hReq);
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        return false;
    }

    DWORD status_sz = sizeof(out_status);
    WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX, &out_status, &status_sz, WINHTTP_NO_HEADER_INDEX);

    char chunk[16384];
    for (;;) {
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(hReq, &avail) || avail == 0) break;
        const DWORD to_read = (avail < sizeof(chunk)) ? avail : static_cast<DWORD>(sizeof(chunk));
        DWORD read = 0;
        if (!WinHttpReadData(hReq, chunk, to_read, &read) || read == 0) break;
        out_body.append(chunk, read);
        if (out_body.size() > 8 * 1024 * 1024) break;
    }

    WinHttpCloseHandle(hReq);
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);
    return out_status >= 200 && out_status < 300;
}

bool http_download_file(const std::wstring& url, const std::wstring& dst_path,
                        std::string& out_err,
                        const DownloadProgressCb& progress_cb,
                        const std::atomic<bool>* cancel_flag) {
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256] = {};
    wchar_t path[2048] = {};
    uc.lpszHostName = host;
    uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = 2048;

    if (!WinHttpCrackUrl(url.c_str(), static_cast<DWORD>(url.size()), 0, &uc)) {
        out_err = "Invalid download URL";
        return false;
    }

    const std::wstring ua = L"HyperSearch/" + utf8_to_utf16(HS_VERSION_STR);
    HINTERNET hSession = WinHttpOpen(ua.c_str(), WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                     WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) { out_err = "WinHttpOpen failed"; return false; }

    WinHttpSetTimeouts(hSession, 15000, 15000, 30000, 60000);
    DWORD redir = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
    WinHttpSetOption(hSession, WINHTTP_OPTION_REDIRECT_POLICY, &redir, sizeof(redir));

    HINTERNET hConnect = WinHttpConnect(hSession, host, uc.nPort, 0);
    if (!hConnect) { WinHttpCloseHandle(hSession); out_err = "WinHttpConnect failed"; return false; }

    const DWORD flags = (uc.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET hReq = WinHttpOpenRequest(hConnect, L"GET", path, nullptr,
                                        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!hReq) {
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        out_err = "WinHttpOpenRequest failed";
        return false;
    }

    BOOL ok = WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
              WinHttpReceiveResponse(hReq, nullptr);
    if (!ok) {
        out_err = "Download request failed, err=" + std::to_string(GetLastError());
        WinHttpCloseHandle(hReq);
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        return false;
    }

    DWORD status = 0;
    DWORD status_sz = sizeof(status);
    WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_sz, WINHTTP_NO_HEADER_INDEX);
    if (status < 200 || status >= 300) {
        out_err = "Download HTTP status " + std::to_string(status);
        WinHttpCloseHandle(hReq);
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        return false;
    }

    u64 content_len = 0;
    wchar_t cl_buf[64] = {};
    DWORD cl_sz = sizeof(cl_buf);
    if (WinHttpQueryHeaders(hReq, WINHTTP_QUERY_CONTENT_LENGTH,
                            WINHTTP_HEADER_NAME_BY_INDEX, cl_buf, &cl_sz, WINHTTP_NO_HEADER_INDEX)) {
        content_len = _wcstoui64(cl_buf, nullptr, 10);
    }

    HANDLE hFile = CreateFileW(dst_path.c_str(), GENERIC_WRITE, 0, nullptr,
                               CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        out_err = "Cannot create staging file";
        WinHttpCloseHandle(hReq);
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        return false;
    }

    std::vector<u8> buf(64 * 1024);
    u64 total_done = 0;
    bool write_ok = true;
    for (;;) {
        if (cancel_flag && cancel_flag->load(std::memory_order_relaxed)) {
            out_err = "Download cancelled";
            write_ok = false;
            break;
        }
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(hReq, &avail) || avail == 0) break;
        const DWORD to_read = (avail < buf.size()) ? avail : static_cast<DWORD>(buf.size());
        DWORD got = 0;
        if (!WinHttpReadData(hReq, buf.data(), to_read, &got) || got == 0) break;
        DWORD written = 0;
        if (!WriteFile(hFile, buf.data(), got, &written, nullptr) || written != got) {
            out_err = "Disk write failed";
            write_ok = false;
            break;
        }
        total_done += written;
        if (progress_cb) progress_cb(total_done, content_len);
    }

    CloseHandle(hFile);
    WinHttpCloseHandle(hReq);
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);

    if (!write_ok || total_done == 0) {
        DeleteFileW(dst_path.c_str());
        if (out_err.empty()) out_err = "Empty download";
        return false;
    }
    return true;
}

} // namespace

SemVer SelfUpdater::parse_semver(std::string_view s) noexcept {
    while (!s.empty() && (s.front() == 'v' || s.front() == 'V' || s.front() == ' ')) {
        s.remove_prefix(1);
    }
    SemVer v{};
    const std::string tmp(s);
    std::sscanf(tmp.c_str(), "%d.%d.%d", &v.major, &v.minor, &v.patch);
    return v;
}

SemVer SelfUpdater::current_version() noexcept {
    return SemVer{ HS_VERSION_MAJOR, HS_VERSION_MINOR, HS_VERSION_PATCH };
}

std::string SelfUpdater::current_version_string() {
    return std::string("v") + HS_VERSION_STR;
}

ReleaseInfo SelfUpdater::parse_github_release_json(std::string_view json, SemVer current) {
    ReleaseInfo info;
    if (!extract_json_str_field(json, "tag_name", info.tag_name) || info.tag_name.empty()) {
        info.error_msg = "No release tag_name found";
        return info;
    }
    extract_json_str_field(json, "html_url", info.html_url);
    extract_json_str_field(json, "body", info.release_notes);

    // Parse "assets": [ { ... }, { ... } ]
    const size_t assets_key = json.find("\"assets\"");
    if (assets_key != std::string_view::npos) {
        const size_t arr_start = json.find('[', assets_key);
        if (arr_start != std::string_view::npos) {
            int depth = 0;
            bool in_str = false;
            size_t obj_start = std::string_view::npos;
            for (size_t i = arr_start + 1; i < json.size(); ++i) {
                const char c = json[i];
                if (in_str) {
                    if (c == '\\') { ++i; continue; }
                    if (c == '"') in_str = false;
                    continue;
                }
                if (c == '"') { in_str = true; continue; }
                if (c == '{') {
                    if (depth == 0) obj_start = i;
                    ++depth;
                } else if (c == '}') {
                    --depth;
                    if (depth == 0 && obj_start != std::string_view::npos) {
                        const std::string_view obj = json.substr(obj_start, i - obj_start + 1);
                        std::string aname, adurl;
                        u64 asize = 0;
                        if (extract_json_str_field(obj, "name", aname) &&
                            extract_json_str_field(obj, "browser_download_url", adurl)) {
                            extract_json_u64_field(obj, "size", asize);
                            const std::string low = to_lower_ascii(aname);
                            if (low == "hypersearch.exe" ||
                                (info.exe_download_url.empty() && low.ends_with(".exe") &&
                                 low.find("hypersearch") != std::string::npos)) {
                                info.exe_asset_name   = aname;
                                info.exe_download_url = adurl;
                                info.exe_size_bytes   = asize;
                            } else if (low == "sha256sums.txt" || low == "checksums.txt") {
                                info.sha256sums_url = adurl;
                            }
                        }
                        obj_start = std::string_view::npos;
                    }
                } else if (c == ']' && depth == 0) {
                    break;
                }
            }
        }
    }

    info.found = true;
    const SemVer remote = parse_semver(info.tag_name);
    info.update_available = (remote > current);
    return info;
}

std::string SelfUpdater::compute_file_sha256(const std::wstring& path) {
    HANDLE hFile = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                               OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return {};

    BCRYPT_ALG_HANDLE hAlg = nullptr;
    BCRYPT_HASH_HANDLE hHash = nullptr;
    std::string hex;

    if (BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0) {
        DWORD obj_len = 0, cb = 0;
        BCryptGetProperty(hAlg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&obj_len), sizeof(obj_len), &cb, 0);
        std::vector<u8> hash_obj(obj_len);
        if (BCryptCreateHash(hAlg, &hHash, hash_obj.data(), obj_len, nullptr, 0, 0) == 0) {
            std::vector<u8> buf(64 * 1024);
            DWORD got = 0;
            while (ReadFile(hFile, buf.data(), static_cast<DWORD>(buf.size()), &got, nullptr) && got > 0) {
                BCryptHashData(hHash, buf.data(), got, 0);
            }
            u8 digest[32] = {};
            if (BCryptFinishHash(hHash, digest, 32, 0) == 0) {
                static constexpr char kHex[] = "0123456789abcdef";
                hex.reserve(64);
                for (u8 b : digest) {
                    hex.push_back(kHex[b >> 4]);
                    hex.push_back(kHex[b & 0x0F]);
                }
            }
            BCryptDestroyHash(hHash);
        }
        BCryptCloseAlgorithmProvider(hAlg, 0);
    }

    CloseHandle(hFile);
    return hex;
}

std::string SelfUpdater::extract_expected_sha256(std::string_view sums_text, std::string_view filename) {
    const std::string target_low = to_lower_ascii(filename);
    size_t pos = 0;
    while (pos < sums_text.size()) {
        size_t eol = sums_text.find('\n', pos);
        if (eol == std::string_view::npos) eol = sums_text.size();
        std::string_view line = sums_text.substr(pos, eol - pos);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        pos = eol + 1;

        if (line.size() < 66) continue;
        const std::string_view hash_part = line.substr(0, 64);
        std::string_view name_part = line.substr(64);
        while (!name_part.empty() && (name_part.front() == ' ' || name_part.front() == '\t' || name_part.front() == '*')) {
            name_part.remove_prefix(1);
        }
        if (to_lower_ascii(name_part) == target_low) {
            return to_lower_ascii(hash_part);
        }
    }
    return {};
}

// Rate-limit-proof fallback: follows https://github.com/<owner>/<repo>/releases/latest
// redirect to .../releases/tag/<tag_name>, which is NOT subject to api.github.com's 60 req/hr limit!
ReleaseInfo check_latest_via_web_redirect(std::string_view owner, std::string_view repo, SemVer current) {
    ReleaseInfo info;
    const std::string url_utf8 = "https://github.com/" + std::string(owner) + "/" +
                                 std::string(repo) + "/releases/latest";
    const std::wstring url = utf8_to_utf16(url_utf8);

    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256] = {};
    wchar_t path[2048] = {};
    uc.lpszHostName = host;
    uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = 2048;
    if (!WinHttpCrackUrl(url.c_str(), static_cast<DWORD>(url.size()), 0, &uc)) {
        info.error_msg = "Invalid GitHub URL";
        return info;
    }

    const std::wstring ua = L"HyperSearch/" + utf8_to_utf16(HS_VERSION_STR);
    HINTERNET hSession = WinHttpOpen(ua.c_str(), WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                     WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) { info.error_msg = "WinHttpOpen failed"; return info; }

    WinHttpSetTimeouts(hSession, 10000, 10000, 15000, 20000);
    DWORD redir = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
    WinHttpSetOption(hSession, WINHTTP_OPTION_REDIRECT_POLICY, &redir, sizeof(redir));

    HINTERNET hConnect = WinHttpConnect(hSession, host, uc.nPort, 0);
    if (!hConnect) { WinHttpCloseHandle(hSession); info.error_msg = "WinHttpConnect failed"; return info; }

    HINTERNET hReq = WinHttpOpenRequest(hConnect, L"HEAD", path, nullptr,
                                        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (!hReq) {
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        info.error_msg = "WinHttpOpenRequest failed";
        return info;
    }

    BOOL ok = WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
              WinHttpReceiveResponse(hReq, nullptr);
    if (ok) {
        wchar_t final_url[2048] = {};
        DWORD len = sizeof(final_url);
        if (WinHttpQueryOption(hReq, WINHTTP_OPTION_URL, final_url, &len)) {
            const std::string final_s = utf16_to_utf8(final_url, wcslen(final_url));
            const std::string marker = "/releases/tag/";
            const size_t pos = final_s.find(marker);
            if (pos != std::string::npos) {
                std::string tag = final_s.substr(pos + marker.size());
                const size_t q = tag.find_first_of("?#/");
                if (q != std::string::npos) tag.resize(q);
                if (!tag.empty()) {
                    info.found = true;
                    info.tag_name = tag;
                    info.html_url = final_s;
                    info.exe_asset_name = "HyperSearch.exe";
                    info.exe_download_url = "https://github.com/" + std::string(owner) + "/" +
                                            std::string(repo) + "/releases/download/" + tag + "/HyperSearch.exe";
                    info.sha256sums_url   = "https://github.com/" + std::string(owner) + "/" +
                                            std::string(repo) + "/releases/download/" + tag + "/SHA256SUMS.txt";
                    info.update_available = (SelfUpdater::parse_semver(tag) > current);
                    info.release_notes    = "GitHub Release " + tag + " (via direct release redirect)";
                }
            } else {
                info.error_msg = "GitHub 仓库尚无已发布 Release";
            }
        }
    } else {
        info.error_msg = "GitHub 连接失败, err=" + std::to_string(GetLastError());
    }

    WinHttpCloseHandle(hReq);
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);
    return info;
}

ReleaseInfo SelfUpdater::check_latest_release(std::string_view owner, std::string_view repo) {
    const std::string url_utf8 = "https://api.github.com/repos/" + std::string(owner) + "/" +
                                 std::string(repo) + "/releases/latest";
    std::string body, err;
    DWORD status = 0;
    if (!http_get_to_string(utf8_to_utf16(url_utf8), body, err, status)) {
        // Fallback to web redirect when GitHub API rate-limits (HTTP 403/429) or fails
        if (status == 403 || status == 429) {
            return check_latest_via_web_redirect(owner, repo, current_version());
        }
        ReleaseInfo info;
        if (status == 404) info.error_msg = "GitHub 仓库尚无已发布 Release";
        else info.error_msg = err.empty() ? ("HTTP " + std::to_string(status)) : err;
        return info;
    }
    return parse_github_release_json(body, current_version());
}

bool SelfUpdater::download_and_verify(
    const ReleaseInfo& info,
    std::wstring& out_staged_path,
    std::string& out_error,
    const DownloadProgressCb& progress_cb,
    const std::atomic<bool>* cancel_flag) {

    if (info.exe_download_url.empty()) {
        out_error = "Release 中未找到 HyperSearch.exe 附件";
        return false;
    }

    wchar_t temp_dir[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, temp_dir);
    out_staged_path = std::wstring(temp_dir) + L"HyperSearch_update_" +
                      utf8_to_utf16(info.tag_name) + L".exe";

    if (!http_download_file(utf8_to_utf16(info.exe_download_url), out_staged_path,
                            out_error, progress_cb, cancel_flag)) {
        return false;
    }

    // Verify PE signature ("MZ") at minimum
    HANDLE h = CreateFileW(out_staged_path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, 0, nullptr);
    char mz[2] = {};
    DWORD got = 0;
    const bool valid_mz = (h != INVALID_HANDLE_VALUE) &&
                          ReadFile(h, mz, 2, &got, nullptr) && got == 2 &&
                          mz[0] == 'M' && mz[1] == 'Z';
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    if (!valid_mz) {
        DeleteFileW(out_staged_path.c_str());
        out_error = "下载文件不是有效的 Windows 可执行程序";
        return false;
    }

    // Optional strict SHA-256 verification against SHA256SUMS.txt
    if (!info.sha256sums_url.empty()) {
        std::string sums_body, sums_err;
        DWORD sums_status = 0;
        if (http_get_to_string(utf8_to_utf16(info.sha256sums_url), sums_body, sums_err, sums_status)) {
            const std::string expected = extract_expected_sha256(sums_body, info.exe_asset_name);
            if (!expected.empty()) {
                const std::string actual = compute_file_sha256(out_staged_path);
                if (actual != expected) {
                    DeleteFileW(out_staged_path.c_str());
                    out_error = "SHA-256 校验失败，已中止更新";
                    return false;
                }
            }
        }
    }

    return true;
}

bool SelfUpdater::apply_and_restart(const std::wstring& staged_exe_path, std::string& out_error) {
    wchar_t cur_exe[MAX_PATH] = {};
    if (GetModuleFileNameW(nullptr, cur_exe, MAX_PATH) == 0) {
        out_error = "无法获取当前可执行文件路径";
        return false;
    }

    const std::wstring cur_path(cur_exe);
    const std::wstring backup_path = cur_path + L".old";
    DeleteFileW(backup_path.c_str());

    // Windows allows renaming a currently running .exe!
    if (!MoveFileExW(cur_path.c_str(), backup_path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        // Likely installed in write-protected Program Files -> invoke elevated cmd swap
        const std::wstring params =
            L"/C timeout /t 1 /nobreak >nul & move /Y \"" + cur_path + L"\" \"" + backup_path +
            L"\" & copy /Y \"" + staged_exe_path + L"\" \"" + cur_path +
            L"\" & start \"\" \"" + cur_path + L"\" --updated-cleanup";
        HINSTANCE hi = ShellExecuteW(nullptr, L"runas", L"cmd.exe", params.c_str(), nullptr, SW_HIDE);
        if (reinterpret_cast<INT_PTR>(hi) <= 32) {
            out_error = "替换可执行文件失败（可能需要管理员权限）";
            return false;
        }
        return true;
    }

    // Move or copy staged exe into place (CopyFileW handles cross-volume %TEMP% -> D:\)
    bool placed = MoveFileExW(staged_exe_path.c_str(), cur_path.c_str(),
                              MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED) != 0;
    if (!placed) {
        placed = CopyFileW(staged_exe_path.c_str(), cur_path.c_str(), FALSE) != 0;
        if (placed) DeleteFileW(staged_exe_path.c_str());
    }
    if (!placed) {
        // Rollback backup so app is never left broken!
        MoveFileExW(backup_path.c_str(), cur_path.c_str(), MOVEFILE_REPLACE_EXISTING);
        out_error = "写入新版本可执行文件失败，已自动回滚";
        return false;
    }

    // Launch new updated binary with --updated-cleanup
    std::wstring cmdline = L"\"" + cur_path + L"\" --updated-cleanup";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(cur_path.c_str(), cmdline.data(), nullptr, nullptr, FALSE,
                        0, nullptr, nullptr, &si, &pi)) {
        out_error = "启动新版本失败，请手动重新打开 HyperSearch.exe";
        return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

void SelfUpdater::cleanup_previous_binary() noexcept {
    wchar_t cur_exe[MAX_PATH] = {};
    if (GetModuleFileNameW(nullptr, cur_exe, MAX_PATH) == 0) return;
    const std::wstring old_path = std::wstring(cur_exe) + L".old";
    for (int tries = 0; tries < 5; ++tries) {
        if (DeleteFileW(old_path.c_str()) || GetLastError() == ERROR_FILE_NOT_FOUND) break;
        Sleep(120);
    }
}

} // namespace hs

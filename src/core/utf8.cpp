#include "core/utf8.h"
#include <windows.h>
#include <cstdio>
#include <algorithm>

namespace hs {

size_t utf16_to_utf8_buf(const wchar_t* src, size_t len, char* dst, size_t dst_cap) noexcept {
    if (len == 0 || dst_cap == 0) return 0;

    // Fast path: pure ASCII (95%+ of Windows filenames)
    size_t i = 0;
    const size_t lim = (len < dst_cap) ? len : dst_cap;
    while (i < lim) {
        const wchar_t ch = src[i];
        if (ch >= 0x80) break;
        dst[i] = static_cast<char>(ch);
        ++i;
    }
    if (i == len) return len;

    // Slow path for remaining non-ASCII tail
    const int written = WideCharToMultiByte(
        CP_UTF8, 0,
        src + i, static_cast<int>(len - i),
        dst + i, static_cast<int>(dst_cap - i),
        nullptr, nullptr);
    if (written <= 0) return i;
    return i + static_cast<size_t>(written);
}

std::string utf16_to_utf8(const wchar_t* src, size_t len) {
    if (!src || len == 0) return {};

    // Check ASCII fast path
    bool ascii = true;
    for (size_t i = 0; i < len; ++i) {
        if (src[i] >= 0x80) { ascii = false; break; }
    }
    if (ascii) {
        std::string out(len, '\0');
        for (size_t i = 0; i < len; ++i) out[i] = static_cast<char>(src[i]);
        return out;
    }

    const int needed = WideCharToMultiByte(
        CP_UTF8, 0, src, static_cast<int>(len), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(
        CP_UTF8, 0, src, static_cast<int>(len), out.data(), needed, nullptr, nullptr);
    return out;
}

std::wstring utf8_to_utf16(std::string_view s) {
    if (s.empty()) return {};
    bool ascii = true;
    for (unsigned char c : s) {
        if (c >= 0x80u) { ascii = false; break; }
    }
    if (ascii) {
        std::wstring out(s.size(), L'\0');
        for (size_t i = 0; i < s.size(); ++i) out[i] = static_cast<wchar_t>(static_cast<unsigned char>(s[i]));
        return out;
    }
    const int needed = MultiByteToWideChar(
        CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring out(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(
        CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), needed);
    return out;
}

std::string to_lower_ascii(std::string_view s) {
    std::string out(s.size(), '\0');
    for (size_t i = 0; i < s.size(); ++i) out[i] = ascii_lower(s[i]);
    return out;
}

int compare_nocase_ascii(std::string_view a, std::string_view b) noexcept {
    const size_t n = (a.size() < b.size()) ? a.size() : b.size();
    for (size_t i = 0; i < n; ++i) {
        const unsigned char ca = static_cast<unsigned char>(ascii_lower(a[i]));
        const unsigned char cb = static_cast<unsigned char>(ascii_lower(b[i]));
        if (ca != cb) return (ca < cb) ? -1 : 1;
    }
    if (a.size() < b.size()) return -1;
    if (a.size() > b.size()) return 1;
    return 0;
}

std::string format_size_bytes(u64 bytes) {
    char buf[64];
    if (bytes < 1024ULL) {
        std::snprintf(buf, sizeof(buf), "%llu B", static_cast<unsigned long long>(bytes));
    } else if (bytes < 1048576ULL) {
        std::snprintf(buf, sizeof(buf), "%.1f KB", static_cast<double>(bytes) / 1024.0);
    } else if (bytes < 1073741824ULL) {
        std::snprintf(buf, sizeof(buf), "%.1f MB", static_cast<double>(bytes) / 1048576.0);
    } else {
        std::snprintf(buf, sizeof(buf), "%.2f GB", static_cast<double>(bytes) / 1073741824.0);
    }
    return buf;
}

std::string format_filetime_local(u64 filetime_100ns) {
    if (filetime_100ns == 0) return {};
    FILETIME ft;
    ft.dwLowDateTime = static_cast<DWORD>(filetime_100ns & 0xFFFFFFFFULL);
    ft.dwHighDateTime = static_cast<DWORD>(filetime_100ns >> 32);
    FILETIME local_ft;
    SYSTEMTIME st;
    if (!FileTimeToLocalFileTime(&ft, &local_ft) || !FileTimeToSystemTime(&local_ft, &st)) {
        return {};
    }
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04u-%02u-%02u %02u:%02u",
                  st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute);
    return buf;
}

} // namespace hs

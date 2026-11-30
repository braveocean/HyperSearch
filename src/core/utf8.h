#pragma once

#include "core/types.h"
#include <string>
#include <string_view>

namespace hs {

// Ultra-fast UTF-16 -> UTF-8 conversion with ASCII fast path (no OS call for pure ASCII)
std::string utf16_to_utf8(const wchar_t* src, size_t len);
inline std::string utf16_to_utf8(std::wstring_view ws) { return utf16_to_utf8(ws.data(), ws.size()); }

// Zero-allocation append into caller buffer, returns number of UTF-8 bytes written
size_t utf16_to_utf8_buf(const wchar_t* src, size_t len, char* dst, size_t dst_cap) noexcept;

// Fast UTF-8 -> UTF-16 conversion
std::wstring utf8_to_utf16(std::string_view s);

// ASCII lowercase helpers
inline constexpr char ascii_lower(char c) noexcept {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32) : c;
}

inline bool is_pure_ascii(std::string_view s) noexcept {
    for (unsigned char c : s) {
        if (c >= 0x80u) return false;
    }
    return true;
}

std::string to_lower_ascii(std::string_view s);

// Case-insensitive UTF-8 (ASCII-fast) lexicographical comparison for pre-sorted index
int compare_nocase_ascii(std::string_view a, std::string_view b) noexcept;

// Format helpers
std::string format_size_bytes(u64 bytes);
std::string format_filetime_local(u64 filetime_100ns);

} // namespace hs

#pragma once

#include "core/types.h"
#include <vector>
#include <string_view>
#include <cstring>

namespace hs {

// Contiguous zero-fragmentation string pool (single backing buffer with null terminators).
// Supports 4GB of contiguous UTF-8 filenames with 32-bit offsets.
class StringArena {
public:
    StringArena() {
        buf_.reserve(1 << 20); // 1 MB initial
        buf_.push_back('\0');  // offset 0 = empty string
    }

    void clear() {
        buf_.clear();
        buf_.push_back('\0');
    }

    void reserve(size_t bytes) {
        if (bytes > buf_.capacity()) buf_.reserve(bytes);
    }

    // Appends UTF-8 bytes + trailing '\0', returns byte offset
    u32 append(std::string_view sv) {
        if (sv.empty()) return 0;
        const u32 off = static_cast<u32>(buf_.size());
        const size_t old_sz = buf_.size();
        buf_.resize(old_sz + sv.size() + 1);
        std::memcpy(buf_.data() + old_sz, sv.data(), sv.size());
        buf_[old_sz + sv.size()] = '\0';
        return off;
    }

    // Appends raw bytes without checking empty (used by bulk loaders)
    u32 append_raw(const char* data, size_t len) {
        return append(std::string_view(data, len));
    }

    [[nodiscard]] std::string_view get(u32 offset, u16 len) const noexcept {
        return std::string_view(buf_.data() + offset, len);
    }

    [[nodiscard]] const char* c_str(u32 offset) const noexcept {
        return buf_.data() + offset;
    }

    [[nodiscard]] const char* data() const noexcept { return buf_.data(); }
    [[nodiscard]] char* mutable_data() noexcept { return buf_.data(); }
    [[nodiscard]] size_t size_bytes() const noexcept { return buf_.size(); }
    [[nodiscard]] size_t capacity_bytes() const noexcept { return buf_.capacity(); }

    void resize_raw(size_t n) { buf_.resize(n); }
    void swap(StringArena& other) noexcept { buf_.swap(other.buf_); }

private:
    std::vector<char> buf_;
};

} // namespace hs

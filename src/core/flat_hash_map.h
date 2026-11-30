#pragma once

#include "core/types.h"
#include <vector>
#include <limits>

namespace hs {

// High-speed open-addressing flat hash map: u64 -> u32 (zero per-node allocations).
// Designed for FRN -> EntryRef O(1) lookup with high cache locality.
class FlatU64Map {
public:
    static constexpr u64 kEmptyKey = std::numeric_limits<u64>::max();
    static constexpr u64 kTombKey  = std::numeric_limits<u64>::max() - 1;

    FlatU64Map() = default;

    explicit FlatU64Map(size_t expected_entries) {
        reserve(expected_entries);
    }

    void clear() {
        slots_.clear();
        mask_ = 0;
        size_ = 0;
        used_ = 0;
    }

    void reserve(size_t expected_entries) {
        size_t cap = 16;
        const size_t min_cap = (expected_entries * 10) / 7 + 8;
        while (cap < min_cap) cap <<= 1;
        if (cap > slots_.size()) rehash(cap);
    }

    void insert_or_assign(u64 key, u32 val) {
        if (slots_.empty() || (used_ + 1) * 10 >= slots_.size() * 7) {
            rehash(slots_.empty() ? 64 : slots_.size() * 2);
        }
        size_t idx = hash_u64(key) & mask_;
        size_t first_tomb = static_cast<size_t>(-1);
        for (;;) {
            auto& s = slots_[idx];
            if (s.key == key) {
                s.val = val;
                return;
            }
            if (s.key == kEmptyKey) {
                if (first_tomb != static_cast<size_t>(-1)) {
                    slots_[first_tomb] = Slot{ key, val };
                } else {
                    s = Slot{ key, val };
                    ++used_;
                }
                ++size_;
                return;
            }
            if (s.key == kTombKey && first_tomb == static_cast<size_t>(-1)) {
                first_tomb = idx;
            }
            idx = (idx + 1) & mask_;
        }
    }

    [[nodiscard]] const u32* find(u64 key) const noexcept {
        if (slots_.empty()) return nullptr;
        size_t idx = hash_u64(key) & mask_;
        for (;;) {
            const auto& s = slots_[idx];
            if (s.key == key) return &s.val;
            if (s.key == kEmptyKey) return nullptr;
            idx = (idx + 1) & mask_;
        }
    }

    bool erase(u64 key) noexcept {
        if (slots_.empty()) return false;
        size_t idx = hash_u64(key) & mask_;
        for (;;) {
            auto& s = slots_[idx];
            if (s.key == key) {
                s.key = kTombKey;
                --size_;
                return true;
            }
            if (s.key == kEmptyKey) return false;
            idx = (idx + 1) & mask_;
        }
    }

    [[nodiscard]] size_t size() const noexcept { return size_; }
    [[nodiscard]] size_t memory_bytes() const noexcept { return slots_.capacity() * sizeof(Slot); }

private:
#pragma pack(push, 4)
    struct Slot {
        u64 key = kEmptyKey;
        u32 val = 0;
    };
#pragma pack(pop)

    static inline u64 hash_u64(u64 x) noexcept {
        // SplitMix64 finalizer
        x ^= x >> 30;
        x *= 0xbf58476d1ce4e5b9ULL;
        x ^= x >> 27;
        x *= 0x94d049bb133111ebULL;
        x ^= x >> 31;
        return x;
    }

    void rehash(size_t new_cap) {
        std::vector<Slot> old;
        old.swap(slots_);
        slots_.assign(new_cap, Slot{ kEmptyKey, 0 });
        mask_ = new_cap - 1;
        size_ = 0;
        used_ = 0;
        for (const auto& s : old) {
            if (s.key != kEmptyKey && s.key != kTombKey) {
                insert_or_assign(s.key, s.val);
            }
        }
    }

    std::vector<Slot> slots_;
    size_t mask_ = 0;
    size_t size_ = 0;
    size_t used_ = 0;
};

} // namespace hs

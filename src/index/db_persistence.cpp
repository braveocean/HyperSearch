#include "index/db_persistence.h"
#include "core/pinyin.h"
#include "core/thread_pool.h"
#include "core/utf8.h"

#include <windows.h>
#include <shlobj.h>
#include <algorithm>
#include <cstring>
#include <vector>

namespace hs {

namespace {

class BinWriter {
public:
    explicit BinWriter(HANDLE h) : h_(h) { buf_.reserve(1 << 20); }
    ~BinWriter() { flush(); }

    void write_bytes(const void* data, size_t n) {
        if (n == 0) return;
        const auto* p = static_cast<const u8*>(data);
        if (buf_.size() + n > kMaxBuf) {
            flush();
            if (n >= kMaxBuf) {
                write_raw(p, n);
                return;
            }
        }
        buf_.insert(buf_.end(), p, p + n);
    }

    template <typename T>
    void write_pod(const T& v) {
        write_bytes(&v, sizeof(T));
    }

    void write_str(std::string_view s) {
        const u32 len = static_cast<u32>(s.size());
        write_pod(len);
        if (len > 0) write_bytes(s.data(), len);
    }

    void write_overflow_map(const std::unordered_map<u32, u64>& m) {
        const u32 cnt = static_cast<u32>(m.size());
        write_pod(cnt);
        for (const auto& [k, v] : m) {
            write_pod(k);
            write_pod(v);
        }
    }

    bool flush() {
        if (buf_.empty()) return ok_;
        const bool r = write_raw(buf_.data(), buf_.size());
        buf_.clear();
        return r;
    }

    [[nodiscard]] bool ok() const noexcept { return ok_; }

private:
    static constexpr size_t kMaxBuf = 1 << 20;
    bool write_raw(const u8* data, size_t n) {
        size_t done = 0;
        while (done < n) {
            const DWORD chunk = static_cast<DWORD>(std::min<size_t>(n - done, 16u << 20));
            DWORD written = 0;
            if (!WriteFile(h_, data + done, chunk, &written, nullptr) || written == 0) {
                ok_ = false;
                return false;
            }
            done += written;
        }
        return true;
    }

    HANDLE h_;
    std::vector<u8> buf_;
    bool ok_ = true;
};

// Direct buffered sequential ReadFile reader for zero-page-fault v4 bulk loading!
class FileSeqReader {
public:
    explicit FileSeqReader(HANDLE h, u64 file_size) : h_(h), remaining_(file_size) {}

    bool read_bytes(void* dst, size_t n) {
        if (n == 0) return true;
        if (n > remaining_) return false;
        auto* out = static_cast<u8*>(dst);
        size_t done = 0;
        if (buf_pos_ < buf_len_) {
            const size_t take = std::min(n, buf_len_ - buf_pos_);
            std::memcpy(out, buf_.data() + buf_pos_, take);
            buf_pos_ += take;
            done += take;
        }
        while (done < n) {
            const size_t left = n - done;
            if (left >= 65536) {
                const DWORD chunk = static_cast<DWORD>(std::min<size_t>(left, 32u << 20));
                DWORD got = 0;
                if (!ReadFile(h_, out + done, chunk, &got, nullptr) || got == 0) return false;
                done += got;
            } else {
                if (!refill()) return false;
                const size_t take = std::min(left, buf_len_ - buf_pos_);
                std::memcpy(out + done, buf_.data() + buf_pos_, take);
                buf_pos_ += take;
                done += take;
            }
        }
        remaining_ -= n;
        return true;
    }

    bool skip_bytes(size_t n) {
        if (n == 0) return true;
        if (n > remaining_) return false;
        remaining_ -= n;
        if (buf_pos_ < buf_len_) {
            const size_t avail = buf_len_ - buf_pos_;
            if (n <= avail) {
                buf_pos_ += n;
                return true;
            }
            n -= avail;
            buf_pos_ = buf_len_;
        }
        LARGE_INTEGER dist{};
        dist.QuadPart = static_cast<LONGLONG>(n);
        return SetFilePointerEx(h_, dist, nullptr, FILE_CURRENT) != 0;
    }

    template <typename T>
    bool read_pod(T& v) {
        return read_bytes(&v, sizeof(T));
    }

    bool read_str(std::string& s) {
        u32 len = 0;
        if (!read_pod(len) || len > remaining_) return false;
        s.resize(len);
        return len == 0 || read_bytes(s.data(), len);
    }

    bool read_overflow_map(std::unordered_map<u32, u64>& m) {
        u32 cnt = 0;
        if (!read_pod(cnt)) return false;
        m.clear();
        if (cnt > 0) m.reserve(cnt * 2);
        for (u32 i = 0; i < cnt; ++i) {
            u32 k = 0;
            u64 v = 0;
            if (!read_pod(k) || !read_pod(v)) return false;
            m.emplace(k, v);
        }
        return true;
    }

private:
    bool refill() {
        if (buf_.empty()) buf_.resize(256 * 1024);
        DWORD got = 0;
        if (!ReadFile(h_, buf_.data(), static_cast<DWORD>(buf_.size()), &got, nullptr) || got == 0) {
            return false;
        }
        buf_pos_ = 0;
        buf_len_ = got;
        return true;
    }

    HANDLE h_;
    u64 remaining_ = 0;
    std::vector<u8> buf_;
    size_t buf_pos_ = 0;
    size_t buf_len_ = 0;
};

class MemReader {
public:
    MemReader(const u8* data, size_t size) : data_(data), size_(size) {}

    bool read_bytes(void* dst, size_t n) noexcept {
        if (pos_ + n > size_) return false;
        if (n > 0) std::memcpy(dst, data_ + pos_, n);
        pos_ += n;
        return true;
    }

    template <typename T>
    bool read_pod(T& v) noexcept {
        return read_bytes(&v, sizeof(T));
    }

    bool read_str(std::string& s) {
        u32 len = 0;
        if (!read_pod(len) || pos_ + len > size_) return false;
        s.assign(reinterpret_cast<const char*>(data_ + pos_), len);
        pos_ += len;
        return true;
    }

    [[nodiscard]] size_t remaining() const noexcept { return size_ - pos_; }
    [[nodiscard]] const u8* cur() const noexcept { return data_ + pos_; }
    void advance(size_t n) noexcept { pos_ += n; }

private:
    const u8* data_;
    size_t size_;
    size_t pos_ = 0;
};

struct DbHeader {
    u32 magic;
    u32 version;
    u32 vol_count;
    u32 ext_count;
    u32 dir_count;
    u32 file_count;
    u32 flags; // bit0=base_sorted, bit1=has_dir_frn, bit2=has_file_frn, bit3=has_file_parent_hi
    u32 reserved;
};

// --- v4 Zero-Decode Serializers ---

void write_block_arena_v4(BinWriter& w, const BlockNameArena& ba) {
    const u64 data_sz = ba.raw_data().size();
    const u32 nblocks = ba.block_count();
    const u8 use64 = ba.uses_u64_offsets() ? 1u : 0u;
    w.write_pod(data_sz);
    w.write_pod(nblocks);
    w.write_pod(use64);
    if (data_sz > 0) w.write_bytes(ba.raw_data().data(), static_cast<size_t>(data_sz));
    if (nblocks > 0) {
        if (use64) {
            w.write_bytes(ba.raw_block_off64().data(), static_cast<size_t>(nblocks + 1) * sizeof(u64));
        } else {
            w.write_bytes(ba.raw_block_off32().data(), static_cast<size_t>(nblocks + 1) * sizeof(u32));
        }
        w.write_bytes(ba.raw_block_bloom().data(), static_cast<size_t>(nblocks) * sizeof(Bloom256));
    }
}

bool read_block_arena_v4(FileSeqReader& r, u32 entry_count, BlockNameArena& ba) {
    ba.clear();
    u64 data_sz = 0;
    u32 nblocks = 0;
    u8 use64 = 0;
    if (!r.read_pod(data_sz) || !r.read_pod(nblocks) || !r.read_pod(use64)) return false;
    const u32 expected_blocks = entry_count ? ((entry_count + BlockNameArena::kBlockSize - 1u) >> BlockNameArena::kBlockShift) : 0u;
    if (nblocks != expected_blocks) return false;

    ba.raw_data_mut().resize(static_cast<size_t>(data_sz));
    if (data_sz > 0 && !r.read_bytes(ba.raw_data_mut().data(), static_cast<size_t>(data_sz))) return false;

    if (nblocks > 0) {
        if (use64) {
            ba.raw_block_off64_mut().resize(static_cast<size_t>(nblocks) + 1);
            if (!r.read_bytes(ba.raw_block_off64_mut().data(), (static_cast<size_t>(nblocks) + 1) * sizeof(u64))) return false;
        } else {
            ba.raw_block_off32_mut().resize(static_cast<size_t>(nblocks) + 1);
            if (!r.read_bytes(ba.raw_block_off32_mut().data(), (static_cast<size_t>(nblocks) + 1) * sizeof(u32))) return false;
        }
        ba.raw_block_bloom_mut().resize(nblocks);
        if (!r.read_bytes(ba.raw_block_bloom_mut().data(), static_cast<size_t>(nblocks) * sizeof(Bloom256))) return false;
    }
    ba.set_entry_count(entry_count);
    return true;
}

void write_pinyin_index_v3(BinWriter& w, const PinyinIndex& py) {
    const u32 cnt = py.count();
    w.write_pod(cnt);
    if (cnt > 0) {
        w.write_bytes(py.entry_ids().data(), cnt * sizeof(u32));
        w.write_bytes(py.char_masks().data(), cnt * sizeof(u32));
    }
}

bool read_pinyin_index_v3(FileSeqReader& r, PinyinIndex& py) {
    py.clear();
    u32 cnt = 0;
    if (!r.read_pod(cnt)) return false;
    if (cnt > 0) {
        py.entry_ids_mut().resize(cnt);
        py.char_masks_mut().resize(cnt);
        if (!r.read_bytes(py.entry_ids_mut().data(), cnt * sizeof(u32))) return false;
        if (!r.read_bytes(py.char_masks_mut().data(), cnt * sizeof(u32))) return false;
    }
    py.set_sorted_count(cnt);
    return true;
}

void write_compact_ctime(BinWriter& w, const CompactCtimeColumn& c) {
    const u32 bc = c.base_count;
    const u32 dc = static_cast<u32>(c.diff_vals.size());
    w.write_pod(bc);
    w.write_pod(dc);
    const size_t nwords = (static_cast<size_t>(bc) + 63u) >> 6;
    if (nwords > 0) {
        w.write_bytes(c.diff_bits.data(), nwords * sizeof(u64));
        w.write_bytes(c.rank_prefix.data(), nwords * sizeof(u32));
    }
    if (dc > 0) w.write_bytes(c.diff_vals.data(), dc * sizeof(u32));
    w.write_overflow_map(c.overflow);
}

bool read_compact_ctime(FileSeqReader& r, u32 expected_count, CompactCtimeColumn& c) {
    c.clear();
    u32 bc = 0, dc = 0;
    if (!r.read_pod(bc) || !r.read_pod(dc) || bc != expected_count) return false;
    c.base_count = bc;
    const size_t nwords = (static_cast<size_t>(bc) + 63u) >> 6;
    if (nwords > 0) {
        c.diff_bits.resize(nwords);
        c.rank_prefix.resize(nwords);
        if (!r.read_bytes(c.diff_bits.data(), nwords * sizeof(u64))) return false;
        if (!r.read_bytes(c.rank_prefix.data(), nwords * sizeof(u32))) return false;
    }
    if (dc > 0) {
        c.diff_vals.resize(dc);
        if (!r.read_bytes(c.diff_vals.data(), dc * sizeof(u32))) return false;
    }
    return r.read_overflow_map(c.overflow);
}

void write_compact_ext(BinWriter& w, const CompactExtColumn& e, u32 file_count) {
    if (file_count > 0) w.write_bytes(e.ext_id8.data(), file_count * sizeof(u8));
    const u32 rc = static_cast<u32>(e.rare_ids.size());
    w.write_pod(rc);
    if (rc > 0) {
        w.write_bytes(e.rare_ids.data(), rc * sizeof(u32));
        w.write_bytes(e.rare_exts.data(), rc * sizeof(u16));
    }
}

bool read_compact_ext(FileSeqReader& r, u32 file_count, CompactExtColumn& e, size_t live_pad) {
    e.clear();
    if (file_count > 0) {
        e.ext_id8.reserve(static_cast<size_t>(file_count) + live_pad);
        e.ext_id8.resize(file_count);
        if (!r.read_bytes(e.ext_id8.data(), file_count * sizeof(u8))) return false;
    }
    u32 rc = 0;
    if (!r.read_pod(rc)) return false;
    if (rc > 0) {
        e.rare_ids.resize(rc);
        e.rare_exts.resize(rc);
        if (!r.read_bytes(e.rare_ids.data(), rc * sizeof(u32))) return false;
        if (!r.read_bytes(e.rare_exts.data(), rc * sizeof(u16))) return false;
    }
    return true;
}

void write_compact_size(BinWriter& w, const CompactSizeColumn& s, u32 file_count) {
    if (file_count > 0) w.write_bytes(s.size16.data(), file_count * sizeof(u16));
    const u32 lc = static_cast<u32>(s.large_vals.size());
    w.write_pod(lc);
    const size_t nwords = (static_cast<size_t>(file_count) + 63u) >> 6;
    if (nwords > 0) {
        w.write_bytes(s.large_bits.data(), nwords * sizeof(u64));
        w.write_bytes(s.large_rank.data(), nwords * sizeof(u32));
    }
    if (lc > 0) w.write_bytes(s.large_vals.data(), lc * sizeof(u32));
    w.write_overflow_map(s.overflow64);
}

bool read_compact_size(FileSeqReader& r, u32 file_count, CompactSizeColumn& s, size_t live_pad) {
    s.clear();
    s.base_count = file_count;
    if (file_count > 0) {
        s.size16.reserve(static_cast<size_t>(file_count) + live_pad);
        s.size16.resize(file_count);
        if (!r.read_bytes(s.size16.data(), file_count * sizeof(u16))) return false;
    }
    u32 lc = 0;
    if (!r.read_pod(lc)) return false;
    const size_t nwords = (static_cast<size_t>(file_count) + 63u) >> 6;
    if (nwords > 0) {
        s.large_bits.resize(nwords);
        s.large_rank.resize(nwords);
        if (!r.read_bytes(s.large_bits.data(), nwords * sizeof(u64))) return false;
        if (!r.read_bytes(s.large_rank.data(), nwords * sizeof(u32))) return false;
    }
    if (lc > 0) {
        s.large_vals.resize(lc);
        if (!r.read_bytes(s.large_vals.data(), lc * sizeof(u32))) return false;
    }
    return r.read_overflow_map(s.overflow64);
}

// --- Legacy v2/v3 BlockNameArena decoder + parallel v4 upgrader ---

struct LegacyBlockArena {
    std::vector<u8>  data;
    std::vector<u64> block_off;
    u32              count = 0;
    u32              nblocks = 0;

    static inline u32 read_len(const u8*& p) noexcept {
        const u8 b0 = *p++;
        if (b0 < 0xFFu) return b0;
        const u32 lo = p[0], hi = p[1];
        p += 2;
        return lo | (hi << 8);
    }

    template <typename Fn>
    void for_each_in_block(u32 b, Fn&& fn) const {
        const u32 base_idx = b << BlockNameArena::kBlockShift;
        if (base_idx >= count) return;
        const u32 n = std::min<u32>(BlockNameArena::kBlockSize, count - base_idx);
        const u8* p = data.data() + block_off[b];

        char stack_buf[1024];
        std::string heap_buf;
        bool use_heap = false;
        u32 cur_len = read_len(p);

        if (cur_len <= sizeof(stack_buf)) {
            if (cur_len > 0) std::memcpy(stack_buf, p, cur_len);
            p += cur_len;
            fn(base_idx, std::string_view(stack_buf, cur_len));
        } else {
            use_heap = true;
            heap_buf.assign(reinterpret_cast<const char*>(p), cur_len);
            p += cur_len;
            fn(base_idx, std::string_view(heap_buf));
        }

        for (u32 s = 1; s < n; ++s) {
            const u32 sh = *p++;
            const u32 slen = read_len(p);
            const u32 total = sh + slen;
            if (!use_heap && total <= sizeof(stack_buf)) {
                if (slen > 0) std::memcpy(stack_buf + sh, p, slen);
                p += slen;
                cur_len = total;
                fn(base_idx + s, std::string_view(stack_buf, cur_len));
            } else {
                if (!use_heap) {
                    heap_buf.assign(stack_buf, std::min<u32>(cur_len, sh));
                    use_heap = true;
                }
                heap_buf.resize(total);
                if (slen > 0) std::memcpy(heap_buf.data() + sh, p, slen);
                p += slen;
                fn(base_idx + s, std::string_view(heap_buf));
            }
        }
    }
};

bool read_legacy_block_arena(FileSeqReader& r, u32 entry_count, LegacyBlockArena& out) {
    u64 data_sz = 0;
    u32 nblocks = 0;
    if (!r.read_pod(data_sz) || !r.read_pod(nblocks)) return false;
    const u32 expected_blocks = entry_count ? ((entry_count + BlockNameArena::kBlockSize - 1u) >> BlockNameArena::kBlockShift) : 0u;
    if (nblocks != expected_blocks) return false;
    out.count = entry_count;
    out.nblocks = nblocks;
    out.data.resize(static_cast<size_t>(data_sz));
    if (data_sz > 0 && !r.read_bytes(out.data.data(), static_cast<size_t>(data_sz))) return false;
    if (nblocks > 0) {
        out.block_off.resize(static_cast<size_t>(nblocks) + 1);
        if (!r.read_bytes(out.block_off.data(), (static_cast<size_t>(nblocks) + 1) * sizeof(u64))) return false;
        // Skip legacy Bloom256 bytes (rebuilt with Domain-Partitioned Bloom256!)
        if (!r.skip_bytes(static_cast<size_t>(nblocks) * sizeof(Bloom256))) return false;
    }
    return true;
}

template <typename ExtGetter>
void upgrade_legacy_arena_parallel(const LegacyBlockArena& legacy, ExtGetter&& get_ext,
                                   BlockNameArena& out_arena, PinyinIndex* rebuild_pinyin) {
    out_arena.clear();
    if (rebuild_pinyin) rebuild_pinyin->clear();
    if (legacy.count == 0) return;

    auto& pool = ThreadPool::global();
    const u32 total_blocks = legacy.nblocks;
    const u32 nthreads = (total_blocks >= 512) ? std::min<u32>(pool.thread_count(), total_blocks / 256) : 1u;

    if (nthreads <= 1) {
        BlockNameArena::Builder bld;
        bld.reserve(legacy.count);
        for (u32 b = 0; b < total_blocks; ++b) {
            legacy.for_each_in_block(b, [&](u32 idx, std::string_view nm) {
                bld.append(nm, get_ext(idx));
                if (rebuild_pinyin) {
                    if (const u32 m = compute_pinyin_char_mask(nm); m != 0) rebuild_pinyin->append_sorted(idx, m);
                }
            });
        }
        bld.finish(out_arena);
        out_arena.shrink_to_fit();
        if (rebuild_pinyin) rebuild_pinyin->shrink_to_fit();
        return;
    }

    struct PyChunk { std::vector<u32> ids, masks; };
    std::vector<BlockNameArena::Builder> builders(nthreads);
    std::vector<PyChunk> py_chunks(rebuild_pinyin ? nthreads : 0);

    pool.parallel_for(nthreads, 1, [&](u32, size_t tb, size_t te) {
        for (size_t t = tb; t < te; ++t) {
            const u32 b0 = static_cast<u32>((static_cast<u64>(total_blocks) * t) / nthreads);
            const u32 b1 = static_cast<u32>((static_cast<u64>(total_blocks) * (t + 1)) / nthreads);
            if (b0 >= b1) continue;
            auto& bld = builders[t];
            bld.reserve((b1 - b0) << BlockNameArena::kBlockShift);
            for (u32 b = b0; b < b1; ++b) {
                legacy.for_each_in_block(b, [&](u32 idx, std::string_view nm) {
                    bld.append(nm, get_ext(idx));
                    if (rebuild_pinyin) {
                        if (const u32 m = compute_pinyin_char_mask(nm); m != 0) {
                            py_chunks[t].ids.push_back(idx);
                            py_chunks[t].masks.push_back(m);
                        }
                    }
                });
            }
        }
    });

    BlockNameArena::merge_builders(builders, out_arena);
    out_arena.shrink_to_fit();
    if (rebuild_pinyin) {
        for (auto& pc : py_chunks) {
            for (size_t k = 0; k < pc.ids.size(); ++k) rebuild_pinyin->append_sorted(pc.ids[k], pc.masks[k]);
            std::vector<u32>().swap(pc.ids);
            std::vector<u32>().swap(pc.masks);
        }
        rebuild_pinyin->shrink_to_fit();
    }
}

bool skip_v2_pinyin(FileSeqReader& r) {
    u32 cnt = 0, arena_sz = 0;
    if (!r.read_pod(cnt) || !r.read_pod(arena_sz)) return false;
    if (arena_sz > 0 && !r.skip_bytes(arena_sz)) return false;
    if (cnt > 0 && !r.skip_bytes(static_cast<size_t>(cnt) * (sizeof(u32) + sizeof(u32) + sizeof(u16)))) return false;
    return true;
}

bool load_v2_v3_migrated(HANDLE h, u64 file_size, const DbHeader& hdr, FileDatabase& db) {
    const bool is_v2 = (hdr.version == DbPersistence::kVersionV2);
    FileSeqReader r(h, file_size - sizeof(hdr));
    bool ok = true;

    std::vector<VolumeInfo> vols(hdr.vol_count);
    for (u32 i = 0; i < hdr.vol_count && ok; ++i) {
        u16 dl = 0;
        u8 flags = 0;
        ok = r.read_pod(vols[i].volume_id) &&
             r.read_pod(dl) &&
             r.read_str(vols[i].root_path) &&
             r.read_str(vols[i].fs_name) &&
             r.read_pod(vols[i].usn_journal_id) &&
             r.read_pod(vols[i].next_usn) &&
             r.read_pod(flags);
        vols[i].drive_letter = static_cast<wchar_t>(dl);
        vols[i].is_ntfs      = (flags & 1u) != 0;
        vols[i].used_raw_mft = (flags & 2u) != 0;
    }

    std::vector<std::string> exts_vec(hdr.ext_count);
    for (u32 i = 0; i < hdr.ext_count && ok; ++i) ok = r.read_str(exts_vec[i]);
    if (!ok) return false;

    ExtInterner new_exts;
    new_exts.restore(std::move(exts_vec));

    // --- 1. Load & upgrade DirTable ---
    DirTable dirs;
    {
        LegacyBlockArena leg_dirs;
        ok = read_legacy_block_arena(r, hdr.dir_count, leg_dirs);
        if (ok) {
            if (is_v2) ok = skip_v2_pinyin(r);
            else ok = read_pinyin_index_v3(r, dirs.pinyin);
        }
        std::vector<u32> old_ct32;
        std::unordered_map<u32, u64> old_ct_ov;
        if (ok && hdr.dir_count > 0) {
            constexpr size_t kLivePad = 4096;
            dirs.parent_dir.reserve(hdr.dir_count + kLivePad);
            dirs.mtime32.reserve(hdr.dir_count + kLivePad);
            dirs.flags.reserve(hdr.dir_count + kLivePad);
            dirs.parent_dir.resize(hdr.dir_count);
            dirs.mtime32.resize(hdr.dir_count);
            dirs.flags.resize(hdr.dir_count);
            old_ct32.resize(hdr.dir_count);
            ok = r.read_bytes(dirs.parent_dir.data(), hdr.dir_count * sizeof(u32)) &&
                 r.read_bytes(dirs.mtime32.data(),    hdr.dir_count * sizeof(u32)) &&
                 r.read_bytes(old_ct32.data(),        hdr.dir_count * sizeof(u32)) &&
                 r.read_bytes(dirs.flags.data(),      hdr.dir_count * sizeof(u16));
            if (ok && (hdr.flags & 2u)) {
                dirs.frn32.reserve(hdr.dir_count + kLivePad);
                dirs.frn32.resize(hdr.dir_count);
                ok = r.read_bytes(dirs.frn32.data(),  hdr.dir_count * sizeof(u32));
            }
        }
        if (ok) {
            ok = r.read_overflow_map(dirs.mtime_overflow) &&
                 r.read_overflow_map(old_ct_ov) &&
                 r.read_overflow_map(dirs.frn_overflow);
        }
        if (!ok) return false;

        upgrade_legacy_arena_parallel(leg_dirs, NoExtLookup{}, dirs.base_names, is_v2 ? &dirs.pinyin : nullptr);
        std::vector<u8>().swap(leg_dirs.data);
        std::vector<u64>().swap(leg_dirs.block_off);

        dirs.ctime.build_from_getters(
            hdr.dir_count,
            [&](u32 i) noexcept { return old_ct32[i]; },
            [&](u32 i) noexcept {
                auto it = old_ct_ov.find(i);
                return it != old_ct_ov.end() ? it->second : 0ULL;
            },
            dirs.mtime32.data());
    }

    // --- 2. Load & upgrade FileTable ---
    FileTable files;
    {
        LegacyBlockArena leg_files;
        ok = read_legacy_block_arena(r, hdr.file_count, leg_files);
        if (ok) {
            if (is_v2) ok = skip_v2_pinyin(r);
            else ok = read_pinyin_index_v3(r, files.pinyin);
        }
        const u32 nf = hdr.file_count;
        std::vector<u32> old_pdir(nf), old_sz32(nf), old_ct32(nf);
        std::vector<u16> old_ext(nf), old_fl(nf);
        std::unordered_map<u32, u64> old_sz_ov, old_ct_ov;

        if (ok && nf > 0) {
            constexpr size_t kLivePad = 8192;
            files.mtime32.reserve(nf + kLivePad);
            files.mtime32.resize(nf);
            ok = r.read_bytes(old_pdir.data(),      nf * sizeof(u32)) &&
                 r.read_bytes(old_ext.data(),       nf * sizeof(u16)) &&
                 r.read_bytes(old_sz32.data(),      nf * sizeof(u32)) &&
                 r.read_bytes(files.mtime32.data(), nf * sizeof(u32)) &&
                 r.read_bytes(old_ct32.data(),      nf * sizeof(u32)) &&
                 r.read_bytes(old_fl.data(),        nf * sizeof(u16));
            if (ok && (hdr.flags & 4u)) {
                files.frn32.reserve(nf + kLivePad);
                files.frn32.resize(nf);
                ok = r.read_bytes(files.frn32.data(), nf * sizeof(u32));
            }
        }
        if (ok) {
            ok = r.read_overflow_map(old_sz_ov) &&
                 r.read_overflow_map(files.mtime_overflow) &&
                 r.read_overflow_map(old_ct_ov) &&
                 r.read_overflow_map(files.frn_overflow);
        }
        if (!ok) return false;

        // Frequency-sort extensions so top 254 fit in u8 ext_id8!
        std::vector<u32> ext_counts(new_exts.count(), 0u);
        for (u32 i = 0; i < nf; ++i) {
            const u16 e = old_ext[i];
            if (e < ext_counts.size()) ++ext_counts[e];
        }
        const std::vector<u16> ext_remap = FileDatabase::reorder_exts_by_frequency(new_exts, ext_counts);
        std::vector<u32>().swap(ext_counts);

        // Upgrade FileTable BlockNameArena (ext stripping + chop-nibble + partitioned Bloom256!)
        upgrade_legacy_arena_parallel(
            leg_files,
            [&](u32 idx) noexcept -> std::string_view {
                return new_exts.name(ext_remap[old_ext[idx]]);
            },
            files.base_names,
            is_v2 ? &files.pinyin : nullptr);
        std::vector<u8>().swap(leg_files.data);
        std::vector<u64>().swap(leg_files.block_off);

        // Pack parent_and_flags (u32)
        const bool need_parent_hi = (hdr.dir_count >= kFileParentInvalid24);
        files.parent_and_flags.reserve(static_cast<size_t>(nf) + 8192);
        files.parent_and_flags.resize(nf);
        if (need_parent_hi) {
            files.parent_dir_hi.reserve(static_cast<size_t>(nf) + 8192);
            files.parent_dir_hi.resize(nf);
        }
        for (u32 i = 0; i < nf; ++i) {
            const u32 p = old_pdir[i];
            files.parent_and_flags[i] = pack_file_pf(p, unpack_entry_alive(old_fl[i]), unpack_entry_attrs(old_fl[i]));
            if (need_parent_hi) files.parent_dir_hi[i] = (p == kInvalidId) ? 0xFFu : static_cast<u8>(p >> 24);
        }
        std::vector<u32>().swap(old_pdir);
        std::vector<u16>().swap(old_fl);

        // Pack CompactExtColumn
        files.exts.build_from_getter(nf, [&](u32 i) noexcept { return ext_remap[old_ext[i]]; }, 8192);
        std::vector<u16>().swap(old_ext);

        // Pack CompactSizeColumn
        files.sizes.build_from_getter(
            nf,
            [&](u32 i) noexcept -> u64 {
                const u32 v = old_sz32[i];
                if (v != kCompactOverflow32) return static_cast<u64>(v);
                auto it = old_sz_ov.find(i);
                return it != old_sz_ov.end() ? it->second : 0ULL;
            },
            8192);
        std::vector<u32>().swap(old_sz32);
        old_sz_ov.clear();

        // Pack CompactCtimeColumn
        files.ctime.build_from_getters(
            nf,
            [&](u32 i) noexcept { return old_ct32[i]; },
            [&](u32 i) noexcept {
                auto it = old_ct_ov.find(i);
                return it != old_ct_ov.end() ? it->second : 0ULL;
            },
            files.mtime32.data());
    }

    u32 live_d = 0, live_f = 0;
    for (u32 i = 0; i < hdr.dir_count; ++i) {
        if (dirs.is_alive(i)) ++live_d;
        else dirs.dead_base_ids.push_back(i);
    }
    for (u32 i = 0; i < hdr.file_count; ++i) {
        if (files.is_alive(i)) ++live_f;
        else files.dead_base_ids.push_back(i);
    }

    std::unique_lock<std::shared_mutex> lk(db.mutex());
    db.volumes_mut() = std::move(vols);
    db.exts_mut()    = std::move(new_exts);
    db.dirs_mut()    = std::move(dirs);
    db.files_mut()   = std::move(files);
    db.finalize_after_load(live_d, live_f, (hdr.flags & 1u) != 0);
    return true;
}

// Legacy v1 migration loader -> builds compact v4 tables cleanly!
bool load_v1_migrated(HANDLE h, u64 file_size, FileDatabase& db) {
    init_pinyin_table();

    HANDLE hmap = CreateFileMappingW(h, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (!hmap) return false;
    const auto* view = static_cast<const u8*>(MapViewOfFile(hmap, FILE_MAP_READ, 0, 0, 0));
    if (!view) { CloseHandle(hmap); return false; }

    MemReader r(view, static_cast<size_t>(file_size));
    DbHeader hdr{};
    bool ok = r.read_pod(hdr) && hdr.magic == DbPersistence::kMagic && hdr.version == DbPersistence::kVersionV1;

    std::vector<VolumeInfo> vols;
    std::vector<std::string> exts;
    bool keep_frns = false;

    if (ok) {
        vols.resize(hdr.vol_count);
        for (u32 i = 0; i < hdr.vol_count && ok; ++i) {
            u16 dl = 0;
            u8 flags = 0;
            ok = r.read_pod(vols[i].volume_id) &&
                 r.read_pod(dl) &&
                 r.read_str(vols[i].root_path) &&
                 r.read_str(vols[i].fs_name) &&
                 r.read_pod(vols[i].usn_journal_id) &&
                 r.read_pod(vols[i].next_usn) &&
                 r.read_pod(flags);
            vols[i].drive_letter = static_cast<wchar_t>(dl);
            vols[i].is_ntfs      = (flags & 1u) != 0;
            vols[i].used_raw_mft = (flags & 2u) != 0;
            if (vols[i].usn_journal_id != 0 || vols[i].used_raw_mft) keep_frns = true;
        }
        if (static_cast<u64>(hdr.dir_count) + hdr.file_count < 100000) keep_frns = true;
    }

    if (ok) {
        exts.resize(hdr.ext_count);
        for (u32 i = 0; i < hdr.ext_count && ok; ++i) ok = r.read_str(exts[i]);
    }

    auto decode_v1_names = [&](u32 n, BlockNameArena& base_out, StringArena& delta_out,
                               std::vector<u32>& delta_off, std::vector<u16>& delta_len,
                               PinyinIndex& py_out) -> bool {
        base_out.clear();
        delta_out.clear();
        delta_off.clear();
        delta_len.clear();
        py_out.clear();
        if (n == 0) return true;

        BlockNameArena::Builder bld;
        bld.reserve(n);
        std::string prev, cur;
        prev.reserve(256);
        cur.reserve(256);
        bool in_tail = false;

        for (u32 i = 0; i < n; ++i) {
            u8 sh = 0;
            u16 slen = 0;
            if (!r.read_pod(sh) || !r.read_pod(slen)) return false;
            if (sh > prev.size() || slen > r.remaining()) return false;

            cur.assign(prev.data(), sh);
            if (slen > 0) {
                cur.append(reinterpret_cast<const char*>(r.cur()), slen);
                r.advance(slen);
            }

            if (!in_tail && i > 0 && compare_nocase_ascii(prev, cur) > 0) {
                in_tail = true;
            }
            if (!in_tail) {
                bld.append(cur);
            } else {
                delta_off.push_back(delta_out.append(cur));
                delta_len.push_back(static_cast<u16>(cur.size()));
            }
            if (const u32 mask = compute_pinyin_char_mask(cur); mask != 0) {
                py_out.append_sorted(i, mask);
            }
            prev.swap(cur);
        }
        bld.finish(base_out);
        base_out.shrink_to_fit();
        py_out.shrink_to_fit();
        return true;
    };

    DirTable dirs;
    FileTable files;
    u32 live_d = 0, live_f = 0;

    if (ok) {
        ok = decode_v1_names(hdr.dir_count, dirs.base_names, dirs.delta_names,
                             dirs.delta_name_off, dirs.delta_name_len, dirs.pinyin);
        if (ok && hdr.dir_count > 0) {
            const u32 nd = hdr.dir_count;
            dirs.parent_dir.reserve(nd + 4096);
            dirs.mtime32.reserve(nd + 4096);
            dirs.flags.reserve(nd + 4096);
            if (keep_frns) dirs.frn32.reserve(nd + 4096);
            dirs.parent_dir.resize(nd);
            dirs.mtime32.resize(nd);
            dirs.flags.resize(nd);
            if (keep_frns) dirs.frn32.resize(nd);

            ok = r.read_bytes(dirs.parent_dir.data(), nd * sizeof(u32));
            if (ok) {
                if (r.remaining() < static_cast<size_t>(nd) * (8 + 8 + 4 + 8 + 1)) ok = false;
                else {
                    const u64* mt_ptr = reinterpret_cast<const u64*>(r.cur()); r.advance(nd * sizeof(u64));
                    const u64* ct_ptr = reinterpret_cast<const u64*>(r.cur()); r.advance(nd * sizeof(u64));
                    const u32* av_ptr = reinterpret_cast<const u32*>(r.cur()); r.advance(nd * sizeof(u32));
                    const u64* fr_ptr = reinterpret_cast<const u64*>(r.cur()); r.advance(nd * sizeof(u64));
                    const u8*  al_ptr = r.cur();                               r.advance(nd * sizeof(u8));

                    const u32 bc = dirs.base_count();
                    for (u32 i = 0; i < nd; ++i) {
                        const bool al = (al_ptr[i] != 0);
                        if (al) ++live_d;
                        else if (i < bc) dirs.dead_base_ids.push_back(i);

                        dirs.flags[i] = pack_entry_flags(al, unpack_vol(av_ptr[i]), unpack_attrs(av_ptr[i]));
                        const u32 mt = pack_filetime32(mt_ptr[i]);
                        dirs.mtime32[i] = mt;
                        if (mt == kCompactOverflow32) dirs.mtime_overflow[i] = mt_ptr[i];
                        if (keep_frns) {
                            const u64 f = fr_ptr[i];
                            if (f < kCompactOverflow32) dirs.frn32[i] = static_cast<u32>(f);
                            else { dirs.frn32[i] = kCompactOverflow32; dirs.frn_overflow[i] = f; }
                        }
                    }
                    dirs.ctime.build_from_u64(bc, ct_ptr, dirs.mtime32.data());
                    for (u32 i = bc; i < nd; ++i) dirs.ctime.push_delta(i, ct_ptr[i]);
                }
            }
        }
    }

    if (ok) {
        ok = decode_v1_names(hdr.file_count, files.base_names, files.delta_names,
                             files.delta_name_off, files.delta_name_len, files.pinyin);
        if (ok && hdr.file_count > 0) {
            const u32 nf = hdr.file_count;
            std::vector<u32> tmp_pdir(nf);
            std::vector<u16> tmp_ext(nf);
            ok = r.read_bytes(tmp_pdir.data(), nf * sizeof(u32)) &&
                 r.read_bytes(tmp_ext.data(),  nf * sizeof(u16));
            if (ok) {
                if (r.remaining() < static_cast<size_t>(nf) * (8 + 8 + 8 + 4 + 8 + 1)) ok = false;
                else {
                    const u64* sz_ptr = reinterpret_cast<const u64*>(r.cur()); r.advance(nf * sizeof(u64));
                    const u64* mt_ptr = reinterpret_cast<const u64*>(r.cur()); r.advance(nf * sizeof(u64));
                    const u64* ct_ptr = reinterpret_cast<const u64*>(r.cur()); r.advance(nf * sizeof(u64));
                    const u32* av_ptr = reinterpret_cast<const u32*>(r.cur()); r.advance(nf * sizeof(u32));
                    const u64* fr_ptr = reinterpret_cast<const u64*>(r.cur()); r.advance(nf * sizeof(u64));
                    const u8*  al_ptr = r.cur();                               r.advance(nf * sizeof(u8));

                    const bool need_parent_hi = (hdr.dir_count >= kFileParentInvalid24);
                    files.parent_and_flags.reserve(nf + 8192);
                    files.mtime32.reserve(nf + 8192);
                    files.parent_and_flags.resize(nf);
                    files.mtime32.resize(nf);
                    if (need_parent_hi) {
                        files.parent_dir_hi.reserve(nf + 8192);
                        files.parent_dir_hi.resize(nf);
                    }
                    if (keep_frns) {
                        files.frn32.reserve(nf + 8192);
                        files.frn32.resize(nf);
                    }

                    const u32 bc = files.base_count();
                    for (u32 i = 0; i < nf; ++i) {
                        const bool al = (al_ptr[i] != 0);
                        if (al) ++live_f;
                        else if (i < bc) files.dead_base_ids.push_back(i);

                        files.parent_and_flags[i] = pack_file_pf(tmp_pdir[i], al, unpack_attrs(av_ptr[i]));
                        if (need_parent_hi) files.parent_dir_hi[i] = (tmp_pdir[i] == kInvalidId) ? 0xFFu : static_cast<u8>(tmp_pdir[i] >> 24);
                        const u32 mt = pack_filetime32(mt_ptr[i]);
                        files.mtime32[i] = mt;
                        if (mt == kCompactOverflow32) files.mtime_overflow[i] = mt_ptr[i];
                        if (keep_frns) {
                            const u64 f = fr_ptr[i];
                            if (f < kCompactOverflow32) files.frn32[i] = static_cast<u32>(f);
                            else { files.frn32[i] = kCompactOverflow32; files.frn_overflow[i] = f; }
                        }
                    }
                    files.exts.build_from_getter(nf, [&](u32 i) noexcept { return tmp_ext[i]; }, 8192);
                    files.sizes.build_from_getter(bc, [&](u32 i) noexcept { return sz_ptr[i]; }, 8192);
                    for (u32 i = bc; i < nf; ++i) files.sizes.push_delta(i, sz_ptr[i]);
                    files.ctime.build_from_u64(bc, ct_ptr, files.mtime32.data());
                    for (u32 i = bc; i < nf; ++i) files.ctime.push_delta(i, ct_ptr[i]);
                }
            }
        }
    }

    UnmapViewOfFile(view);
    CloseHandle(hmap);
    if (!ok) return false;

    {
        std::unique_lock<std::shared_mutex> lk(db.mutex());
        db.volumes_mut() = std::move(vols);
        db.exts_mut().restore(std::move(exts));
        db.dirs_mut()  = std::move(dirs);
        db.files_mut() = std::move(files);
        db.finalize_after_load(live_d, live_f, true);
    }

    // Compact to frequency-sort extensions and strip `.ext` cleanly into full v4 format!
    db.compact();
    return true;
}

} // namespace

std::wstring DbPersistence::default_db_path() {
    wchar_t* appdata = nullptr;
    std::wstring dir;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &appdata)) && appdata) {
        dir = std::wstring(appdata) + L"\\HyperSearch";
        CoTaskMemFree(appdata);
    } else {
        wchar_t exe[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        dir = exe;
        const size_t slash = dir.rfind(L'\\');
        if (slash != std::wstring::npos) dir.resize(slash);
    }
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir + L"\\hypersearch.db";
}

bool DbPersistence::save(FileDatabase& db, const std::wstring& path) {
    if (db.needs_compaction()) {
        db.compact();
    }

    std::shared_lock<std::shared_mutex> lk(db.mutex());

    const std::wstring tmp_path = path + L".tmp";
    HANDLE h = CreateFileW(tmp_path.c_str(), GENERIC_WRITE, 0, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;

    const auto& dirs  = db.dirs();
    const auto& files = db.files();
    const auto& vols  = db.volumes();
    const auto& exts  = db.exts().all();

    const bool has_parent_hi = !files.parent_dir_hi.empty();
    DbHeader hdr{};
    hdr.magic      = kMagic;
    hdr.version    = kVersion;
    hdr.vol_count  = static_cast<u32>(vols.size());
    hdr.ext_count  = static_cast<u32>(exts.size());
    hdr.dir_count  = dirs.size();
    hdr.file_count = files.size();
    hdr.flags      = (db.is_base_sorted() ? 1u : 0u) |
                     (dirs.has_frn()      ? 2u : 0u) |
                     (files.has_frn()     ? 4u : 0u) |
                     (has_parent_hi       ? 8u : 0u);

    bool ok = false;
    {
        BinWriter w(h);
        w.write_pod(hdr);

        for (const auto& v : vols) {
            w.write_pod(v.volume_id);
            const u16 dl = static_cast<u16>(v.drive_letter);
            w.write_pod(dl);
            w.write_str(v.root_path);
            w.write_str(v.fs_name);
            w.write_pod(v.usn_journal_id);
            w.write_pod(v.next_usn);
            const u8 flags = (v.is_ntfs ? 1u : 0u) | (v.used_raw_mft ? 2u : 0u);
            w.write_pod(flags);
        }

        for (const auto& e : exts) {
            w.write_str(e);
        }

        // DirTable (v4 zero-decode direct write)
        write_block_arena_v4(w, dirs.base_names);
        write_pinyin_index_v3(w, dirs.pinyin);
        if (hdr.dir_count > 0) {
            w.write_bytes(dirs.parent_dir.data(), hdr.dir_count * sizeof(u32));
            w.write_bytes(dirs.mtime32.data(),    hdr.dir_count * sizeof(u32));
            w.write_bytes(dirs.flags.data(),      hdr.dir_count * sizeof(u16));
            if (dirs.has_frn()) {
                w.write_bytes(dirs.frn32.data(),  hdr.dir_count * sizeof(u32));
            }
        }
        write_compact_ctime(w, dirs.ctime);
        w.write_overflow_map(dirs.mtime_overflow);
        w.write_overflow_map(dirs.frn_overflow);

        // FileTable (v4 zero-decode direct write)
        write_block_arena_v4(w, files.base_names);
        write_pinyin_index_v3(w, files.pinyin);
        if (hdr.file_count > 0) {
            w.write_bytes(files.parent_and_flags.data(), hdr.file_count * sizeof(u32));
            if (has_parent_hi) {
                w.write_bytes(files.parent_dir_hi.data(), hdr.file_count * sizeof(u8));
            }
            w.write_bytes(files.mtime32.data(), hdr.file_count * sizeof(u32));
            if (files.has_frn()) {
                w.write_bytes(files.frn32.data(), hdr.file_count * sizeof(u32));
            }
        }
        write_compact_ext(w, files.exts, hdr.file_count);
        write_compact_size(w, files.sizes, hdr.file_count);
        write_compact_ctime(w, files.ctime);
        w.write_overflow_map(files.mtime_overflow);
        w.write_overflow_map(files.frn_overflow);

        ok = w.flush() && w.ok();
    }

    CloseHandle(h);
    if (!ok) {
        DeleteFileW(tmp_path.c_str());
        return false;
    }

    return MoveFileExW(tmp_path.c_str(), path.c_str(),
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
}

bool DbPersistence::load(FileDatabase& db, const std::wstring& path, bool* out_migrated) {
    if (out_migrated) *out_migrated = false;
    init_pinyin_table();

    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;

    LARGE_INTEGER fsz{};
    if (!GetFileSizeEx(h, &fsz) || fsz.QuadPart < static_cast<LONGLONG>(sizeof(DbHeader))) {
        CloseHandle(h);
        return false;
    }

    DbHeader hdr{};
    DWORD got = 0;
    if (!ReadFile(h, &hdr, sizeof(hdr), &got, nullptr) || got != sizeof(hdr) || hdr.magic != kMagic) {
        CloseHandle(h);
        return false;
    }

    if (hdr.version == kVersionV1) {
        const bool ok = load_v1_migrated(h, static_cast<u64>(fsz.QuadPart), db);
        CloseHandle(h);
        if (ok && out_migrated) *out_migrated = true;
        return ok;
    }

    if (hdr.version == kVersionV2 || hdr.version == kVersionV3) {
        const bool ok = load_v2_v3_migrated(h, static_cast<u64>(fsz.QuadPart), hdr, db);
        CloseHandle(h);
        if (ok && out_migrated) *out_migrated = true;
        return ok;
    }

    if (hdr.version != kVersion) {
        CloseHandle(h);
        return false;
    }

    // Ultra-fast v4 direct zero-decode bulk load!
    FileSeqReader r(h, static_cast<u64>(fsz.QuadPart) - sizeof(hdr));
    bool ok = true;

    std::vector<VolumeInfo> vols(hdr.vol_count);
    for (u32 i = 0; i < hdr.vol_count && ok; ++i) {
        u16 dl = 0;
        u8 flags = 0;
        ok = r.read_pod(vols[i].volume_id) &&
             r.read_pod(dl) &&
             r.read_str(vols[i].root_path) &&
             r.read_str(vols[i].fs_name) &&
             r.read_pod(vols[i].usn_journal_id) &&
             r.read_pod(vols[i].next_usn) &&
             r.read_pod(flags);
        vols[i].drive_letter = static_cast<wchar_t>(dl);
        vols[i].is_ntfs      = (flags & 1u) != 0;
        vols[i].used_raw_mft = (flags & 2u) != 0;
    }

    std::vector<std::string> exts(hdr.ext_count);
    for (u32 i = 0; i < hdr.ext_count && ok; ++i) ok = r.read_str(exts[i]);

    DirTable dirs;
    if (ok) {
        ok = read_block_arena_v4(r, hdr.dir_count, dirs.base_names) &&
             read_pinyin_index_v3(r, dirs.pinyin);
        if (ok && hdr.dir_count > 0) {
            constexpr size_t kLivePad = 4096;
            dirs.parent_dir.reserve(hdr.dir_count + kLivePad);
            dirs.mtime32.reserve(hdr.dir_count + kLivePad);
            dirs.flags.reserve(hdr.dir_count + kLivePad);
            dirs.parent_dir.resize(hdr.dir_count);
            dirs.mtime32.resize(hdr.dir_count);
            dirs.flags.resize(hdr.dir_count);
            ok = r.read_bytes(dirs.parent_dir.data(), hdr.dir_count * sizeof(u32)) &&
                 r.read_bytes(dirs.mtime32.data(),    hdr.dir_count * sizeof(u32)) &&
                 r.read_bytes(dirs.flags.data(),      hdr.dir_count * sizeof(u16));
            if (ok && (hdr.flags & 2u)) {
                dirs.frn32.reserve(hdr.dir_count + kLivePad);
                dirs.frn32.resize(hdr.dir_count);
                ok = r.read_bytes(dirs.frn32.data(), hdr.dir_count * sizeof(u32));
            }
        }
        if (ok) {
            ok = read_compact_ctime(r, hdr.dir_count, dirs.ctime) &&
                 r.read_overflow_map(dirs.mtime_overflow) &&
                 r.read_overflow_map(dirs.frn_overflow);
        }
    }

    FileTable files;
    if (ok) {
        ok = read_block_arena_v4(r, hdr.file_count, files.base_names) &&
             read_pinyin_index_v3(r, files.pinyin);
        constexpr size_t kLivePad = 8192;
        if (ok && hdr.file_count > 0) {
            files.parent_and_flags.reserve(hdr.file_count + kLivePad);
            files.mtime32.reserve(hdr.file_count + kLivePad);
            files.parent_and_flags.resize(hdr.file_count);
            files.mtime32.resize(hdr.file_count);
            ok = r.read_bytes(files.parent_and_flags.data(), hdr.file_count * sizeof(u32));
            if (ok && (hdr.flags & 8u)) {
                files.parent_dir_hi.reserve(hdr.file_count + kLivePad);
                files.parent_dir_hi.resize(hdr.file_count);
                ok = r.read_bytes(files.parent_dir_hi.data(), hdr.file_count * sizeof(u8));
            }
            if (ok) ok = r.read_bytes(files.mtime32.data(), hdr.file_count * sizeof(u32));
            if (ok && (hdr.flags & 4u)) {
                files.frn32.reserve(hdr.file_count + kLivePad);
                files.frn32.resize(hdr.file_count);
                ok = r.read_bytes(files.frn32.data(), hdr.file_count * sizeof(u32));
            }
        }
        if (ok) {
            ok = read_compact_ext(r, hdr.file_count, files.exts, kLivePad) &&
                 read_compact_size(r, hdr.file_count, files.sizes, kLivePad) &&
                 read_compact_ctime(r, hdr.file_count, files.ctime) &&
                 r.read_overflow_map(files.mtime_overflow) &&
                 r.read_overflow_map(files.frn_overflow);
        }
    }

    CloseHandle(h);
    if (!ok) return false;

    u32 live_d = 0, live_f = 0;
    for (u32 i = 0; i < hdr.dir_count; ++i) {
        if (dirs.is_alive(i)) ++live_d;
        else dirs.dead_base_ids.push_back(i);
    }
    for (u32 i = 0; i < hdr.file_count; ++i) {
        if (files.is_alive(i)) ++live_f;
        else files.dead_base_ids.push_back(i);
    }

    std::unique_lock<std::shared_mutex> lk(db.mutex());
    db.volumes_mut() = std::move(vols);
    db.exts_mut().restore(std::move(exts));
    db.dirs_mut()  = std::move(dirs);
    db.files_mut() = std::move(files);
    db.finalize_after_load(live_d, live_f, (hdr.flags & 1u) != 0);
    return true;
}

} // namespace hs

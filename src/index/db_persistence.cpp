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

// Direct buffered sequential ReadFile reader for zero-page-fault v2 bulk loading!
class FileSeqReader {
public:
    explicit FileSeqReader(HANDLE h, u64 file_size) : h_(h), remaining_(file_size) {}

    bool read_bytes(void* dst, size_t n) {
        if (n == 0) return true;
        if (n > remaining_) return false;
        auto* out = static_cast<u8*>(dst);
        size_t done = 0;
        // Drain small buffer first
        if (buf_pos_ < buf_len_) {
            const size_t take = std::min(n, buf_len_ - buf_pos_);
            std::memcpy(out, buf_.data() + buf_pos_, take);
            buf_pos_ += take;
            done += take;
        }
        // Large reads go straight into caller vector (ZERO double copy!)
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

// Memory-mapped reader for legacy v1 front-coded migration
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
    u32 flags; // bit 0 = base_sorted, bit 1 = has_dir_frn (v2), bit 2 = has_file_frn (v2)
    u32 reserved;
};

void write_block_arena(BinWriter& w, const BlockNameArena& ba) {
    const u64 data_sz = ba.raw_data().size();
    const u32 nblocks = ba.block_count();
    w.write_pod(data_sz);
    w.write_pod(nblocks);
    if (data_sz > 0) w.write_bytes(ba.raw_data().data(), static_cast<size_t>(data_sz));
    if (nblocks > 0) {
        w.write_bytes(ba.raw_block_off().data(), static_cast<size_t>(nblocks + 1) * sizeof(u64));
        w.write_bytes(ba.raw_block_bloom().data(), static_cast<size_t>(nblocks) * sizeof(Bloom256));
    }
}

bool read_block_arena(FileSeqReader& r, u32 entry_count, BlockNameArena& ba) {
    ba.clear();
    u64 data_sz = 0;
    u32 nblocks = 0;
    if (!r.read_pod(data_sz) || !r.read_pod(nblocks)) return false;
    const u32 expected_blocks = entry_count ? ((entry_count + BlockNameArena::kBlockSize - 1u) >> BlockNameArena::kBlockShift) : 0u;
    if (nblocks != expected_blocks) return false;

    ba.raw_data_mut().resize(static_cast<size_t>(data_sz));
    if (data_sz > 0 && !r.read_bytes(ba.raw_data_mut().data(), static_cast<size_t>(data_sz))) return false;

    if (nblocks > 0) {
        ba.raw_block_off_mut().resize(static_cast<size_t>(nblocks) + 1);
        ba.raw_block_bloom_mut().resize(nblocks);
        if (!r.read_bytes(ba.raw_block_off_mut().data(), (static_cast<size_t>(nblocks) + 1) * sizeof(u64))) return false;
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

bool read_pinyin_index_v2_upgrade(FileSeqReader& r, const BlockNameArena& base_names, PinyinIndex& py) {
    py.clear();
    u32 cnt = 0, arena_sz = 0;
    if (!r.read_pod(cnt) || !r.read_pod(arena_sz)) return false;
    if (arena_sz > 0 && !r.skip_bytes(arena_sz)) return false;
    if (cnt == 0) return true;

    std::vector<u32> ids(cnt);
    if (!r.read_bytes(ids.data(), cnt * sizeof(u32))) return false;
    const size_t skip_meta = static_cast<size_t>(cnt) * (sizeof(u32) + sizeof(u16));
    if (!r.skip_bytes(skip_meta)) return false;

    std::vector<u32> masks(cnt, 0u);
    auto& pool = ThreadPool::global();
    const u32 nthreads = (cnt >= 4096) ? pool.thread_count() : 1u;
    if (nthreads > 1) {
        pool.parallel_for(cnt, 1024, [&](u32, size_t b, size_t e) {
            char buf[1024];
            for (size_t k = b; k < e; ++k) {
                const u32 id = ids[k];
                if (id < base_names.entry_count()) {
                    masks[k] = compute_pinyin_char_mask(base_names.get_entry_buf(id, buf, sizeof(buf)));
                }
            }
        });
    } else {
        char buf[1024];
        for (u32 k = 0; k < cnt; ++k) {
            const u32 id = ids[k];
            if (id < base_names.entry_count()) {
                masks[k] = compute_pinyin_char_mask(base_names.get_entry_buf(id, buf, sizeof(buf)));
            }
        }
    }

    auto& out_ids = py.entry_ids_mut();
    auto& out_masks = py.char_masks_mut();
    out_ids.reserve(cnt);
    out_masks.reserve(cnt);
    for (u32 k = 0; k < cnt; ++k) {
        if (masks[k] != 0) {
            out_ids.push_back(ids[k]);
            out_masks.push_back(masks[k]);
        }
    }
    py.set_sorted_count(static_cast<u32>(out_ids.size()));
    return true;
}

// Legacy v1 migration loader: decodes v1 front-coded names directly into compact v2 BlockNameArena!
// Detects out-of-order delta tail (from v0.1.x live updates) cleanly so base stays 100% sorted!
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

    // Helper: decode v1 front-coded stream into sorted BlockNameArena (prefix) + delta tail (any unsorted tail!)
    auto decode_v1_names = [&](u32 n, BlockNameArena& base_out, StringArena& delta_out,
                               std::vector<u32>& delta_off, std::vector<u16>& delta_len,
                               PinyinIndex& py_out, bool& fully_sorted) -> bool {
        base_out.clear();
        delta_out.clear();
        delta_off.clear();
        delta_len.clear();
        py_out.clear();
        fully_sorted = true;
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
                // First out-of-order entry -> split here into sorted Base + tiny Delta Tail!
                in_tail = true;
                fully_sorted = false;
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
    bool dirs_sorted = true, files_sorted = true;
    u32 live_d = 0, live_f = 0;

    if (ok) {
        ok = decode_v1_names(hdr.dir_count, dirs.base_names, dirs.delta_names,
                             dirs.delta_name_off, dirs.delta_name_len, dirs.pinyin, dirs_sorted);
        if (ok && hdr.dir_count > 0) {
            const u32 nd = hdr.dir_count;
            dirs.parent_dir.reserve(nd + 4096);
            dirs.mtime32.reserve(nd + 4096);
            dirs.ctime32.reserve(nd + 4096);
            dirs.flags.reserve(nd + 4096);
            if (keep_frns) dirs.frn32.reserve(nd + 4096);
            dirs.parent_dir.resize(nd);
            dirs.mtime32.resize(nd);
            dirs.ctime32.resize(nd);
            dirs.flags.resize(nd);
            if (keep_frns) dirs.frn32.resize(nd);

            ok = r.read_bytes(dirs.parent_dir.data(), nd * sizeof(u32));
            if (ok) {
                // Stream-pack u64 columns directly from mmap view (ZERO 224 MB temp allocations!)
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
                        const u32 ct = pack_filetime32(ct_ptr[i]);
                        dirs.ctime32[i] = ct;
                        if (ct == kCompactOverflow32) dirs.ctime_overflow[i] = ct_ptr[i];
                        if (keep_frns) {
                            const u64 f = fr_ptr[i];
                            if (f < kCompactOverflow32) dirs.frn32[i] = static_cast<u32>(f);
                            else { dirs.frn32[i] = kCompactOverflow32; dirs.frn_overflow[i] = f; }
                        }
                    }
                }
            }
        }
    }

    if (ok) {
        ok = decode_v1_names(hdr.file_count, files.base_names, files.delta_names,
                             files.delta_name_off, files.delta_name_len, files.pinyin, files_sorted);
        if (ok && hdr.file_count > 0) {
            const u32 nf = hdr.file_count;
            files.parent_dir.reserve(nf + 8192);
            files.ext_id.reserve(nf + 8192);
            files.size32.reserve(nf + 8192);
            files.mtime32.reserve(nf + 8192);
            files.ctime32.reserve(nf + 8192);
            files.flags.reserve(nf + 8192);
            if (keep_frns) files.frn32.reserve(nf + 8192);
            files.parent_dir.resize(nf);
            files.ext_id.resize(nf);
            files.size32.resize(nf);
            files.mtime32.resize(nf);
            files.ctime32.resize(nf);
            files.flags.resize(nf);
            if (keep_frns) files.frn32.resize(nf);

            ok = r.read_bytes(files.parent_dir.data(), nf * sizeof(u32)) &&
                 r.read_bytes(files.ext_id.data(),     nf * sizeof(u16));
            if (ok) {
                if (r.remaining() < static_cast<size_t>(nf) * (8 + 8 + 8 + 4 + 8 + 1)) ok = false;
                else {
                    const u64* sz_ptr = reinterpret_cast<const u64*>(r.cur()); r.advance(nf * sizeof(u64));
                    const u64* mt_ptr = reinterpret_cast<const u64*>(r.cur()); r.advance(nf * sizeof(u64));
                    const u64* ct_ptr = reinterpret_cast<const u64*>(r.cur()); r.advance(nf * sizeof(u64));
                    const u32* av_ptr = reinterpret_cast<const u32*>(r.cur()); r.advance(nf * sizeof(u32));
                    const u64* fr_ptr = reinterpret_cast<const u64*>(r.cur()); r.advance(nf * sizeof(u64));
                    const u8*  al_ptr = r.cur();                               r.advance(nf * sizeof(u8));

                    const u32 bc = files.base_count();
                    for (u32 i = 0; i < nf; ++i) {
                        const bool al = (al_ptr[i] != 0);
                        if (al) ++live_f;
                        else if (i < bc) files.dead_base_ids.push_back(i);

                        files.flags[i] = pack_entry_flags(al, unpack_vol(av_ptr[i]), unpack_attrs(av_ptr[i]));
                        const u64 sz = sz_ptr[i];
                        if (sz < kCompactOverflow32) files.size32[i] = static_cast<u32>(sz);
                        else { files.size32[i] = kCompactOverflow32; files.size_overflow[i] = sz; }

                        const u32 mt = pack_filetime32(mt_ptr[i]);
                        files.mtime32[i] = mt;
                        if (mt == kCompactOverflow32) files.mtime_overflow[i] = mt_ptr[i];
                        const u32 ct = pack_filetime32(ct_ptr[i]);
                        files.ctime32[i] = ct;
                        if (ct == kCompactOverflow32) files.ctime_overflow[i] = ct_ptr[i];
                        if (keep_frns) {
                            const u64 f = fr_ptr[i];
                            if (f < kCompactOverflow32) files.frn32[i] = static_cast<u32>(f);
                            else { files.frn32[i] = kCompactOverflow32; files.frn_overflow[i] = f; }
                        }
                    }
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
        // Base prefix is GUARANTEED sorted because decode_v1_names split at the first out-of-order entry!
        db.finalize_after_load(live_d, live_f, true);
    }

    // If the v1 delta tail is very large (e.g. completely unsorted v1 file), compact once cleanly!
    if (db.files().delta_count() > 8192 || db.dirs().delta_count() > 4096) {
        db.compact();
    }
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
    // Always compact any pending live delta/renames/deletes before saving so the snapshot is 100% sorted & zero-overhead!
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

    DbHeader hdr{};
    hdr.magic      = kMagic;
    hdr.version    = kVersion;
    hdr.vol_count  = static_cast<u32>(vols.size());
    hdr.ext_count  = static_cast<u32>(exts.size());
    hdr.dir_count  = dirs.size();
    hdr.file_count = files.size();
    hdr.flags      = (db.is_base_sorted() ? 1u : 0u) |
                     (dirs.has_frn()      ? 2u : 0u) |
                     (files.has_frn()     ? 4u : 0u);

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

        // DirTable (zero-decode direct write)
        write_block_arena(w, dirs.base_names);
        write_pinyin_index_v3(w, dirs.pinyin);
        if (hdr.dir_count > 0) {
            w.write_bytes(dirs.parent_dir.data(), hdr.dir_count * sizeof(u32));
            w.write_bytes(dirs.mtime32.data(),    hdr.dir_count * sizeof(u32));
            w.write_bytes(dirs.ctime32.data(),    hdr.dir_count * sizeof(u32));
            w.write_bytes(dirs.flags.data(),      hdr.dir_count * sizeof(u16));
            if (dirs.has_frn()) {
                w.write_bytes(dirs.frn32.data(),  hdr.dir_count * sizeof(u32));
            }
        }
        w.write_overflow_map(dirs.mtime_overflow);
        w.write_overflow_map(dirs.ctime_overflow);
        w.write_overflow_map(dirs.frn_overflow);

        // FileTable (zero-decode direct write)
        write_block_arena(w, files.base_names);
        write_pinyin_index_v3(w, files.pinyin);
        if (hdr.file_count > 0) {
            w.write_bytes(files.parent_dir.data(), hdr.file_count * sizeof(u32));
            w.write_bytes(files.ext_id.data(),     hdr.file_count * sizeof(u16));
            w.write_bytes(files.size32.data(),     hdr.file_count * sizeof(u32));
            w.write_bytes(files.mtime32.data(),    hdr.file_count * sizeof(u32));
            w.write_bytes(files.ctime32.data(),    hdr.file_count * sizeof(u32));
            w.write_bytes(files.flags.data(),      hdr.file_count * sizeof(u16));
            if (files.has_frn()) {
                w.write_bytes(files.frn32.data(),  hdr.file_count * sizeof(u32));
            }
        }
        w.write_overflow_map(files.size_overflow);
        w.write_overflow_map(files.mtime_overflow);
        w.write_overflow_map(files.ctime_overflow);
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

    // Peek header first to dispatch v3 (zero-decode), v2 (instant CJK-only upgrade), or v1 (migration)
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

    const bool is_v2 = (hdr.version == kVersionV2);
    if (hdr.version != kVersion && !is_v2) {
        CloseHandle(h);
        return false;
    }

    // Fast v3/v2 direct bulk load (ZERO front-coding decode, ZERO Bloom build!)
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
    for (u32 i = 0; i < hdr.ext_count && ok; ++i) {
        ok = r.read_str(exts[i]);
    }

    DirTable dirs;
    if (ok) {
        ok = read_block_arena(r, hdr.dir_count, dirs.base_names) &&
             (is_v2 ? read_pinyin_index_v2_upgrade(r, dirs.base_names, dirs.pinyin)
                    : read_pinyin_index_v3(r, dirs.pinyin));
        if (ok && hdr.dir_count > 0) {
            constexpr size_t kLivePad = 4096;
            dirs.parent_dir.reserve(hdr.dir_count + kLivePad);
            dirs.mtime32.reserve(hdr.dir_count + kLivePad);
            dirs.ctime32.reserve(hdr.dir_count + kLivePad);
            dirs.flags.reserve(hdr.dir_count + kLivePad);
            dirs.parent_dir.resize(hdr.dir_count);
            dirs.mtime32.resize(hdr.dir_count);
            dirs.ctime32.resize(hdr.dir_count);
            dirs.flags.resize(hdr.dir_count);
            ok = r.read_bytes(dirs.parent_dir.data(), hdr.dir_count * sizeof(u32)) &&
                 r.read_bytes(dirs.mtime32.data(),    hdr.dir_count * sizeof(u32)) &&
                 r.read_bytes(dirs.ctime32.data(),    hdr.dir_count * sizeof(u32)) &&
                 r.read_bytes(dirs.flags.data(),      hdr.dir_count * sizeof(u16));
            if (ok && (hdr.flags & 2u)) {
                dirs.frn32.reserve(hdr.dir_count + kLivePad);
                dirs.frn32.resize(hdr.dir_count);
                ok = r.read_bytes(dirs.frn32.data(),  hdr.dir_count * sizeof(u32));
            }
        }
        if (ok) {
            ok = r.read_overflow_map(dirs.mtime_overflow) &&
                 r.read_overflow_map(dirs.ctime_overflow) &&
                 r.read_overflow_map(dirs.frn_overflow);
        }
    }

    FileTable files;
    if (ok) {
        ok = read_block_arena(r, hdr.file_count, files.base_names) &&
             (is_v2 ? read_pinyin_index_v2_upgrade(r, files.base_names, files.pinyin)
                    : read_pinyin_index_v3(r, files.pinyin));
        if (ok && hdr.file_count > 0) {
            constexpr size_t kLivePad = 8192;
            files.parent_dir.reserve(hdr.file_count + kLivePad);
            files.ext_id.reserve(hdr.file_count + kLivePad);
            files.size32.reserve(hdr.file_count + kLivePad);
            files.mtime32.reserve(hdr.file_count + kLivePad);
            files.ctime32.reserve(hdr.file_count + kLivePad);
            files.flags.reserve(hdr.file_count + kLivePad);
            files.parent_dir.resize(hdr.file_count);
            files.ext_id.resize(hdr.file_count);
            files.size32.resize(hdr.file_count);
            files.mtime32.resize(hdr.file_count);
            files.ctime32.resize(hdr.file_count);
            files.flags.resize(hdr.file_count);
            ok = r.read_bytes(files.parent_dir.data(), hdr.file_count * sizeof(u32)) &&
                 r.read_bytes(files.ext_id.data(),     hdr.file_count * sizeof(u16)) &&
                 r.read_bytes(files.size32.data(),     hdr.file_count * sizeof(u32)) &&
                 r.read_bytes(files.mtime32.data(),    hdr.file_count * sizeof(u32)) &&
                 r.read_bytes(files.ctime32.data(),    hdr.file_count * sizeof(u32)) &&
                 r.read_bytes(files.flags.data(),      hdr.file_count * sizeof(u16));
            if (ok && (hdr.flags & 4u)) {
                files.frn32.reserve(hdr.file_count + kLivePad);
                files.frn32.resize(hdr.file_count);
                ok = r.read_bytes(files.frn32.data(),  hdr.file_count * sizeof(u32));
            }
        }
        if (ok) {
            ok = r.read_overflow_map(files.size_overflow) &&
                 r.read_overflow_map(files.mtime_overflow) &&
                 r.read_overflow_map(files.ctime_overflow) &&
                 r.read_overflow_map(files.frn_overflow);
        }
    }

    CloseHandle(h);
    if (!ok) return false;
    if (is_v2 && out_migrated) *out_migrated = true;

    // Count live entries & collect any dead base IDs (v2 compacted snapshots have 0 dead entries!)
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

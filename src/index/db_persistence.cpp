#include "index/db_persistence.h"
#include "core/pinyin.h"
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

class BinReader {
public:
    BinReader(const u8* data, size_t size) : data_(data), size_(size) {}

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
    u32 flags; // bit 0 = master_sorted
    u32 reserved;
};

// Front-coding prefix compression for sorted filename streams (3-4x smaller, multi-GB/s decode!)
void write_front_coded_names(BinWriter& w, const StringArena& arena,
                             const std::vector<u32>& offs, const std::vector<u16>& lens) {
    const u32 n = static_cast<u32>(offs.size());
    std::string_view prev;
    for (u32 i = 0; i < n; ++i) {
        const std::string_view cur = arena.get(offs[i], lens[i]);
        const size_t max_p = std::min<size_t>({ prev.size(), cur.size(), 255u });
        size_t shared = 0;
        while (shared < max_p && prev[shared] == cur[shared]) ++shared;

        const u8 sh = static_cast<u8>(shared);
        const u16 suffix_len = static_cast<u16>(cur.size() - shared);
        w.write_pod(sh);
        w.write_pod(suffix_len);
        if (suffix_len > 0) w.write_bytes(cur.data() + shared, suffix_len);
        prev = cur;
    }
}

bool read_front_coded_names(BinReader& r, u32 n, StringArena& arena, StringArena& pinyin_arena,
                            std::vector<u32>& offs, std::vector<u16>& lens,
                            std::vector<u32>& py_offs, std::vector<u16>& py_lens) {
    arena.clear();
    arena.reserve(static_cast<size_t>(n) * 22 + 4096);
    pinyin_arena.clear();
    offs.resize(n);
    lens.resize(n);
    py_offs.assign(n, 0);
    py_lens.assign(n, 0);

    std::string prev;
    prev.reserve(256);
    std::string cur;
    cur.reserve(256);

    for (u32 i = 0; i < n; ++i) {
        u8 sh = 0;
        u16 suffix_len = 0;
        if (!r.read_pod(sh) || !r.read_pod(suffix_len)) return false;
        if (sh > prev.size() || suffix_len > r.remaining()) return false;

        cur.assign(prev.data(), sh);
        if (suffix_len > 0) {
            cur.append(reinterpret_cast<const char*>(r.cur()), suffix_len);
            r.advance(suffix_len);
        }
        offs[i] = arena.append(cur);
        lens[i] = static_cast<u16>(cur.size());
        if (contains_cjk_utf8(cur)) {
            const std::string py = extract_pinyin_initials(cur);
            py_offs[i] = pinyin_arena.append(py);
            py_lens[i] = static_cast<u16>(py.size());
        }
        prev.swap(cur);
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

bool DbPersistence::save(const FileDatabase& db, const std::wstring& path) {
    std::shared_lock<std::shared_mutex> lk(db.mutex());

    const std::wstring tmp_path = path + L".tmp";
    HANDLE h = CreateFileW(tmp_path.c_str(), GENERIC_WRITE, 0, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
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
    hdr.flags      = db.is_master_sorted() ? 1u : 0u;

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

        // DirTable columns
        write_front_coded_names(w, dirs.names, dirs.name_off, dirs.name_len);
        if (hdr.dir_count > 0) {
            w.write_bytes(dirs.parent_dir.data(),    hdr.dir_count * sizeof(u32));
            w.write_bytes(dirs.date_modified.data(), hdr.dir_count * sizeof(u64));
            w.write_bytes(dirs.date_created.data(),  hdr.dir_count * sizeof(u64));
            w.write_bytes(dirs.attrs_vol.data(),     hdr.dir_count * sizeof(u32));
            w.write_bytes(dirs.frn.data(),           hdr.dir_count * sizeof(u64));
            w.write_bytes(dirs.alive.data(),         hdr.dir_count * sizeof(u8));
        }

        // FileTable columns
        write_front_coded_names(w, files.names, files.name_off, files.name_len);
        if (hdr.file_count > 0) {
            w.write_bytes(files.parent_dir.data(),    hdr.file_count * sizeof(u32));
            w.write_bytes(files.ext_id.data(),        hdr.file_count * sizeof(u16));
            w.write_bytes(files.file_size.data(),     hdr.file_count * sizeof(u64));
            w.write_bytes(files.date_modified.data(), hdr.file_count * sizeof(u64));
            w.write_bytes(files.date_created.data(),  hdr.file_count * sizeof(u64));
            w.write_bytes(files.attrs_vol.data(),     hdr.file_count * sizeof(u32));
            w.write_bytes(files.frn.data(),           hdr.file_count * sizeof(u64));
            w.write_bytes(files.alive.data(),         hdr.file_count * sizeof(u8));
        }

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

bool DbPersistence::load(FileDatabase& db, const std::wstring& path) {
    init_pinyin_table();

    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;

    LARGE_INTEGER fsz{};
    if (!GetFileSizeEx(h, &fsz) || fsz.QuadPart < static_cast<LONGLONG>(sizeof(DbHeader))) {
        CloseHandle(h);
        return false;
    }

    // Memory-map snapshot file for zero-copy high-speed decoding
    HANDLE hmap = CreateFileMappingW(h, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (!hmap) {
        CloseHandle(h);
        return false;
    }
    const auto* view = static_cast<const u8*>(MapViewOfFile(hmap, FILE_MAP_READ, 0, 0, 0));
    if (!view) {
        CloseHandle(hmap);
        CloseHandle(h);
        return false;
    }

    BinReader r(view, static_cast<size_t>(fsz.QuadPart));
    DbHeader hdr{};
    bool ok = r.read_pod(hdr) && hdr.magic == kMagic && hdr.version == kVersion;

    std::vector<VolumeInfo> vols;
    std::vector<std::string> exts;
    DirTable dirs;
    FileTable files;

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
        }
    }

    if (ok) {
        exts.resize(hdr.ext_count);
        for (u32 i = 0; i < hdr.ext_count && ok; ++i) {
            ok = r.read_str(exts[i]);
        }
    }

    if (ok) {
        ok = read_front_coded_names(r, hdr.dir_count, dirs.names, dirs.pinyin,
                                    dirs.name_off, dirs.name_len, dirs.pinyin_off, dirs.pinyin_len);
        if (ok && hdr.dir_count > 0) {
            dirs.parent_dir.resize(hdr.dir_count);
            dirs.date_modified.resize(hdr.dir_count);
            dirs.date_created.resize(hdr.dir_count);
            dirs.attrs_vol.resize(hdr.dir_count);
            dirs.frn.resize(hdr.dir_count);
            dirs.alive.resize(hdr.dir_count);
            ok = r.read_bytes(dirs.parent_dir.data(),    hdr.dir_count * sizeof(u32)) &&
                 r.read_bytes(dirs.date_modified.data(), hdr.dir_count * sizeof(u64)) &&
                 r.read_bytes(dirs.date_created.data(),  hdr.dir_count * sizeof(u64)) &&
                 r.read_bytes(dirs.attrs_vol.data(),     hdr.dir_count * sizeof(u32)) &&
                 r.read_bytes(dirs.frn.data(),           hdr.dir_count * sizeof(u64)) &&
                 r.read_bytes(dirs.alive.data(),         hdr.dir_count * sizeof(u8));
        }
    }

    if (ok) {
        ok = read_front_coded_names(r, hdr.file_count, files.names, files.pinyin,
                                    files.name_off, files.name_len, files.pinyin_off, files.pinyin_len);
        if (ok && hdr.file_count > 0) {
            files.parent_dir.resize(hdr.file_count);
            files.ext_id.resize(hdr.file_count);
            files.file_size.resize(hdr.file_count);
            files.date_modified.resize(hdr.file_count);
            files.date_created.resize(hdr.file_count);
            files.attrs_vol.resize(hdr.file_count);
            files.frn.resize(hdr.file_count);
            files.alive.resize(hdr.file_count);
            ok = r.read_bytes(files.parent_dir.data(),    hdr.file_count * sizeof(u32)) &&
                 r.read_bytes(files.ext_id.data(),        hdr.file_count * sizeof(u16)) &&
                 r.read_bytes(files.file_size.data(),     hdr.file_count * sizeof(u64)) &&
                 r.read_bytes(files.date_modified.data(), hdr.file_count * sizeof(u64)) &&
                 r.read_bytes(files.date_created.data(),  hdr.file_count * sizeof(u64)) &&
                 r.read_bytes(files.attrs_vol.data(),     hdr.file_count * sizeof(u32)) &&
                 r.read_bytes(files.frn.data(),           hdr.file_count * sizeof(u64)) &&
                 r.read_bytes(files.alive.data(),         hdr.file_count * sizeof(u8));
        }
    }

    UnmapViewOfFile(view);
    CloseHandle(hmap);
    CloseHandle(h);
    if (!ok) return false;

    dirs.rebuild_page_index();
    files.rebuild_page_index();

    u32 live_d = 0, live_f = 0;
    for (u8 a : dirs.alive) if (a) ++live_d;
    for (u8 a : files.alive) if (a) ++live_f;

    std::unique_lock<std::shared_mutex> lk(db.mutex());
    db.volumes_mut() = std::move(vols);
    db.exts_mut().restore(std::move(exts));
    db.dirs_mut()  = std::move(dirs);
    db.files_mut() = std::move(files);
    db.rebuild_frn_map();
    db.build_fast_sort_indices();
    db.set_counts_after_load(live_d, live_f, (hdr.flags & 1u) != 0);
    return true;
}

} // namespace hs

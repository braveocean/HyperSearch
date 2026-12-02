# Disk Space Analyzer (WizTree-Style) Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Build a WizTree-like fast disk space analyzer and cleanup assistant as an independent native Win32 tool window inside HyperSearch, powered by an isolated `src/analyzer/` C++23 engine with Raw `$MFT` allocated-size accuracy, Treemap visualization, cleanup advisor, and 3-stage duplicate file detection.

**Architecture:** Extend `src/ntfs/` minimally with opt-in `allocated_size`, hardlink deduplication, and NTFS system metadata support (zero overhead on existing `FileDatabase` search indexing). Build a pure-C++ `src/analyzer/` engine (`DiskTree`, `DiskScanner`, `CleanupAdvisor`, `DuplicateFinder`, `TreemapLayout`) linked into `hs_engine` for full automated unit testing, and expose it through a pure Win32 `DiskAnalyzerWindow` + 32-bit `DIBSection` `TreemapControl` integrated with `MainWindow`.

**Tech Stack:** Modern C++23 (MSVC `/W4 /utf-8 /permissive-`), CMake + Ninja (`--preset release`), Win32 API (`comctl32`, `gdi32`, `uxtheme`, `dwmapi`, `shell32`, `ole32`), Windows `BCrypt` (SHA-256), zero third-party dependencies.

**Spec:** [2026-12-02-disk-space-analyzer-design.md](file:///d:/Engine/Tools/HyperSearch/docs/superpowers/specs/2026-12-02-disk-space-analyzer-design.md)

## Global Constraints

- **Build command (Windows PowerShell):** `cmd /c '"C:\Program Files\Microsoft Visual Studio\18\Enterprise\VC\Auxiliary\Build\vcvars64.bat" >nul && cmake --build --preset release'`
- **Test command:** `.\build\release\hs_tests.exe`
- **Compiler strictness:** MSVC `/W4 /permissive- /utf-8 /EHsc`, C++23 (`std::uint8_t` aliases `hs::u8/u16/u32/u64/i32/i64`). Zero new compiler warnings.
- **Zero new external dependencies:** Only Win32 / Windows SDK libraries already linked in `CMakeLists.txt` (`kernel32`, `advapi32`, `bcrypt`, `shell32`, `ole32`, `shlwapi`, `user32`, `gdi32`, `comctl32`, `comdlg32`, `dwmapi`, `uxtheme`, `windowscodecs`, `oleaut32`, `uuid`).
- **Zero impact on `FileDatabase` & v4 `.db`:** Do NOT alter `FileDatabase`, `DirTable`, `FileTable`, `DbPersistence`, or `QueryEngine`. Analyzer allocates `DiskTree` on demand and releases 100% of its memory when closed.
- **UI thread ownership:** The active `std::unique_ptr<DiskTree>` is exclusively owned and mutated by the UI thread. Background scan and duplicate workers never touch the UI thread's live `DiskTree`.
- **Chinese UI copy + UTF-8 source files:** All UI strings in Simplified Chinese (`L"..."`), all CSV exports UTF-8 with BOM (`\xEF\xBB\xBF`).

---

## File Structure Map

- **Modify `src/ntfs/volume_utils.h/.cpp`**: `RawRecord::allocated_size` & `flags`, `RawScanResult::access_denied_dirs`, `VolumeSpaceInfo`, `query_volume_space()`.
- **Modify `src/ntfs/mft_structures.h`**: `MftNonResCompressedExt`, `ParsedMftRecord::allocated_size` & `is_compressed_or_sparse`.
- **Modify `src/ntfs/mft_raw_reader.h/.cpp`**: `MftScanOptions`, non-resident allocated/compressed/sparse/ADS extraction, hardlink dedup (`kRawFlagHardlinkDup`), system metadata (`kRawFlagSystemMeta`).
- **Modify `src/ntfs/dir_scanner.h/.cpp`**: `DirScanOptions`, cluster-aligned `allocated_size`, `GetCompressedFileSizeW` for compressed/sparse/offline/cloud placeholders, `access_denied_dirs`.
- **Create `src/analyzer/disk_tree.h/.cpp`**: `DiskNode` (exact 56 bytes), `ExtStat`, `DeletionDelta`, `DiskTree` (build, CSR children, iterative bottom-up aggregation, sorting, extension palette, `mark_deleted`, `export_csv`).
- **Create `src/analyzer/disk_scanner.h/.cpp`**: `DiskScanTarget`, `DiskScanResult`, `DiskScanner` (volume/folder enumeration, Raw MFT vs DirScanner routing, `[系统保留 / 卷影副本]` reconciliation).
- **Create `src/analyzer/cleanup_advisor.h/.cpp`**: `DeletionSafety`, `assess_deletion_safety`, `CleanupCategory`, `CleanupItem`, `CleanupReport`, `CleanupAdvisor::analyze`.
- **Create `src/analyzer/duplicate_finder.h/.cpp`**: `DuplicateSearchOptions`, `DuplicateCandidate`, `DuplicateGroup`, `DuplicateProgress`, `DuplicateFinder` (3-stage size -> 3x64KB BCrypt SHA-256 -> full BCrypt SHA-256).
- **Create `src/analyzer/treemap_layout.h/.cpp`**: `TreemapRect`, `TreemapOptions`, `compute_squarified_treemap` (Squarified layout, Resident-only logical fallback, tiny-item grouping).
- **Create `src/ui/treemap_control.h/.cpp`**: Win32 child control rendering 32-bit `DIBSection` Cushion Treemap, hover overlay, hit-test, click/dblclick/rclick callbacks.
- **Modify `src/ui/shell_integration.h/.cpp`**: `permanent_delete_files`, `path_exists_on_disk`, `pick_folder_dialog`.
- **Create `src/ui/disk_analyzer_window.h/.cpp`**: Independent top-level Win32 analyzer window (toolbar, capacity bar, virtual tree-list, 4 tabs, extension panel, splitters, breadcrumb + treemap, safe delete + instant deduction, CSV export).
- **Modify `src/ui/main_window.h/.cpp`**: Menu/toolbar/tray entries, `Ctrl+D`, scoped `run_message_loop()` accelerator routing, theme sync, search-in-folder callback, clean shutdown.
- **Modify `CMakeLists.txt`**: Register new `src/analyzer/*.cpp` in `hs_engine` and new `src/ui/*.cpp` in `HyperSearch`.
- **Modify `tests/test_main.cpp`**: Add 6 automated test suites covering all analyzer modules and MFT extensions.

---

### Task 1: Extend NTFS Raw MFT, DirScanner & VolumeUtils for Allocated Size and Volume Space

**Files:**
- Modify: `src/ntfs/volume_utils.h:1-56`
- Modify: `src/ntfs/volume_utils.cpp:1-75`
- Modify: `src/ntfs/mft_structures.h:90-138`
- Modify: `src/ntfs/mft_raw_reader.h:1-19`
- Modify: `src/ntfs/mft_raw_reader.cpp:76-147,330-507`
- Modify: `src/ntfs/dir_scanner.h:1-18`
- Modify: `src/ntfs/dir_scanner.cpp:15-165`
- Test: `tests/test_main.cpp`

**Interfaces:**
- Consumes: `hs::u8/u16/u32/u64`, `hs::VolumeInfo`, `hs::MftAttrHeader`, `hs::decode_data_runs`
- Produces:
  - `inline constexpr u8 kRawFlagHardlinkDup = 0x01u, kRawFlagSystemMeta = 0x02u, kRawFlagCompressed = 0x04u;`
  - `RawRecord::allocated_size`, `RawRecord::flags`, `RawScanResult::access_denied_dirs`
  - `struct VolumeSpaceInfo { u64 total_bytes; u64 free_bytes; u64 used_bytes; u64 cluster_size; std::string volume_label; bool is_whole_volume; };`
  - `VolumeSpaceInfo query_volume_space(std::string_view root_path, bool is_whole_volume);`
  - `struct MftScanOptions { bool include_system_meta = false; bool track_allocated = false; };`
  - `MftRawReader::scan_volume(vol, progress_cb, cancel_flag, MftScanOptions{})`
  - `struct DirScanOptions { bool track_allocated = false; u64 cluster_size = 4096; };`
  - `DirScanner::scan_root(vol, max_threads, progress_cb, cancel_flag, DirScanOptions{})`
  - `parse_mft_record(buf, rec_sz, sec_sz, rec_idx, out, u64 bytes_per_cluster = 4096)` populating `out.allocated_size`, `out.has_allocated`, `out.is_compressed_or_sparse`.

- [ ] **Step 1: Write failing unit test `test_mft_allocated_and_hardlinks` in `tests/test_main.cpp`**

Add helper + test function right after `test_ntfs_mft_parser()` in `tests/test_main.cpp` and invoke it in `main()`:

```cpp
void test_mft_allocated_and_hardlinks() {
    std::printf("Running test_mft_allocated_and_hardlinks...\n");

    auto make_base_rec = [](hs::u32 rec_num, hs::u16 flags) {
        std::vector<hs::u8> rec(1024, 0);
        auto* hdr = reinterpret_cast<hs::MftRecordHeader*>(rec.data());
        hdr->magic = hs::kMftMagicFile;
        hdr->usa_offset = 48;
        hdr->usa_count = 3;
        hdr->attrs_offset = 56;
        hdr->flags = flags;
        hdr->bytes_used = 900;
        hdr->bytes_allocated = 1024;
        hdr->record_number = rec_num;
        auto* usa = reinterpret_cast<hs::u16*>(rec.data() + 48);
        usa[0] = 0x1111; usa[1] = 0x0000; usa[2] = 0x0000;
        *reinterpret_cast<hs::u16*>(rec.data() + 510) = 0x1111;
        *reinterpret_cast<hs::u16*>(rec.data() + 1022) = 0x1111;
        return rec;
    };

    // 1. Resident small file: logical=128, allocated=0
    {
        auto rec = make_base_rec(100, hs::kMftFlagInUse);
        hs::u32 off = 56;
        auto* a = reinterpret_cast<hs::MftAttrHeader*>(rec.data() + off);
        a->type = hs::kAttrData;
        a->length = 24 + 128;
        a->non_resident = 0;
        a->name_length = 0;
        a->resident.value_length = 128;
        a->resident.value_offset = 24;
        off += a->length;
        *reinterpret_cast<hs::u32*>(rec.data() + off) = hs::kAttrEnd;

        hs::ParsedMftRecord p;
        HS_EXPECT(hs::parse_mft_record(rec.data(), 1024, 512, 100, p, 4096), "parse resident record");
        HS_EXPECT(p.data_size == 128ULL && p.allocated_size == 0ULL, "resident file has 0 external allocated bytes");
    }

    // 2. Non-resident regular file + named ADS stream: allocated sums both streams
    {
        auto rec = make_base_rec(101, hs::kMftFlagInUse);
        hs::u32 off = 56;
        {
            auto* a = reinterpret_cast<hs::MftAttrHeader*>(rec.data() + off);
            a->type = hs::kAttrData;
            a->length = 72;
            a->non_resident = 1;
            a->name_length = 0;
            a->non_res.lowest_vcn = 0;
            a->non_res.data_runs_offset = 64;
            a->non_res.allocated_size = 16384ULL;
            a->non_res.data_size = 13000ULL;
            off += a->length;
        }
        {
            auto* a = reinterpret_cast<hs::MftAttrHeader*>(rec.data() + off);
            a->type = hs::kAttrData;
            a->length = 80;
            a->non_resident = 1;
            a->name_length = 3; // ADS ":ads"
            a->name_offset = 64;
            a->non_res.lowest_vcn = 0;
            a->non_res.data_runs_offset = 72;
            a->non_res.allocated_size = 4096ULL;
            a->non_res.data_size = 200ULL;
            off += a->length;
        }
        *reinterpret_cast<hs::u32*>(rec.data() + off) = hs::kAttrEnd;

        hs::ParsedMftRecord p;
        HS_EXPECT(hs::parse_mft_record(rec.data(), 1024, 512, 101, p, 4096), "parse non-res + ADS");
        HS_EXPECT(p.data_size == 13000ULL, "unnamed data_size preserved");
        HS_EXPECT(p.allocated_size == 20480ULL, "allocated sums unnamed + named ADS");
    }

    // 3. Sparse/compressed non-resident file with compressed_size header field at offset 64
    {
        auto rec = make_base_rec(102, hs::kMftFlagInUse);
        hs::u32 off = 56;
        auto* a = reinterpret_cast<hs::MftAttrHeader*>(rec.data() + off);
        a->type = hs::kAttrData;
        a->length = 80;
        a->non_resident = 1;
        a->name_length = 0;
        a->flags = 0x8000u; // sparse
        a->non_res.lowest_vcn = 0;
        a->non_res.compression_unit = 4;
        a->non_res.data_runs_offset = 72;
        a->non_res.allocated_size = 1048576ULL; // virtual span 1 MB
        a->non_res.data_size = 1000000ULL;
        // compressed_size immediately follows non_res (offset 64 inside attribute)
        *reinterpret_cast<hs::u64*>(rec.data() + off + 64) = 8192ULL;
        off += a->length;
        *reinterpret_cast<hs::u32*>(rec.data() + off) = hs::kAttrEnd;

        hs::ParsedMftRecord p;
        HS_EXPECT(hs::parse_mft_record(rec.data(), 1024, 512, 102, p, 4096), "parse sparse record");
        HS_EXPECT(p.is_compressed_or_sparse, "flagged compressed/sparse");
        HS_EXPECT(p.data_size == 1000000ULL && p.allocated_size == 8192ULL,
                  "sparse file uses compressed_size (8192) instead of virtual allocated_size");
    }

    // 4. query_volume_space sanity check on Windows system drive
    const auto sp = hs::query_volume_space("C:", true);
    HS_EXPECT(sp.total_bytes > 0 && sp.cluster_size >= 512 && sp.used_bytes <= sp.total_bytes,
              "query_volume_space returns valid C: geometry");
}
```

- [ ] **Step 2: Run build to confirm test fails before implementation**

Run: `cmd /c '"C:\Program Files\Microsoft Visual Studio\18\Enterprise\VC\Auxiliary\Build\vcvars64.bat" >nul && cmake --build --preset release --target hs_tests'`
Expected: FAIL with compile errors (`allocated_size` / `query_volume_space` / 6-arg `parse_mft_record` not declared).

- [ ] **Step 3: Update `src/ntfs/volume_utils.h` and `src/ntfs/volume_utils.cpp`**

In `src/ntfs/volume_utils.h`:
- Add `kRawFlagHardlinkDup = 0x01u`, `kRawFlagSystemMeta = 0x02u`, `kRawFlagCompressed = 0x04u`.
- Add `u64 allocated_size = 0;` and rename `u8 pad = 0;` to `u8 flags = 0;` in `RawRecord`.
- Add `u32 access_denied_dirs = 0;` in `RawScanResult`.
- Add `VolumeSpaceInfo` struct and `VolumeSpaceInfo query_volume_space(std::string_view root_path, bool is_whole_volume);`.

In `src/ntfs/volume_utils.cpp`:
- Implement `query_volume_space`: normalize path to drive root (`"X:\\"`) for `GetDiskFreeSpaceExW`, `GetDiskFreeSpaceW` (to compute `cluster_size = sectors_per_cluster * bytes_per_sector`, fallback `4096`), and `GetVolumeInformationW` (to read volume label into UTF-8 `volume_label`). Compute `used_bytes = (total_bytes > free_bytes) ? (total_bytes - free_bytes) : 0`.

- [ ] **Step 4: Update `src/ntfs/mft_structures.h`, `src/ntfs/mft_raw_reader.h/.cpp`, `src/ntfs/dir_scanner.h/.cpp`**

In `src/ntfs/mft_structures.h`:
- Add `u64 allocated_size = 0;`, `bool has_allocated = false;`, `bool is_compressed_or_sparse = false;` to `ParsedMftRecord`.
- Update `parse_mft_record` signature to add defaulted `u64 bytes_per_cluster = 4096`.

In `src/ntfs/mft_raw_reader.h`:
- Add `struct MftScanOptions { bool include_system_meta = false; bool track_allocated = false; };`.
- Update `MftRawReader::scan_volume(..., MftScanOptions opts = {})`.

In `src/ntfs/mft_raw_reader.cpp`:
- In `parse_mft_record`:
  - Handle ALL `kAttrData` attributes (unnamed AND named ADS):
    - If `non_resident == 0`: if `name_length == 0`, set `out.data_size = value_length; out.has_unnamed_data = true;`. External `allocated_size += 0`.
    - If `non_resident == 1`:
      - If `name_length == 0 && non_res.lowest_vcn == 0`: set `out.data_size = non_res.data_size; out.has_unnamed_data = true;`.
      - Compute stream allocation:
        - `const bool comp_or_sparse = (attr->flags & 0x8001u) != 0 || attr->non_res.compression_unit > 0;`
        - If `comp_or_sparse`: `out.is_compressed_or_sparse = true;`
        - If `non_res.lowest_vcn == 0`:
          - If `comp_or_sparse && attr->non_res.data_runs_offset >= 72 && offset + 72 <= record_size`: read `u64 comp_sz` via `std::memcpy(&comp_sz, record_buf + offset + 64, 8)` and add `comp_sz` to `out.allocated_size`.
          - Else if `comp_or_sparse && attr->non_res.data_runs_offset < attr->length`: decode data runs and sum `!ex.sparse ? ex.cluster_count * bytes_per_cluster : 0`.
          - Else: add `attr->non_res.allocated_size` to `out.allocated_size`.
          - Set `out.has_allocated = true;`.
- In `MftRawReader::scan_volume`:
  - Pass `clus_sz` to `parse_mft_record`.
  - When `opts.include_system_meta == false`: keep existing skip `if (rec_idx < 16 && rec_idx != 5) continue;` and `if (nl.parent_frn == 5 && nl.name_utf8[0] == '$') continue;`.
  - When `opts.include_system_meta == true`: allow `rec_idx < 16` (mark `kRawFlagSystemMeta`) and `$`-prefixed entries under root (mark `kRawFlagSystemMeta`). Note: for `rec_idx < 16` records that carry no `$FILE_NAME` link, synthesize name for known metadata (`0 -> "$MFT"`, `2 -> "$LogFile"`, `6 -> "$Bitmap"`, `8 -> "$BadClus"`, etc.) under parent `5` if `parsed.allocated_size > 0`.
  - Populate `rr.allocated_size` when `opts.track_allocated`:
    - For `li == 0`: `rr.allocated_size = parsed.is_dir ? 0 : parsed.allocated_size;`
    - For `li > 0`: `rr.allocated_size = 0; rr.flags |= kRawFlagHardlinkDup;`
    - If `parsed.is_compressed_or_sparse`: `rr.flags |= kRawFlagCompressed;`
  - In `ExtPatch`: also accumulate `patch.allocated_size` and `patch.has_allocated`; when applying patch to `frn_to_first_idx`, add/set `rr.allocated_size` (only on primary link `li == 0`) so split `$ATTRIBUTE_LIST` files never drop their allocated size!

In `src/ntfs/dir_scanner.h/.cpp`:
- Add `struct DirScanOptions { bool track_allocated = false; u64 cluster_size = 4096; };` and defaulted parameter `DirScanOptions opts = {}` to `DirScanner::scan_root`.
- In `worker_fn`:
  - If `hfind == INVALID_HANDLE_VALUE && GetLastError() == ERROR_ACCESS_DENIED`, increment `std::atomic<u32> denied_dirs`.
  - If `opts.track_allocated && !is_dir`:
    - Default: `rr.allocated_size = (rr.file_size == 0) ? 0 : ((rr.file_size + clus - 1) / clus) * clus;`
    - If `fd.dwFileAttributes & (FILE_ATTRIBUTE_COMPRESSED | FILE_ATTRIBUTE_SPARSE_FILE | FILE_ATTRIBUTE_OFFLINE | FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS)`: call `GetCompressedFileSizeW` on extended full path and use the returned 64-bit value (setting `kRawFlagCompressed`).
- Assign `result.access_denied_dirs = denied_dirs.load()`.

- [ ] **Step 5: Build and run `hs_tests.exe`**

Run:
```powershell
cmd /c '"C:\Program Files\Microsoft Visual Studio\18\Enterprise\VC\Auxiliary\Build\vcvars64.bat" >nul && cmake --build --preset release'
.\build\release\hs_tests.exe
```
Expected: Clean `/W4` compile (0 warnings) and `0 failed` including `test_mft_allocated_and_hardlinks`.

- [ ] **Step 6: Commit Task 1**

```powershell
git add src/ntfs/volume_utils.h src/ntfs/volume_utils.cpp src/ntfs/mft_structures.h src/ntfs/mft_raw_reader.h src/ntfs/mft_raw_reader.cpp src/ntfs/dir_scanner.h src/ntfs/dir_scanner.cpp tests/test_main.cpp
git commit -m "feat(ntfs): add allocated size, hardlink dedup, and volume space geometry"
```

---

### Task 2: Implement `DiskTree` Core Engine, Instant Deletion Deduction & CSV Export

**Files:**
- Create: `src/analyzer/disk_tree.h`
- Create: `src/analyzer/disk_tree.cpp`
- Modify: `CMakeLists.txt:46-66` (add `src/analyzer/disk_tree.cpp` to `hs_engine`)
- Test: `tests/test_main.cpp`

**Interfaces:**
- Consumes: `hs::RawScanResult`, `hs::VolumeSpaceInfo`, `hs::StringArena`, `hs::ExtInterner`, `hs::FlatU64Map`, `hs::FileDatabase::extract_ext`
- Produces:
  - `enum DiskNodeFlags : u8 { kDiskNodeDir = 0x01, kDiskNodeAlive = 0x02, kDiskNodeHardlink = 0x04, kDiskNodeSystemMeta = 0x08, kDiskNodeVirtual = 0x10 };`
  - `struct DiskNode` (`static_assert(sizeof(DiskNode) == 56)`)
  - `struct ExtStat { u16 ext_id; u8 color_idx; u64 allocated_size; u64 logical_size; u32 file_count; };`
  - `struct DeletionDelta { u64 logical_freed; u64 allocated_freed; u32 files_removed; u32 folders_removed; };`
  - `class DiskTree`:
    - `static std::unique_ptr<DiskTree> build(RawScanResult&& scan, VolumeSpaceInfo space);`
    - `u32 root_id() const noexcept`, `u32 node_count() const noexcept`
    - `const DiskNode& node(u32 id) const noexcept`, `bool is_alive(u32 id) const noexcept`
    - `std::string_view name(u32 id) const noexcept`, `void get_full_path(u32 id, std::string& out) const`, `std::string get_full_path_str(u32 id) const`
    - `const std::vector<u32>& children_storage() const noexcept`, `std::span<const u32> children_of(u32 dir_id) const noexcept`
    - `const std::vector<u32>& files_by_size() const noexcept`
    - `const std::vector<ExtStat>& ext_stats() const noexcept`, `u8 ext_color_index(u16 ext_id) const noexcept`, `std::string_view ext_name(u16 ext_id) const noexcept`
    - `const VolumeSpaceInfo& space() const noexcept`, `double scan_ms() const noexcept`, `bool used_raw_mft() const noexcept`, `u32 access_denied_dirs() const noexcept`
    - `DeletionDelta mark_deleted(u32 node_id);`
    - `void append_virtual_node(std::string_view display_name, u64 allocated_bytes, u8 extra_flags);` (for `[系统保留 / 卷影副本]`)
    - `bool export_tree_csv(const std::wstring& path, u32 root_node = 0) const;`
    - `bool export_nodes_csv(const std::wstring& path, const std::vector<u32>& node_ids) const;`
    - `static u32 palette_rgb(u8 color_idx, bool dark_theme) noexcept;` (16-color deterministic palette shared by Extension Panel & Treemap)

- [ ] **Step 1: Create `src/analyzer/disk_tree.h` and register `src/analyzer/disk_tree.cpp` in `CMakeLists.txt`**

Define `DiskNodeFlags`, `DiskNode` (with `static_assert(sizeof(DiskNode) == 56)`), `ExtStat`, `DeletionDelta`, and `DiskTree` class declaration in `src/analyzer/disk_tree.h`. Add `src/analyzer/disk_tree.cpp` to `hs_engine` in `CMakeLists.txt`.

- [ ] **Step 2: Write failing unit tests `test_disk_tree_aggregation_and_deduction` and `test_disk_tree_csv_export` in `tests/test_main.cpp`**

```cpp
void test_disk_tree_aggregation_and_deduction() {
    std::printf("Running test_disk_tree_aggregation_and_deduction...\n");

    auto make_scan = [](bool include_sub_dir) {
        hs::RawScanResult scan;
        scan.volume.root_path = "D:";
        scan.volume.drive_letter = L'D';
        scan.volume.is_ntfs = true;
        scan.volume.used_raw_mft = true;
        scan.root_frn = 5;
        scan.success = true;

        auto add = [&](hs::u64 frn, hs::u64 pfrn, const char* nm, bool is_dir,
                       hs::u64 sz, hs::u64 alloc, hs::u8 flags = 0) {
            hs::RawRecord r{};
            r.frn = frn; r.parent_frn = pfrn; r.is_dir = is_dir ? 1 : 0;
            r.file_size = sz; r.allocated_size = alloc; r.flags = flags;
            r.date_modified = 134100000000000000ULL;
            r.name_off = scan.names.append(nm);
            r.name_len = static_cast<hs::u16>(std::strlen(nm));
            scan.records.push_back(r);
        };

        add(5, 5, "D:", true, 0, 0);
        add(10, 5, "Games", true, 0, 0);
        add(11, 5, "Docs", true, 0, 0);
        add(100, 10, "big.pak", false, 500000, 524288);
        add(101, 10, "big_link.pak", false, 500000, 0, hs::kRawFlagHardlinkDup);
        if (include_sub_dir) {
            add(12, 10, "DLC", true, 0, 0);
            add(102, 12, "patch.pak", false, 200000, 204800);
            add(103, 12, "movie.mp4", false, 300000, 307200);
        }
        add(104, 11, "notes.txt", false, 1000, 4096);
        return scan;
    };

    hs::VolumeSpaceInfo sp{};
    sp.total_bytes = 2000000;
    sp.used_bytes  = 1040384;
    sp.free_bytes  = 959616;
    sp.is_whole_volume = true;

    auto tree = hs::DiskTree::build(make_scan(true), sp);
    HS_EXPECT(tree != nullptr, "DiskTree::build succeeds");
    const hs::u32 root = tree->root_id();
    HS_EXPECT(tree->node(root).allocated_size == 524288ULL + 204800ULL + 307200ULL + 4096ULL,
              "Root allocated sums without double-counting hardlink dup");
    HS_EXPECT(tree->node(root).file_count == 5, "Root live file count = 5");
    HS_EXPECT(tree->node(root).folder_count == 3, "Root live subfolder count = 3 (Games, Docs, DLC)");

    // Children of root must be sorted descending by allocated_size: Games before Docs
    auto root_kids = tree->children_of(root);
    HS_EXPECT(root_kids.size() == 2 && tree->name(root_kids[0]) == "Games",
              "Root children sorted by allocated_size DESC");

    // Find DLC folder & delete entire subtree, then compare with freshly built tree without DLC!
    hs::u32 dlc_id = hs::kInvalidId;
    for (hs::u32 id = 0; id < tree->node_count(); ++id) {
        if (tree->name(id) == "DLC") { dlc_id = id; break; }
    }
    HS_EXPECT(dlc_id != hs::kInvalidId, "Found DLC node");
    HS_EXPECT(tree->get_full_path_str(dlc_id) == "D:\\Games\\DLC", "Full path reconstruction");

    const auto delta = tree->mark_deleted(dlc_id);
    HS_EXPECT(delta.allocated_freed == 204800ULL + 307200ULL, "Subtree delete freed exact bytes");
    HS_EXPECT(delta.files_removed == 2 && delta.folders_removed == 1, "Subtree delete counts");

    auto ref_tree = hs::DiskTree::build(make_scan(false), sp);
    HS_EXPECT(tree->node(root).allocated_size == ref_tree->node(ref_tree->root_id()).allocated_size,
              "After subtree deduction, root allocated matches fresh rebuild");
    HS_EXPECT(tree->node(root).logical_size == ref_tree->node(ref_tree->root_id()).logical_size,
              "After subtree deduction, root logical matches fresh rebuild");
    HS_EXPECT(tree->node(root).file_count == ref_tree->node(ref_tree->root_id()).file_count,
              "After subtree deduction, root file_count matches fresh rebuild");
    HS_EXPECT(tree->node(root).folder_count == ref_tree->node(ref_tree->root_id()).folder_count,
              "After subtree deduction, root folder_count matches fresh rebuild");

    // Verify CSV export with UTF-8 BOM + quoting
    wchar_t tmp[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, tmp);
    const std::wstring csv_path = std::wstring(tmp) + L"hs_disktree_test.csv";
    HS_EXPECT(tree->export_tree_csv(csv_path, root), "CSV export succeeds");
    FILE* f = _wfopen(csv_path.c_str(), L"rb");
    HS_EXPECT(f != nullptr, "CSV file readable");
    if (f) {
        hs::u8 bom[3] = {};
        const size_t n = std::fread(bom, 1, 3, f);
        std::fclose(f);
        HS_EXPECT(n == 3 && bom[0] == 0xEF && bom[1] == 0xBB && bom[2] == 0xBF, "CSV starts with UTF-8 BOM");
    }
    DeleteFileW(csv_path.c_str());
}
```

- [ ] **Step 3: Implement `src/analyzer/disk_tree.cpp`**

Implement all methods cleanly:
- `DiskTree::build`:
  1. Transfer `names_` from `scan.names` (`std::move`).
  2. Map `frn -> node_id` via `FlatU64Map` (insert directories first so files attach reliably; if root FRN missing, synthesize node 0 from `scan.volume.root_path`).
  3. Set `parent` for every non-root node (fallback to `root_id_` if parent FRN missing or self-loop detected via fast cycle check).
  4. Build flat CSR `children_` in 2 linear passes (`counts` -> prefix sums -> scatter).
  5. Iterative BFS from `root_id_` producing `order[]`, then reverse iterate `order[]` to accumulate `logical_size`, `allocated_size`, `file_count`, `folder_count`, and latest `mtime` into `parent`.
  6. Sort every directory's child span in `children_` by `(allocated_size DESC, logical_size DESC, is_dir DESC)`.
  7. Populate `files_by_size_` with all alive non-dir non-virtual nodes sorted by `(allocated_size DESC, logical_size DESC)`.
  8. Build `ext_stats_` + `ext_to_color_` mapping using category-based deterministic 16-color palette (`palette_rgb(idx, dark)`).
- `DiskTree::append_virtual_node`: appends a node under `root_id_`, inserts into `root_id_`'s child list (rebuilding root's child span cleanly at end of `children_`), adds `allocated_bytes` to `root_id_`, re-sorts root children.
- `DiskTree::mark_deleted`: iterative stack traversal marking subtree dead, updating `ext_stats_`, subtracting along `parent` chain up to `root_id_`, re-sorting each ancestor's child slice, adjusting `space_.used_bytes` / `space_.free_bytes`.
- `DiskTree::export_tree_csv` & `export_nodes_csv`: write UTF-8 BOM + header (`路径,类型,实际占用(字节),逻辑大小(字节),占比(%),文件数,目录数,修改时间`) + RFC 4180 escaped rows.

- [ ] **Step 4: Build and run `hs_tests.exe`**

Run:
```powershell
cmd /c '"C:\Program Files\Microsoft Visual Studio\18\Enterprise\VC\Auxiliary\Build\vcvars64.bat" >nul && cmake --build --preset release'
.\build\release\hs_tests.exe
```
Expected: All unit tests pass with 0 warnings.

- [ ] **Step 5: Commit Task 2**

```powershell
git add CMakeLists.txt src/analyzer/disk_tree.h src/analyzer/disk_tree.cpp tests/test_main.cpp
git commit -m "feat(analyzer): add compact CSR DiskTree with instant deduction and CSV export"
```

---

### Task 3: Implement `DiskScanner` Unified Volume/Folder Router

**Files:**
- Create: `src/analyzer/disk_scanner.h`
- Create: `src/analyzer/disk_scanner.cpp`
- Modify: `CMakeLists.txt` (add `src/analyzer/disk_scanner.cpp` to `hs_engine`)
- Test: `tests/test_main.cpp`

**Interfaces:**
- Consumes: `hs::enumerate_local_volumes`, `hs::query_volume_space`, `hs::is_process_elevated`, `hs::enable_volume_privileges`, `hs::MftRawReader`, `hs::DirScanner`, `hs::DiskTree`
- Produces:
  - `struct DiskScanTarget { std::string root_path; std::string display_label; std::string fs_name; wchar_t drive_letter = 0; bool is_ntfs = false; bool is_whole_volume = false; VolumeSpaceInfo space{}; };`
  - `struct DiskScanResult { std::unique_ptr<DiskTree> tree; bool success = false; bool used_raw_mft = false; double elapsed_ms = 0.0; std::string error_msg; };`
  - `class DiskScanner`:
    - `static std::vector<DiskScanTarget> enumerate_targets();` (fixed + removable drives with space info & volume labels)
    - `static DiskScanTarget make_folder_target(std::string_view folder_path);`
    - `static DiskScanResult scan(const DiskScanTarget& target, const ScanProgressCb& progress_cb = nullptr, const std::atomic<bool>* cancel_flag = nullptr);`
    - `static void reconcile_unattributed_space(DiskTree& tree);` (adds `[系统保留 / 卷影副本]` virtual node when `is_whole_volume && space.used_bytes > root.allocated_size + 16 MB`)

- [ ] **Step 1: Create `src/analyzer/disk_scanner.h` and register `src/analyzer/disk_scanner.cpp` in `CMakeLists.txt`**

- [ ] **Step 2: Write failing unit test `test_disk_scanner_folder_and_placeholder` in `tests/test_main.cpp`**

Create a small temp folder with 2 subdirectories and 3 known files (including a 16 KB file and a 0-byte file), scan via `DiskScanner::scan(DiskScanner::make_folder_target(...))`, assert `tree != nullptr`, `file_count == 3`, `folder_count == 2`, `logical_size == exact sum`, `allocated_size >= logical_size`; then test `DiskScanner::reconcile_unattributed_space()` on a synthetic whole-volume tree where `used_bytes = root.allocated + 50 MB` and verify `[系统保留 / 卷影副本]` virtual node is created with exact `50 MB` allocated and `kDiskNodeVirtual | kDiskNodeSystemMeta`.

- [ ] **Step 3: Implement `src/analyzer/disk_scanner.cpp`**

- `enumerate_targets()`: calls `enumerate_local_volumes(true)` and enriches each drive with `query_volume_space(v.root_path, true)`.
- `make_folder_target()`: trims trailing backslash (except `X:\`), queries `query_volume_space(folder_path, false)` to get accurate `cluster_size` for the underlying volume.
- `scan()`:
  - Queries fresh `VolumeSpaceInfo`.
  - If `target.is_whole_volume && target.is_ntfs && is_process_elevated()`: calls `enable_volume_privileges()` + `MftRawReader::scan_volume(vol, progress_cb, cancel_flag, MftScanOptions{true, true})`. If `!raw.success` (and not cancelled), falls back cleanly to `DirScanner::scan_root`.
  - Otherwise calls `DirScanner::scan_root(vol, 0, progress_cb, cancel_flag, DirScanOptions{true, space.cluster_size})`.
  - If cancelled, returns `success = false`.
  - Builds `DiskTree`, calls `reconcile_unattributed_space(*tree)`, returns `DiskScanResult`.

- [ ] **Step 4: Build and run `hs_tests.exe`**

Run:
```powershell
cmd /c '"C:\Program Files\Microsoft Visual Studio\18\Enterprise\VC\Auxiliary\Build\vcvars64.bat" >nul && cmake --build --preset release'
.\build\release\hs_tests.exe
```
Expected: PASS, 0 warnings.

- [ ] **Step 5: Commit Task 3**

```powershell
git add CMakeLists.txt src/analyzer/disk_scanner.h src/analyzer/disk_scanner.cpp tests/test_main.cpp
git commit -m "feat(analyzer): add unified DiskScanner routing Raw MFT and DirScanner"
```

---

### Task 4: Implement `CleanupAdvisor` (Safety Guardrails & Cache/Junk Rules)

**Files:**
- Create: `src/analyzer/cleanup_advisor.h`
- Create: `src/analyzer/cleanup_advisor.cpp`
- Modify: `CMakeLists.txt` (add `src/analyzer/cleanup_advisor.cpp` to `hs_engine`)
- Test: `tests/test_main.cpp`

**Interfaces:**
- Consumes: `hs::DiskTree`, `hs::DiskNode`, `hs::DiskNodeFlags`
- Produces:
  - `enum class DeletionSafety : u8 { Safe = 0, Caution, CriticalProtected, ReadOnlyBlocked };`
  - `DeletionSafety assess_deletion_safety(std::string_view full_path, u8 node_flags);`
  - `enum class CleanupCategory : u8 { SystemTemp = 0, AppAndGpuCache, DevBuildCache, LargeJunkFiles, Count };`
  - `struct CleanupItem { u32 node_id; CleanupCategory category; DeletionSafety safety; u64 allocated_size; u32 file_count; std::string reason; };`
  - `struct CleanupReport { std::vector<CleanupItem> items; std::array<u64, 4> category_bytes{}; u64 total_reclaimable_bytes = 0; };`
  - `class CleanupAdvisor { public: static CleanupReport analyze(const DiskTree& tree, u64 large_junk_min_bytes = 100ULL * 1024ULL * 1024ULL); };`

- [ ] **Step 1: Create `src/analyzer/cleanup_advisor.h` and register `src/analyzer/cleanup_advisor.cpp` in `CMakeLists.txt`**

- [ ] **Step 2: Write failing unit test `test_cleanup_advisor_and_safety` in `tests/test_main.cpp`**

Verify:
- `assess_deletion_safety("C:\\", kDiskNodeDir | kDiskNodeAlive) == DeletionSafety::ReadOnlyBlocked`
- `assess_deletion_safety("C:\\$MFT", kDiskNodeSystemMeta | kDiskNodeAlive) == DeletionSafety::ReadOnlyBlocked`
- `assess_deletion_safety("C:\\Windows\\System32\\ntoskrnl.exe", kDiskNodeAlive) == DeletionSafety::CriticalProtected`
- `assess_deletion_safety("C:\\pagefile.sys", kDiskNodeAlive) == DeletionSafety::CriticalProtected`
- `assess_deletion_safety("D:\\Proj\\.git", kDiskNodeDir | kDiskNodeAlive) == DeletionSafety::Caution`
- `assess_deletion_safety("D:\\Proj\\node_modules", kDiskNodeDir | kDiskNodeAlive) == DeletionSafety::Safe`
- Synthetic `DiskTree` containing `C:\Windows\Temp\a.tmp` (50 MB), `C:\Proj\node_modules\pkg\node_modules\inner` (200 MB total — verify nested `node_modules` is pruned and only outer `node_modules` reported once!), `C:\Users\me\AppData\Local\NVIDIA\DXCache\s.bin` (80 MB), and `C:\Users\me\Downloads\ubuntu.iso` (150 MB): `CleanupAdvisor::analyze(*tree)` finds all 4 categories, prunes nested `node_modules`, and sums `total_reclaimable_bytes` accurately.

- [ ] **Step 3: Implement `src/analyzer/cleanup_advisor.cpp`**

- Case-insensitive normalized path matching helper (converting `/` -> `\`, trimming trailing `\`).
- `assess_deletion_safety`: implements exact rules from Spec §4.3.1.
- `CleanupAdvisor::analyze`: iterative DFS stack over `tree` from `root_id()`:
  - Skip dead / virtual / `$MFT` metadata (note: `$Recycle.Bin` is matched as `SystemTemp` if non-empty!).
  - When a directory matches a rule (`Windows\Temp`, `AppData\Local\Temp`, `$Recycle.Bin`, `SoftwareDistribution\Download`, `Windows\Logs`, `Minidump`, `CrashDumps`, `WER`, browser `Cache`/`Cache_Data`/`Code Cache`/`GPUCache`, `DXCache`/`GLCache`/`D3DSCache`, `node_modules`, `.nuget\packages`, `.gradle\caches`, `.cargo\registry\cache`, `__pycache__`, `DerivedDataCache`, `Intermediate`, `Saved\Logs`, `Saved\Crashes`, `Library\Artifacts`, `target\debug`, `build` containing `CMakeCache.txt` child), emit `CleanupItem` (if `allocated_size > 0`) and **do NOT push its children** (automatic nested deduplication!).
  - For unmatched files with `allocated_size >= large_junk_min_bytes`: check `.dmp`/`.mdmp`/`.tmp`/`.bak`/`.old`/`.log` or `.iso`/`.msi`/`.exe` inside `Downloads`.
  - Sort `report.items` by `allocated_size DESC` and tally `category_bytes` & `total_reclaimable_bytes`.

- [ ] **Step 4: Build and run `hs_tests.exe`**

Run:
```powershell
cmd /c '"C:\Program Files\Microsoft Visual Studio\18\Enterprise\VC\Auxiliary\Build\vcvars64.bat" >nul && cmake --build --preset release'
.\build\release\hs_tests.exe
```
Expected: PASS, 0 warnings.

- [ ] **Step 5: Commit Task 4**

```powershell
git add CMakeLists.txt src/analyzer/cleanup_advisor.h src/analyzer/cleanup_advisor.cpp tests/test_main.cpp
git commit -m "feat(analyzer): add CleanupAdvisor with safety guardrails and cache rule engine"
```

---

### Task 5: Implement `DuplicateFinder` Three-Stage Large Duplicate Detector

**Files:**
- Create: `src/analyzer/duplicate_finder.h`
- Create: `src/analyzer/duplicate_finder.cpp`
- Modify: `CMakeLists.txt` (add `src/analyzer/duplicate_finder.cpp` to `hs_engine`)
- Test: `tests/test_main.cpp`

**Interfaces:**
- Consumes: `hs::DiskTree`, `hs::utf8_to_utf16`, Windows `BCrypt` (`bcrypt.h`, already linked in `hs_engine`)
- Produces:
  - `struct DuplicateSearchOptions { u64 min_file_size = 10ULL * 1024ULL * 1024ULL; u32 max_threads = 0; };`
  - `struct DuplicateCandidate { u32 node_id = kInvalidId; std::string full_path; u64 logical_size = 0; u64 allocated_size = 0; u64 mtime = 0; };`
  - `struct DuplicateGroup { std::array<u8, 32> sha256{}; u64 logical_size = 0; u64 allocated_size = 0; u64 wasted_bytes = 0; std::vector<u32> node_ids; };`
  - `struct DuplicateProgress { u32 stage = 1; u64 processed = 0; u64 total = 0; };`
  - `using DuplicateProgressCb = std::function<void(const DuplicateProgress&)>;`
  - `class DuplicateFinder`:
    - `static std::vector<DuplicateCandidate> collect_candidates(const DiskTree& tree, u64 min_file_size);`
    - `static std::vector<DuplicateGroup> find_duplicates(const std::vector<DuplicateCandidate>& candidates, const DuplicateSearchOptions& opts, const DuplicateProgressCb& progress_cb = nullptr, const std::atomic<bool>* cancel_flag = nullptr);`

- [ ] **Step 1: Create `src/analyzer/duplicate_finder.h` and register `src/analyzer/duplicate_finder.cpp` in `CMakeLists.txt`**

- [ ] **Step 2: Write failing unit test `test_duplicate_finder_three_stage` in `tests/test_main.cpp`**

Create a temp directory with 5 synthetic files (~256 KB each, using `min_file_size = 100 KB`):
1. `dup_a.bin` and `dup_b.bin`: byte-for-byte identical (256 KB).
2. `head_same_tail_diff.bin`: same 256 KB size and identical first 100 KB as `dup_a`, different last byte.
3. `head_tail_same_mid_diff.bin`: same 256 KB size and identical first 70 KB + last 70 KB as `dup_a`, different byte at offset 128 KB (adversarial test for Stage 2 vs Stage 3!).
4. `small.bin`: 10 KB (below threshold).
Scan via `DiskScanner::scan`, call `collect_candidates` + `find_duplicates`, assert:
- Exactly 1 `DuplicateGroup` returned containing ONLY `dup_a.bin` and `dup_b.bin` (0 false positives!).
- `group.wasted_bytes == group.allocated_size`.
- Calling `find_duplicates` with `cancel_flag = true` returns immediately with empty result.

- [ ] **Step 3: Implement `src/analyzer/duplicate_finder.cpp`**

- Helper `open_file_read_seq(const std::string& utf8_path)` supporting `\\?\` extended prefix for paths > 240 chars, `FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE`, `FILE_FLAG_SEQUENTIAL_SCAN`.
- Helper `BcryptSha256` RAII wrapper using `BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0)` (one provider handle per worker thread!) and `BCryptCreateHash` / `BCryptHashData` / `BCryptFinishHash`.
- Stage 1: Group `candidates` by `logical_size` in `std::unordered_map<u64, std::vector<size_t>>`; keep buckets with `size() >= 2`.
- Stage 2: Parallel worker threads (clamped to `2..8` threads) compute partial SHA-256 over head `[0, 64KB)`, mid `[size/2 - 32KB, +64KB)`, tail `[size - 64KB, size)` (if `size <= 192KB`, just hash the whole file once and skip Stage 3 for those!). Group by `(logical_size, partial_hash)` and discard singletons.
- Stage 3: Parallel worker threads stream 1 MB chunks to compute full SHA-256 for remaining multi-file buckets, verify total bytes read == `logical_size`, group by `(logical_size, full_hash)`, emit `DuplicateGroup` for groups with `>= 2` members, sort by `wasted_bytes DESC`.

- [ ] **Step 4: Build and run `hs_tests.exe`**

Run:
```powershell
cmd /c '"C:\Program Files\Microsoft Visual Studio\18\Enterprise\VC\Auxiliary\Build\vcvars64.bat" >nul && cmake --build --preset release'
.\build\release\hs_tests.exe
```
Expected: PASS, 0 warnings.

- [ ] **Step 5: Commit Task 5**

```powershell
git add CMakeLists.txt src/analyzer/duplicate_finder.h src/analyzer/duplicate_finder.cpp tests/test_main.cpp
git commit -m "feat(analyzer): add 3-stage BCrypt SHA-256 DuplicateFinder"
```

---

### Task 6: Implement `TreemapLayout` Algorithm & Win32 `TreemapControl`

**Files:**
- Create: `src/analyzer/treemap_layout.h`
- Create: `src/analyzer/treemap_layout.cpp`
- Create: `src/ui/treemap_control.h`
- Create: `src/ui/treemap_control.cpp`
- Modify: `CMakeLists.txt` (add `src/analyzer/treemap_layout.cpp` to `hs_engine` and `src/ui/treemap_control.cpp` to `HyperSearch`)
- Test: `tests/test_main.cpp`

**Interfaces:**
- Consumes: `hs::DiskTree`, `hs::ThemePalette`
- Produces:
  - `struct TreemapRect { u32 node_id = kInvalidId; float x0 = 0, y0 = 0, x1 = 0, y1 = 0; u8 color_idx = 0; u8 depth = 0; bool is_dir = false; bool is_grouped = false; };`
  - `struct TreemapOptions { int max_depth = 4; float min_rect_area = 16.0f; float tiny_item_area = 4.0f; int max_rects = 25000; };`
  - `void compute_squarified_treemap(const DiskTree& tree, u32 root_node_id, float width, float height, std::vector<TreemapRect>& out_rects, const TreemapOptions& opts = {});`
  - `class TreemapControl`:
    - `bool create(HWND parent, HINSTANCE hinst, const ThemePalette* theme, int ctrl_id);`
    - `void destroy();`
    - `HWND hwnd() const noexcept;`
    - `void set_theme(const ThemePalette* theme);`
    - `void set_data(const DiskTree* tree, u32 drill_root_id);`
    - `void set_selected_node(u32 node_id);`
    - `void set_highlight_ext(u16 ext_id);` (`kInvalidExt` = `0xFFFF` means none)
    - `void rebuild_bitmap();`
    - Callbacks: `std::function<void(u32 node_id)> on_select;`, `std::function<void(u32 dir_id)> on_drill;`, `std::function<void(u32 node_id, POINT screen_pt)> on_context_menu;`

- [ ] **Step 1: Create `src/analyzer/treemap_layout.h` & `src/analyzer/treemap_layout.cpp` and register in `CMakeLists.txt`**

- [ ] **Step 2: Write failing unit test `test_treemap_layout_invariants` in `tests/test_main.cpp`**

Test 4 scenarios:
1. Normal multi-level `DiskTree` on `800 x 300` viewport: every output rect has `0 <= x0 < x1 <= 800`, `0 <= y0 < y1 <= 300`, no NaN, leaf rectangles are pairwise non-overlapping (within `1e-3f` epsilon).
2. Extreme skew (1 file of 10 GB + 200 tiny files of 4 KB): tiny tail collapses into grouped block(s) without emitting 200 sub-pixel slivers.
3. Resident-only directory (all children have `allocated_size == 0`, `logical_size > 0`): layout automatically falls back to `logical_size` and produces non-empty rects!
4. Zero/negative canvas (`0 x 300`) or empty tree: safely returns empty `out_rects` without crash or NaN.

- [ ] **Step 3: Implement `src/analyzer/treemap_layout.cpp`**

- Weight helper: `use_logical = (root.allocated_size == 0 && root.logical_size > 0)`.
- Classic Bruls-Huizing-van Wijk `squarify()` loop slicing either along shorter side `w` or `h`, comparing `worst_aspect(row)` before/after appending next child.
- Recursive subdivision up to `opts.max_depth` for directory blocks with area `>= opts.min_rect_area` and `width >= 6 && height >= 6`, insetting by `1.0f` px when `width >= 12 && height >= 12` to show folder framing.
- When remaining tail items each have projected area `< opts.tiny_item_area`, coalesce remaining tail into one `is_grouped = true` rect belonging to the parent directory.

- [ ] **Step 4: Implement `src/ui/treemap_control.h` and `src/ui/treemap_control.cpp`**

- Custom Win32 window class `L"HyperSearchTreemapControl"`.
- Maintain `HBITMAP dib_`, `u32* dib_bits_`, `int dib_w_`, `int dib_h_`, `std::vector<TreemapRect> rects_`, `std::vector<int> pixel_to_rect_` (or fast reverse-order linear/grid hit-test over leaf rects), `u32 hovered_node_`, `u32 selected_node_`, `u16 highlight_ext_`.
- `rebuild_bitmap()`:
  - Calls `compute_squarified_treemap`.
  - Allocates top-down 32-bit `CreateDIBSection` matching client size.
  - Renders each leaf rect with crisp **Cushion Shading** (lightweight parabolic intensity `I = ambient + diffuse * nx * lx + ...` over `[x0..x1) x [y0..y1)`) using `DiskTree::palette_rgb(r.color_idx, dark)`, dimming non-matching rects when `highlight_ext_ != 0xFFFF`, and drawing 1px subtle borders.
- `WM_PAINT`: `BitBlt` cached `dib_` to `hdc`, then overlay:
  - Highlight rectangle around `selected_node_` (if visible in current `rects_` or ancestor of visible rects, computed via union bounding box in `rects_`) in vibrant accent/yellow 2px border.
  - White 1px border around `hovered_rect_` + crisp semi-opaque/solid rounded info pill near bottom-left/top-right showing hovered file's `full_path` + `allocated_size` + `%`.
- Mouse events: `WM_MOUSEMOVE` + `TrackMouseEvent(TME_LEAVE)` for hover updates (`InvalidateRect(hwnd_, nullptr, FALSE)` — zero flicker!), `WM_LBUTTONDOWN` fires `on_select`, `WM_LBUTTONDBLCLK` fires `on_drill` (on clicked dir or clicked file's parent dir), `WM_RBUTTONUP` fires `on_context_menu`.

- [ ] **Step 5: Build and run `hs_tests.exe`**

Run:
```powershell
cmd /c '"C:\Program Files\Microsoft Visual Studio\18\Enterprise\VC\Auxiliary\Build\vcvars64.bat" >nul && cmake --build --preset release'
.\build\release\hs_tests.exe
```
Expected: Clean `/W4` compile and all tests pass including `test_treemap_layout_invariants`.

- [ ] **Step 6: Commit Task 6**

```powershell
git add CMakeLists.txt src/analyzer/treemap_layout.h src/analyzer/treemap_layout.cpp src/ui/treemap_control.h src/ui/treemap_control.cpp tests/test_main.cpp
git commit -m "feat(ui): add Squarified TreemapLayout engine and DIBSection Cushion TreemapControl"
```

---

### Task 7: Extend Shell Integration & Implement `DiskAnalyzerWindow`

**Files:**
- Modify: `src/ui/shell_integration.h:1-31`
- Modify: `src/ui/shell_integration.cpp:339-360`
- Create: `src/ui/disk_analyzer_window.h`
- Create: `src/ui/disk_analyzer_window.cpp`
- Modify: `CMakeLists.txt` (add `src/ui/disk_analyzer_window.cpp` to `HyperSearch`)

**Interfaces:**
- Consumes: `hs::DiskTree`, `hs::DiskScanner`, `hs::CleanupAdvisor`, `hs::DuplicateFinder`, `hs::TreemapControl`, `hs::IconCache`, `hs::ThemePalette`, `hs::shell::*`
- Produces:
  - In `hs::shell`:
    - `bool permanent_delete_files(HWND hwnd, const std::vector<std::wstring>& paths);`
    - `bool path_exists_on_disk(const std::wstring& full_path) noexcept;` (handles `\\?\` extended paths)
    - `bool pick_folder_dialog(HWND owner, std::wstring& out_folder);` (modern `IFileDialog` with `FOS_PICKFOLDERS`)
  - `class DiskAnalyzerWindow`:
    - `explicit DiskAnalyzerWindow(HINSTANCE hinst, bool dark_theme, std::function<void(const std::string&)> on_search_in_main, std::function<void()> on_relaunch_admin, std::function<void()> on_closed);`
    - `~DiskAnalyzerWindow();`
    - `bool create_and_show(HWND reference_wnd = nullptr);`
    - `void bring_to_front();`
    - `void close_and_destroy();`
    - `void apply_theme(bool dark);`
    - `bool is_open() const noexcept;`
    - `HWND hwnd() const noexcept;`
    - `bool handle_accelerator(const MSG& msg);`

- [ ] **Step 1: Extend `src/ui/shell_integration.h` and `src/ui/shell_integration.cpp`**

Implement:
- `permanent_delete_files`: uses `SHFileOperationW` with `FO_DELETE`, `FOF_NOCONFIRMATION` (because our analyzer already displayed our explicit safety-checked confirmation dialog with exact size/count & protected-path warnings!), allowing standard Windows progress dialog for large folders.
- `path_exists_on_disk`: prepends `\\?\` if `full_path.size() > 240` and not already prefixed; returns `GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES`.
- `pick_folder_dialog`: creates `CLSID_FileOpenDialog` (`IFileDialog`), sets `FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST`, shows modal over `owner`, retrieves `SIGDN_FILESYSPATH`.

- [ ] **Step 2: Create `src/ui/disk_analyzer_window.h`**

Define `DiskAnalyzerWindow` with clean private state:
- Window/controls: top target combo (`combo_target_`), buttons (`btn_scan_`, `btn_refresh_`, `btn_export_`, `btn_elevate_`), custom-painted capacity bar rect; left mode tab control (`tab_mode_`: 目录树 / 文件视图 / 清理建议 / 重复大文件) + per-tab sub-toolbar controls (file view filter edit/ext/min-size combo, cleanup category pills + recycle selected button, duplicate min-size combo + scan/cancel + keep strategy combo + delete checked button); 4 virtual ListViews (`lv_tree_`, `lv_files_`, `lv_cleanup_`, `lv_dups_`) + right extension summary ListView (`lv_ext_`); breadcrumb bar (`btn_up_`, `btn_root_`, `btn_toggle_tm_`, breadcrumb text) + `TreemapControl treemap_`; bottom `statusbar_`.
- Splitter geometry: `float right_split_ratio_ = 0.25f;`, `float bottom_split_ratio_ = 0.34f;`, `bool treemap_visible_ = true;`, drag tracking state (`DraggingSplitter::None / Vertical / Horizontal`).
- Data state (UI-thread owned):
  - `std::unique_ptr<DiskTree> tree_;`
  - `u32 drill_root_ = 0;`
  - `u16 active_ext_filter_ = 0xFFFFu;`
  - `struct VisibleRow { u32 node_id; u16 depth; bool expanded; };` + `std::vector<VisibleRow> tree_rows_;`
  - `std::vector<u32> filtered_files_;` + file view sort column/order
  - `CleanupReport cleanup_report_;` + active category filter + checked set
  - `std::vector<DuplicateGroup> dup_groups_;` + flattened `struct DupRow { u32 group_idx; u32 node_id; bool checked; };` + `std::vector<DupRow> dup_rows_;`
- Background workers:
  - `std::thread scan_thread_;`, `std::atomic<bool> scan_cancel_{false};`, `std::atomic<u64> scan_gen_{0};`, mutex handoff slot (`ready_scan_`).
  - `std::thread dup_thread_;`, `std::atomic<bool> dup_cancel_{false};`, `std::atomic<u64> dup_gen_{0};`, mutex handoff slot (`ready_dups_`).
- Custom `WM_APP` messages: `WM_DA_SCAN_PROGRESS`, `WM_DA_SCAN_DONE`, `WM_DA_DUP_PROGRESS`, `WM_DA_DUP_DONE`, `WM_DA_ICON_READY`.

- [ ] **Step 3: Implement `src/ui/disk_analyzer_window.cpp`**

Implement cleanly in logical sections:
1. **Window creation, theme, DPI (`WM_DPICHANGED`), and responsive `layout()`** with draggable vertical (left/ext panel) and horizontal (upper/treemap) splitters (`WM_SETCURSOR`, `WM_LBUTTONDOWN`, `WM_MOUSEMOVE`, `WM_LBUTTONUP`).
2. **Drive/Folder selection & async scanning**:
   - Populate `combo_target_` via `DiskScanner::enumerate_targets()` + trailing `L"浏览选择任意文件夹..."`.
   - Picking the browse item calls `shell::pick_folder_dialog()` and starts scanning that folder immediately.
   - `start_scan()`: cancels previous scan & dup worker, launches `scan_thread_`, updates capacity bar & status bar on `WM_DA_SCAN_PROGRESS`, and on `WM_DA_SCAN_DONE` takes ownership of `DiskTree`, runs `CleanupAdvisor::analyze(*tree_)` (fast <5ms), initializes `tree_rows_` (root expanded 1 level), `filtered_files_`, `lv_ext_`, `treemap_.set_data(tree_.get(), root)`, and paints capacity bar!
3. **Virtual Tree-List (`lv_tree_`)**:
   - `toggle_expand_row(int row_idx)`: expand inserts alive children (`depth + 1`) right after `row_idx`; collapse erases contiguous following rows with `depth > row.depth`; updates `ListView_SetItemCountEx(..., LVSICF_NOINVALIDATEALL)` + invalidates.
   - `reveal_and_select_node(u32 target_id)` (called from Treemap click!): walks `parent` chain up to `root_id()`, expands each ancestor in `tree_rows_`, selects & `ListView_EnsureVisible` the target row!
   - `NM_CUSTOMDRAW` on `lv_tree_`:
     - Column 0 (`名称`): draw indentation `depth * scale_dpi(16, dpi)`, clickable expand chevron `▾`/`▸` for non-empty dirs, 16x16 system icon from `IconCache`, and UTF-8 filename (muted/amber for `SystemMeta`/`Virtual`/`CriticalProtected`).
     - Column 1 (`占比`): draw percentage progress bar (colored smoothly by theme accent or warning hue for >25%) + right-aligned `XX.X%` label.
     - Remaining columns: `实际占用`, `逻辑大小`, `文件数`, `目录数`, `修改时间`.
   - Clicking chevron region in `WM_NOTIFY / NM_CLICK` toggles expand/collapse directly (just like WizTree!).
4. **File View (`lv_files_`), Cleanup Advisor (`lv_cleanup_`), Duplicate Finder (`lv_dups_`), Extension Panel (`lv_ext_`)**:
   - File View: real-time filter on keyword (case-insensitive substring), extension, and min-size (`0 / 10MB / 100MB / 1GB`), column-header sorting.
   - Cleanup Advisor: category filter (`全部 / 系统临时 / 浏览器与显卡 / 开发缓存 / 大冗余文件`), checkable items (click checkbox or Space), one-click `移入回收站` & `打开目录`.
   - Duplicate Finder: min-size dropdown (`10MB / 50MB / 100MB / 500MB`), `开始查重 / 停止`, progress text in sub-toolbar, auto-check strategy (`保留最早 / 保留最新 / 保留最短路径`) checking all non-kept copies in every group, `删除已勾选副本` safely recycling them!
   - Extension Panel: `NM_CUSTOMDRAW` draws 10x10 color swatch from `DiskTree::palette_rgb(stat.color_idx, dark)` next to `.ext`, plus `%`, `实际占用`, `文件数`. Single-click highlights extension in Treemap (click again clears); double-click switches to File View filtered by that extension!
5. **Safe Deletion & Instant Tree Deduction (`delete_nodes(std::vector<u32> ids, bool permanent)`)**:
   - Deduplicate selected ancestors (if a parent dir is selected, ignore its descendants).
   - Run `assess_deletion_safety` on every item:
     - Filter/block any `ReadOnlyBlocked` with clear `MessageBoxW` explanation.
     - If any `CriticalProtected` present: show `MB_ICONWARNING | MB_YESNO | MB_DEFBUTTON2` confirmation listing protected paths and total size.
     - If `permanent`: always show `MB_ICONWARNING | MB_YESNO | MB_DEFBUTTON2` confirmation clearly stating permanent deletion cannot be undone.
   - Execute `shell::recycle_files` or `shell::permanent_delete_files`.
   - Verify each path with `!shell::path_exists_on_disk(wpath)`: call `tree_->mark_deleted(id)` ONLY for confirmed-gone items, tally locked/failed count.
   - Refresh ALL views cleanly: prune dead entries from `tree_rows_`, `filtered_files_`, `cleanup_report_` (and recompute category totals), `dup_groups_` / `dup_rows_` (dropping any group with `< 2` alive members!), refresh `lv_ext_`, `treemap_.set_data(...)`, capacity bar, and status bar!
6. **Context Menu & CSV Export**:
   - Right-click in any ListView or Treemap opens a crisp menu: `打开`, `打开所在文件夹`, `在 HyperSearch 中搜索此目录`, `复制完整路径`, separator, `删除到回收站 (Del)`, `永久删除 (Shift+Del)`, separator, `Explorer 原生右键菜单...` (which invokes `shell::show_context_menu` and checks existence afterward to deduct if user deleted via shell menu!).
   - Export CSV button opens `GetSaveFileNameW` (`*.csv`) and calls `tree_->export_tree_csv` (on Tree tab) or `tree_->export_nodes_csv` (on File/Cleanup/Dup tabs).

- [ ] **Step 4: Register `src/ui/disk_analyzer_window.cpp` in `CMakeLists.txt` and build**

Run:
```powershell
cmd /c '"C:\Program Files\Microsoft Visual Studio\18\Enterprise\VC\Auxiliary\Build\vcvars64.bat" >nul && cmake --build --preset release'
```
Expected: Clean `/W4` build of `HyperSearch.exe` with 0 warnings.

- [ ] **Step 5: Commit Task 7**

```powershell
git add CMakeLists.txt src/ui/shell_integration.h src/ui/shell_integration.cpp src/ui/disk_analyzer_window.h src/ui/disk_analyzer_window.cpp
git commit -m "feat(ui): implement WizTree-style DiskAnalyzerWindow and shell deletion helpers"
```

---

### Task 8: Integrate `DiskAnalyzerWindow` into `MainWindow`, Scoped Accelerators & Full Verification

**Files:**
- Modify: `src/ui/main_window.h:50-165`
- Modify: `src/ui/main_window.cpp:25-90,140-160,260-360,380-470,1100-1250,1570-1643`
- Modify: `CMakeLists.txt:2` (bump `VERSION` to `0.3.0`)

**Interfaces:**
- Consumes: `hs::DiskAnalyzerWindow`
- Produces:
  - Menu `工具(T) -> 磁盘空间分析 (WizTree)...\tCtrl+D` (`kCmdToolsDiskAnalyzer`)
  - Toolbar button `btn_disk_analyzer_` (`L"空间"`, ID `kIdBtnDiskAnalyzer`) right next to `btn_preview_`
  - Tray menu entry `kCmdTrayDiskAnalyzer` (`L"磁盘空间分析..."`)
  - `MainWindow::open_disk_analyzer()`
  - Scoped `MainWindow::run_message_loop()` routing shortcuts to `MainWindow` vs `DiskAnalyzerWindow` based on `GetAncestor(msg.hwnd, GA_ROOT)`!

- [ ] **Step 1: Add `DiskAnalyzerWindow` integration to `src/ui/main_window.h` and `src/ui/main_window.cpp`**

- Add `std::unique_ptr<DiskAnalyzerWindow> disk_analyzer_;` and `HWND btn_disk_analyzer_ = nullptr;` to `MainWindow`.
- Add `kIdBtnDiskAnalyzer = 1011`, `kCmdToolsDiskAnalyzer = 2504`, `kCmdTrayDiskAnalyzer = 2706`.
- In `create_menus()`: add `磁盘空间分析 (WizTree)...\tCtrl+D` at top of `工具(&T)` menu.
- In `create_controls()` & `layout()` & `apply_theme()`: add compact push button `L"空间"` immediately to the left of `btn_preview_` (height `bar_h`, font `theme_.font_ui`); forward `apply_theme(dark)` to `disk_analyzer_` when open.
- In `open_disk_analyzer()`:
  - If `disk_analyzer_ && disk_analyzer_->is_open()`, call `disk_analyzer_->bring_to_front()`.
  - Else construct `DiskAnalyzerWindow` with:
    - `on_search_in_main`: sets `edit_search_` to `"<folder>\\" `, shows & activates `hwnd_`, triggers `schedule_query()`.
    - `on_relaunch_admin`: calls `relaunch_as_admin()`.
    - `on_closed`: schedules cleanup / resets `disk_analyzer_` safely (e.g., via `PostMessageW(hwnd_, WM_DISK_ANALYZER_CLOSED, 0, 0)` so we never destroy `DiskAnalyzerWindow` synchronously inside its own `WM_DESTROY`!).
- In `WM_DESTROY` & `~MainWindow()`: cleanly close & destroy `disk_analyzer_`.
- In `run_message_loop()`:
  ```cpp
  if (msg.message == WM_KEYDOWN || msg.message == WM_SYSKEYDOWN) {
      const HWND root_wnd = GetAncestor(msg.hwnd, GA_ROOT);
      if (disk_analyzer_ && disk_analyzer_->is_open() && root_wnd == disk_analyzer_->hwnd()) {
          if (disk_analyzer_->handle_accelerator(msg)) continue;
      } else if (root_wnd == hwnd_) {
          // Existing MainWindow shortcuts + Ctrl+D -> kCmdToolsDiskAnalyzer
      }
  }
  ```
- Bump `project(HyperSearch VERSION 0.3.0 LANGUAGES CXX)` in `CMakeLists.txt`.

- [ ] **Step 2: Build all targets and run full unit test suite**

Run:
```powershell
cmd /c '"C:\Program Files\Microsoft Visual Studio\18\Enterprise\VC\Auxiliary\Build\vcvars64.bat" >nul && cmake --build --preset release'
.\build\release\hs_tests.exe
```
Expected:
- All 4 targets (`HyperSearch.exe`, `hs.exe`, `hs_tests.exe`, `hs_bench.exe`) compile & link with 0 warnings and 0 errors.
- `hs_tests.exe` prints `0 failed` with all existing tests + all 6 new disk analyzer tests passing.

- [ ] **Step 3: Smoke test real drive/folder scan via unit test / CLI sanity & verify git status**

Run `git status` and `git diff --stat` to verify only clean, intended files are modified.

- [ ] **Step 4: Commit Task 8**

```powershell
git add CMakeLists.txt src/ui/main_window.h src/ui/main_window.cpp
git commit -m "feat(ui): integrate DiskAnalyzerWindow into MainWindow with Ctrl+D and scoped shortcuts"
```

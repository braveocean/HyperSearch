# HyperSearch 磁盘空间分析与清理助手（类 WizTree）设计规格

- **日期**：2026-12-02
- **状态**：待评审
- **目标版本**：HyperSearch v0.3.0
- **技术栈**：Modern C++23 + 纯 Win32 API + GDI/DIBSection + Windows BCrypt（零新增第三方依赖）

---

## 1. 目标与范围

在 HyperSearch 中新增一个独立的类 **WizTree** 磁盘空间分析与清理工具窗口，提供：

1. **极速精准扫描**：支持扫描任意本地盘符（固定盘 + U 盘/移动硬盘）及任意指定目录。管理员模式下扫描 NTFS 整盘直接顺序解析 Raw `$MFT`（精准提取逻辑大小与磁盘实际占用、处理压缩/稀疏文件、硬链接去重、NTFS 系统元数据与卷影副本差额）；非管理员、非 NTFS 或指定子目录自动回退多核 `FindFirstFileExW(LARGE_FETCH)`。
2. **五大核心分析视图**：
   - 目录占用树形列表（占比进度条、实际占用、逻辑大小、文件/子目录数、修改时间）
   - 底部彩色 Squarified Cushion 矩形树图（Treemap，悬停提示、与树形表双向联动、双击钻取、面包屑导航）
   - 右侧按扩展名/文件类型汇总面板（点击高亮树图、双击跳转筛选）
   - 文件视图（全盘/当前目标 Top 大文件平铺，支持关键词、扩展名、最小体积实时筛选与排序）
   - CSV 报告导出（UTF-8 BOM，兼容 Excel 中文显示）
3. **四大安全清理辅助能力**：
   - 基础安全删除与即时扣减（`Del` 移入回收站、`Shift+Del` 永久删除、原生 Explorer 右键菜单、打开所在文件夹、删除后 $O(\text{depth})$ 原地扣减无需重扫）
   - 高危系统路径防误删护栏（只读拦截元数据/盘符根，强确认拦截 `Windows`/`System32`/`Program Files`/`pagefile.sys` 等）
   - 常见缓存与冗余目录快捷定位（系统临时/回收站、浏览器与显卡缓存、开发与引擎构建缓存、大体积冗余文件，纯内存规则引擎 <5ms 出结果）
   - 大体积重复文件检测（内存按大小分桶 → 并发首/中/尾 64KB 抽样哈希 → 多线程全量 `BCrypt` SHA-256，支持一键保留策略与副本批量安全清理）

### 非目标（YAGNI）
- 不修改 HyperSearch 主搜索引擎的 `FileDatabase` 与 v4 `.db` 持久化快照格式；分析窗口关闭后彻底释放内存，常驻搜索零内存增加。
- 不引入 WebView2、Qt 或任何第三方 UI/图形库。
- 不做后台自动定时清理或静默删除；所有删除操作均由用户显式触发并经安全确认。

---

## 2. 模块与文件架构

```text
src/
├── ntfs/
│   ├── mft_structures.h        # [扩展] RawRecord/ParsedMftRecord 增补 allocated_size、flags 与扩展字段
│   ├── mft_raw_reader.h/.cpp   # [扩展] 新增 MftScanOptions（含实际占用、硬链接去重、系统元数据开关）
│   ├── dir_scanner.h/.cpp      # [扩展] 新增 DirScanOptions（簇对齐 + 稀疏/压缩/云端占位真实占用 + 无权限计数）
│   └── volume_utils.h/.cpp     # [扩展] 新增 VolumeSpaceInfo（总容量/已用/可用/簇大小）与卷标查询
├── analyzer/                   # [新增，编入 hs_engine 静态库，纯引擎零 UI 依赖]
│   ├── disk_scanner.h/.cpp     # 盘符/目录扫描统一调度器（自动路由 Raw MFT vs DirScanner）
│   ├── disk_tree.h/.cpp        # 紧凑 SoA/CSR 磁盘树、自底向上聚合、排序、扩展名统计、即时扣减、CSV 导出
│   ├── cleanup_advisor.h/.cpp  # 防误删安全评级 + 常见缓存/垃圾/开发构建产物规则扫描器
│   ├── duplicate_finder.h/.cpp # 大体积重复文件三级漏斗查重器（BCrypt SHA-256 + 多线程 + 取消）
│   └── treemap_layout.h/.cpp   # 纯算法 Squarified Treemap 布局计算器（含极小项聚合）
└── ui/                         # [扩展/新增，编入 HyperSearch.exe]
    ├── shell_integration.h/.cpp     # [扩展] 新增永久删除、批量存在性核验、文件夹选择器 (IFileDialog)
    ├── main_window.h/.cpp           # [扩展] 菜单/工具栏/托盘入口、Ctrl+D 快捷键、主题同步、窗口生命周期
    ├── treemap_control.h/.cpp       # [新增] 纯 Win32 32-bit DIBSection Cushion Treemap 控件
    └── disk_analyzer_window.h/.cpp  # [新增] 独立顶层磁盘分析与清理工具窗口
tests/
└── test_main.cpp               # [扩展] 接入 analyzer 全部核心单元测试
```

---

## 3. 极速扫描引擎设计

### 3.1 `RawRecord` 与 `MftRawReader` 扩展

在 `src/ntfs/volume_utils.h` 的 `RawRecord` 与 `RawScanResult` 中做最小化向后兼容扩展：

```cpp
// RawRecord flags 位定义
inline constexpr u8 kRawFlagHardlinkDup = 0x01u; // 同一 FRN 的次级硬链接（allocated_size 置 0 防重复累计）
inline constexpr u8 kRawFlagSystemMeta  = 0x02u; // NTFS 内部元数据 ($MFT/$LogFile/$Extend 等)
inline constexpr u8 kRawFlagCompressed  = 0x04u; // 压缩或稀疏存储

struct RawRecord {
    u64 frn            = 0;
    u64 parent_frn     = 0;
    u64 file_size      = 0; // 逻辑大小
    u64 allocated_size = 0; // 磁盘实际占用字节（0 表示 resident 或硬链接副条目）
    u64 date_modified  = 0;
    u64 date_created   = 0;
    u32 name_off       = 0;
    u32 attrs          = 0;
    u16 name_len       = 0;
    u8  is_dir         = 0;
    u8  flags          = 0;
};
```

`RawScanResult` 增加 `u32 access_denied_dirs = 0;`（供回退目录扫描统计无权限跳过目录数）。

#### Raw `$MFT` 精准实际占用提取规则（`MftScanOptions`）
新增：
```cpp
struct MftScanOptions {
    bool include_system_meta = false; // 搜索引擎默认 false；磁盘分析器设为 true
    bool track_allocated     = false; // 搜索引擎默认 false（零开销）；磁盘分析器设为 true
};
```
当 `track_allocated == true` 时，`parse_mft_record` 与 `MftRawReader::scan_volume` 遵循以下 NTFS 规则：

1. **Resident `$DATA`（`non_resident == 0`）**：
   - 数据内联在 1 KB MFT 记录内，不占用外部数据簇，故 `data_size = value_length`，`allocated_size = 0`。
2. **Non-Resident `$DATA`（`non_resident == 1`，包含主数据流及命名 ADS）**：
   - 未压缩/非稀疏（`compression_unit == 0 && (attr->flags & 0x8001) == 0`）：在 `lowest_vcn == 0` 处直接取 `non_res.allocated_size`。
   - 压缩或稀疏文件（`compression_unit > 0 || (attr->flags & 0x8001) != 0`）：
     - 若 `lowest_vcn == 0 && data_runs_offset >= 72`，直接读取 NTFS 非驻留属性头偏移 `64` 处的 `u64 compressed_size`（即该流在全卷实际分配的物理字节总和）。
     - 若缺失该字段，则解码该属性的 `data_runs`，仅对 `sparse == false` 的 runs 累加 `cluster_count * bytes_per_cluster`。
   - 命名 ADS（`name_length > 0`）的实际占用一并累加进所属文件的 `allocated_size`，避免大体积隐藏流遗漏。
   - **Extension Record 处理**：基记录与扩展记录按 `base_record_num` 聚合时，将扩展记录中独立的 `$DATA`（含 ADS 及高 VCN 压缩分片）正确并入基记录的 `allocated_size`（当基记录尚未记录总 `compressed_size` 时）。
3. **硬链接去重（解决 `WinSxS` 空间翻倍问题）**：
   - 同一 FRN 若有多个非 DOS 8.3 的 `$FILE_NAME` 链接（`li = 0, 1, ...`）：
     - `li == 0` 保留真实 `allocated_size`。
     - `li > 0` 置 `allocated_size = 0` 且打标 `kRawFlagHardlinkDup`，保留其 `file_size` 以便查看单文件大小，但绝不重复计入目录与卷的实际磁盘占用。
4. **NTFS 系统元数据（`include_system_meta == true`）**：
   - 纳入 FRN `0..15` 中有实际 `$DATA` 占用的元数据记录（如 `$MFT`、`FRN=0`、`$LogFile`、`FRN=2`、`$Bitmap`、`FRN=6` 等）及根下 `$Extend`（如 `$UsnJrnl`），全部打标 `kRawFlagSystemMeta`，在目录树中清晰可见且强制只读不可删除。

### 3.2 非管理员 / 非 NTFS / 指定目录扫描（`DirScanner` 扩展）

新增 `DirScanOptions`：
```cpp
struct DirScanOptions {
    bool track_allocated = false;
    u64  cluster_size    = 4096;
};
```
- **普通文件（99%+）**：`allocated_size = (file_size == 0) ? 0 : ((file_size + cluster_size - 1) / cluster_size) * cluster_size`（零额外系统调用）。
- **特殊存储属性文件**：仅当 `fd.dwFileAttributes & (FILE_ATTRIBUTE_COMPRESSED | FILE_ATTRIBUTE_SPARSE_FILE | FILE_ATTRIBUTE_OFFLINE | FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS)` 非零（含 NTFS 压缩、稀疏文件及 OneDrive 仅云端占位文件）时，调用 `GetCompressedFileSizeW` 获取真实物理占用。
- **防死循环**：严格跳过含 `FILE_ATTRIBUTE_REPARSE_POINT` 的子目录（符号链接、目录联接点、挂载点）。
- **无权限统计**：`FindFirstFileExW` 失败且 `GetLastError() == ERROR_ACCESS_DENIED` 时原子递增 `access_denied_dirs`，不中断扫描。

### 3.3 `DiskScanner` 路由与卷容量校准

```cpp
struct VolumeSpaceInfo {
    u64         total_bytes = 0;
    u64         free_bytes  = 0;
    u64         used_bytes  = 0;
    u64         cluster_size = 4096;
    std::string volume_label;
    bool        is_whole_volume = false;
};

struct DiskScanTarget {
    std::string root_path;        // "C:" / "E:" 或 "D:\\Engine\\Project"
    wchar_t     drive_letter = 0; // 整盘时为 'C'..'Z'，子目录时为 0
    bool        is_whole_volume = false;
};
```

- 扫描路由：
  - `is_whole_volume && vol.is_ntfs && is_process_elevated()` → `MftRawReader::scan_volume(..., {true, true})`；若因特殊卷限制失败则自动降级到 `DirScanner`。
  - 其他情况（非管理员、FAT32/exFAT/ReFS、U 盘、指定文件夹）→ `DirScanner::scan_root(..., {true, cluster_size})`。
- **卷影副本 / 未归属系统空间校准**：
  - 仅在 `is_whole_volume == true` 且 `space.used_bytes > root.allocated_size + 16 MB` 时，在根节点下追加一个虚拟只读节点 `[系统保留 / 卷影副本]`（标记 `kDiskNodeVirtual | kDiskNodeSystemMeta`），其 `allocated_size = space.used_bytes - root.allocated_size`，使根目录总计与 Windows 磁盘属性的「已用空间」严格对齐。

---

## 4. `DiskTree` 与三大分析器设计

### 4.1 `DiskTree` 紧凑数据模型（`src/analyzer/disk_tree.{h,cpp}`）

```cpp
enum DiskNodeFlags : u8 {
    kDiskNodeDir        = 0x01u,
    kDiskNodeAlive      = 0x02u,
    kDiskNodeHardlink   = 0x04u,
    kDiskNodeSystemMeta = 0x08u,
    kDiskNodeVirtual    = 0x10u,
};

struct DiskNode {
    u32 parent         = kInvalidId;
    u32 first_child    = 0;
    u32 child_count    = 0;
    u32 name_off       = 0;
    u16 name_len       = 0;
    u16 ext_id         = 0;
    u8  flags          = 0;
    u8  pad_[3]        = {};
    u64 logical_size   = 0; // 目录为其子树存活文件逻辑大小之和
    u64 allocated_size = 0; // 目录为其子树存活文件实际占用之和
    u32 file_count     = 0; // 目录为其子树存活文件数；文件为 0
    u32 folder_count   = 0; // 目录为其子树存活子目录数；文件为 0
    u64 mtime          = 0; // FILETIME
};

struct ExtStat {
    u16 ext_id         = 0;
    u8  color_idx      = 0; // 映射固定 16 色板，与 Treemap 严格一致
    u64 allocated_size = 0;
    u64 logical_size   = 0;
    u32 file_count     = 0;
};
```

- **构建流水线（`DiskTree::build(RawScanResult&& scan, VolumeSpaceInfo space)`）**：
  1. 预分配 `nodes_` 并通过 `FlatU64Map` 建立 `frn → node_id`（优先目录 FRN）；无法找到父 FRN 的孤立记录归挂到根节点（若自身非根），避免空间漏算。
  2. 两遍线性计数/前缀和/散列填充扁平 CSR 数组 `children_`（零小对象堆分配）。
  3. **迭代反序 BFS 自底向上聚合**：从根 BFS 生成拓扑序 `order[]`，逆序遍历 `order[]` 将每个节点的 `logical_size`、`allocated_size`、`file_count`、`folder_count` 累加至 `parent`（支持任意目录深度，绝不栈溢出）。其中 `allocated_size` 已对硬链接去重以对齐磁盘真实占用，`logical_size` 保留各链接自身逻辑大小（与 WizTree 的 Size / Allocated 双列语义完全一致）。
  4. **子节点降序排序**：对每个目录切片 `children_[first_child .. first_child + child_count)` 按 `(allocated_size DESC, logical_size DESC, is_dir DESC)` 排序；同步构建 `files_by_size_`（全部存活非虚拟文件按 `(allocated_size DESC, logical_size DESC)` 排序）。
  5. **扩展名统计与调色板**：遍历存活文件聚合 `ext_stats_` 并按 `allocated_size DESC` 排序；依据文件类型大类（视频/镜像/压缩包/代码/图片/音频/文档/可执行/游戏资源/其他）及高频后缀分配确定性 `color_idx`，确保右侧扩展名面板与底部 Treemap 同后缀同色。
- **内存占用**：`DiskNode` 精确 56 字节（无隐式对齐空洞）+ CSR `u32`（4 字节）+ 名称 Arena（~20 字节）≈ 80 B/条；300 万对象整盘约 ~240 MB，窗口关闭立即归零。

### 4.2 删除后 $O(\text{depth})$ 即时原地扣减

`DeletionDelta DiskTree::mark_deleted(u32 node_id)`：
- 若目标无效、已死或带 `kDiskNodeSystemMeta | kDiskNodeVirtual`，返回空变更。
- 迭代遍历目标节点（文件仅自身；目录用显式 `std::vector<u32>` 栈遍历全部存活后代）：
  - 置位 `Alive = false`。
  - 统计本次删除的 `delta_logical`、`delta_allocated`、`delta_files`、`delta_folders`，并从对应 `ext_stats_[ext_id]` 扣减文件大小与计数。
- 沿 `parent` 链向上到根（深度通常 < 32），安全扣减（`a = (a > d) ? a - d : 0`）每个祖先的 `logical_size`、`allocated_size`、`file_count`、`folder_count`，并对受影响父目录的子切片局部重新排序（保持降序不变）。
- 同步更新 `space_.used_bytes`（安全扣减 `delta_allocated`）与 `space_.free_bytes`（增加 `delta_allocated`），重排 `ext_stats_`。
- 若用户一次批量删除多个节点（可能含父子重叠），调用方先过滤掉已被选中祖先覆盖的子节点，再逐项调用 `mark_deleted`。

### 4.3 安全防护与常见缓存清理建议（`src/analyzer/cleanup_advisor.{h,cpp}`）

#### 1. 删除安全评级（`DeletionSafety`）
```cpp
enum class DeletionSafety : u8 {
    Safe,              // 普通用户文件/目录
    Caution,           // .git、AppData\Roaming、用户文档根等
    CriticalProtected, // 系统关键目录/文件，强确认警示
    ReadOnlyBlocked,   // 盘符根、NTFS 元数据、虚拟占位节点，禁止删除
};
```
- `ReadOnlyBlocked` 判定：`flags & (kDiskNodeSystemMeta | kDiskNodeVirtual)` 或路径为卷根（如 `C:` / `C:\`）。
- `CriticalProtected` 判定（大小写不敏感路径匹配）：
  - `?:\Windows` 及下属 `System32` / `SysWOW64` / `WinSxS` / `Boot` / `servicing`
  - `?:\Program Files`、`?:\Program Files (x86)`、`?:\ProgramData`（根目录本身）
  - `?:\Users`（根目录本身）
  - `?:\System Volume Information`
  - 卷根系统文件：`pagefile.sys`、`hiberfil.sys`、`swapfile.sys`、`bootmgr`、`BOOTNXT`
- `Caution` 判定：目录名为 `.git`、路径为 `Users\*\Documents` / `Desktop` / `AppData\Roaming` 根目录。

#### 2. 常见缓存与冗余目录规则（`CleanupCategory`）
纯内存单遍遍历 `DiskTree`（对 300 万节点耗时 < 5ms），支持 4 大类共 20+ 精选规则，且在匹配父目录时直接剪枝避免子目录重复报告：
1. **系统临时与回收站（`SystemTemp`）**：
   - `?:\Windows\Temp`、`?:\Users\*\AppData\Local\Temp`
   - `?:\$Recycle.Bin`（回收站）
   - `?:\Windows\SoftwareDistribution\Download`（Windows 更新下载缓存）
   - `?:\Windows\Logs`、`?:\Windows\Minidump`、`?:\ProgramData\Microsoft\Windows\WER`、`CrashDumps`
2. **浏览器与显卡缓存（`AppAndGpuCache`）**：
   - Chrome / Edge / Firefox / Electron 常见路径下的 `Cache` / `Cache_Data` / `Code Cache` / `GPUCache`
   - `NVIDIA\DXCache`、`NVIDIA\GLCache`、`AMD\DxCache`、`D3DSCache`
3. **开发与引擎构建缓存（`DevBuildCache`）**：
   - `node_modules`、`.nuget\packages`、`.gradle\caches`、`.cargo\registry\cache`、`__pycache__`、`.pytest_cache`、`.mypy_cache`
   - 构建输出目录（需父目录含工程特征或直接匹配高置信名）：`DerivedDataCache`、Unreal `Intermediate` / `Saved\Logs` / `Saved\Crashes`、Unity `Library\Artifacts`、Rust `target\debug`、`CMakeFiles` / `build`（含 `CMakeCache.txt`）
4. **大体积冗余文件（`LargeJunkFiles`，默认阈值 ≥ 100 MB）**：
   - `.dmp`、`.mdmp`、`.tmp`、`.bak`、`.old`、`.log`
   - `Downloads` 目录下的 `.iso`、`.msi`、`.exe`（标注为「下载目录大安装包，请核实后清理」）

每条建议输出 `CleanupItem{ node_id, category, safety, allocated_size, file_count, reason_utf8 }`，按 `allocated_size DESC` 排序。

### 4.4 大体积重复文件检测（`src/analyzer/duplicate_finder.{h,cpp}`）

```cpp
struct DuplicateSearchOptions {
    u64 min_file_size = 10ULL * 1024ULL * 1024ULL; // 默认 10 MB
    u32 max_threads   = 0;                          // 0 = 自动 (2..8 线程，避免饱和机械盘)
};

struct DuplicateCandidate {
    u32         node_id = kInvalidId;
    std::string full_path;
    u64         logical_size   = 0;
    u64         allocated_size = 0;
    u64         mtime          = 0;
};

struct DuplicateGroup {
    std::array<u8, 32> sha256{};
    u64                logical_size   = 0;
    u64                allocated_size = 0;
    u64                wasted_bytes   = 0; // (members.size() - 1) * allocated_size
    std::vector<u32>   node_ids;           // 成员 node_id 列表
};
```

- **三级漏斗算法**：
  1. **阶段 1（内存分桶）**：从 UI 线程提取的 `DuplicateCandidate` 列表（已排除 `kDiskNodeHardlink`、`kDiskNodeSystemMeta`、零占用云端文件及小于 `min_file_size` 的文件），按 `logical_size` 分组，丢弃组内仅 1 个文件的桶。
  2. **阶段 2（首/中/尾 64 KB 抽样哈希）**：对剩余候选文件使用多线程池读取头部 `[0, 64KB)`、中部 `[size/2 - 32KB, +64KB)`、尾部 `[size - 64KB, size)`，通过 Windows `BCrypt`（`BCRYPT_SHA256_ALGORITHM`）计算组合哈希；丢弃无碰撞组。
  3. **阶段 3（全量流式 SHA-256）**：对抽样碰撞组以 1 MB 顺序缓冲（`FILE_FLAG_SEQUENTIAL_SCAN`，支持 `\\?\` 长路径）计算完整文件 SHA-256；最终按 `wasted_bytes DESC` 输出零误报的 `DuplicateGroup[]`。
- 读取失败、被锁或读取中文件尺寸变化的样本安全跳过，不中断且不误报。

### 4.5 Squarified Treemap 布局算法（`src/analyzer/treemap_layout.{h,cpp}`）

纯数值几何算法，独立于 GDI 以便单元测试：

```cpp
struct TreemapRect {
    u32   node_id    = kInvalidId;
    float x0 = 0, y0 = 0, x1 = 0, y1 = 0; // 像素坐标 [x0, x1) x [y0, y1)
    u8    color_idx  = 0;
    u8    depth      = 0;
    bool  is_dir     = false;
    bool  is_grouped = false; // 多个微小文件聚合收口块
};
```

- 给定视口 `width × height`、当前钻取根 `root_node_id` 及最大递归深度（默认 4 层或区块面积 < `16 px²` 时停止细化）：
  - 节点面积权重默认采用 `allocated_size`；若当前钻取目录内全部为 NTFS Resident 微小文件导致 `root.allocated_size == 0 && root.logical_size > 0`，自动回退使用 `logical_size` 作为该视图权重，避免小文件目录树图空白。
  - 使用经典 **Squarified Treemap** 贪心行/列切分，最小化当前行最差长宽比 `max(w/h, h/w)`。
  - 每个可见目录预留 1 px 边框内缩（仅当区块 ≥ `12×12 px`），清晰呈现目录层级边界。
  - 当剩余尾部大量极小项单块面积 < `4 px²` 时合并为一个聚合块（`is_grouped = true`），防止 50 万小文件导致布局退化或绘制耗时飙升（保证单次布局 < 15 ms）。

---

## 5. 纯 Win32 界面与交互设计

### 5.1 入口与集成（`MainWindow`）
- 菜单 `工具(T)` 新增：`磁盘空间分析 (WizTree)...\tCtrl+D`（命令 ID `kCmdToolsDiskAnalyzer`）。
- 主窗口搜索工具栏最右侧（`预览` 按钮旁）新增紧凑按钮「空间」；系统托盘右键菜单同步新增「磁盘空间分析...」。
- 窗口采用懒创建单例 `std::unique_ptr<DiskAnalyzerWindow>`：首次打开创建独立 `WS_OVERLAPPEDWINDOW` 顶层窗口；再次触发直接还原并置前；关闭窗口销毁全部控件、`IconCache` 与 `DiskTree` 内存。
- `MainWindow` 切换深/浅色主题时若分析窗打开则同步调用 `apply_theme(dark)`；支持在分析窗右键菜单点击「在 HyperSearch 中搜索此目录」，自动在主搜索框填入 `"<dir>\" ` 并激活主窗口。

### 5.2 窗口布局与分区
1. **顶部工具栏 + 卷容量进度条**：
   - 目标下拉框：列出所有固定盘与可移动盘（显示 `C: 本地磁盘 [NTFS] — 218.4 / 476.9 GB`），末项为 `浏览选择任意文件夹...`（调用现代 Vista+ `IFileDialog` `FOS_PICKFOLDERS`）。
   - 操作按钮：`扫描` / `停止`、`刷新`、`导出 CSV...`，以及非管理员模式下的 `以管理员重启` 快捷按钮。
   - 容量摘要条：自绘水平占用条 + 文字（`已用 / 总计 / 可用`、扫描引擎类型 `Raw $MFT` 或 `多线程目录扫描`、耗时与跳过无权限目录数）。
2. **中上部主区（左右可拖拽垂直分隔条）**：
   - **左侧（默认 74% 宽）**：4 个模式标签页：
     - **目录树**：`LVS_OWNERDATA` 虚拟 ListView + `std::vector<VisibleRow>` 扁平展开表。列：`名称（缩进+▸/▾+图标）`、`占比（自绘进度条+%）`、`实际占用`、`逻辑大小`、`文件数`、`目录数`、`修改时间`。
     - **文件视图**：顶部筛选条（关键词、扩展名过滤、最小体积 `全部 / >10MB / >100MB / >1GB`），下方虚拟 ListView 展示过滤后的大文件并支持列头点击排序。
     - **清理建议**：顶部类别筛选按钮（全部 / 系统临时 / 浏览器与显卡 / 开发缓存 / 大冗余文件 + 可释放汇总），下方虚拟列表支持复选并一键移入回收站或打开所在目录核实。
     - **重复大文件**：顶部工具条（最小体积 `10MB / 50MB / 100MB / 500MB`、`开始查重 / 取消`、进度条、自动勾选策略下拉：`保留最早 / 保留最新 / 保留路径最短`、`删除已勾选副本`），下方分组虚拟列表以交替底色区分重复组。
   - **右侧（默认 26% 宽，可拖拽调宽）**：扩展名统计虚拟 ListView（`色块 + 扩展名`、`占比`、`实际占用`、`文件数`）。单击在 Treemap 高亮该后缀（再次点击取消），双击直接切到「文件视图」并填入该扩展名筛选。
3. **底部 Treemap 面板（上下可拖拽水平分隔条，支持折叠按钮）**：
   - 顶部面包屑栏：显示当前钻取路径（可点 `↑ 上级`、`返回根目录`、清除扩展名高亮、切换显示/隐藏 Treemap）。
   - `TreemapControl` 渲染区域：
     - 离屏 `32-bit DIBSection` 缓存底图：采用 Van Wijk **Cushion Shading**（二次抛物面法线光照，轻量逐像素整数运算，深色/浅色主题自动调整亮度基调），一眼区分目录层次与大块文件。
     - 选中扩展名高亮时，非匹配块降饱和度/压暗 65%，匹配块鲜明突出。
     - `WM_PAINT` 直接 `BitBlt` 底图 + 顶层绘制目录树当前选中项高亮框、鼠标悬停白框及底部/角标悬浮信息条（路径 + 实际占用 + 占比），保证 60fps 零闪烁。
     - **双向联动**：单击树图文件/区块 → 自动展开目录树对应祖先链并滚动选中该行；双击目录/文件所在目录 → 钻取进入该目录；右键 → 弹出上下文清理菜单。
4. **底部状态栏**：实时展示当前选中项数量与合计实际占用、总文件/目录数、扫描/查重状态。

### 5.3 安全删除与原生 Shell 交互流
- **`Del`（删除到回收站）**：
  1. 对所有选中节点运行 `assess_deletion_safety`：若含 `ReadOnlyBlocked` 则弹窗阻止说明；若含 `CriticalProtected` 弹出醒目确认框列出具体高危路径，须用户显式二次确认；若含 `Caution` 给出简洁确认提示。
  2. 调用 `shell::recycle_files(hwnd, paths)` 执行回收站删除。
  3. 逐路径用 `GetFileAttributesW`（自动支持 `\\?\`）核实目标是否已不存在，**仅对真实已删除项调用 `DiskTree::mark_deleted`**；记录未能删除（被占用/权限不足）的条目数并在状态栏提示。
  4. 同步刷新当前 Tab 视图、扩展名面板、容量条、清理建议（移除已删项并重算分类合计）、重复大文件列表（移除已删 `node_id` 并剔除剩余存活成员 < 2 的组）以及 Treemap 离屏缓存。
- **`Shift+Del`（永久删除）**：
  - 始终强制弹出醒目永久删除确认框（明确标出删除项数与释放大小；若命中 `CriticalProtected` 增加更严厉警示）。
  - 调用新增的 `shell::permanent_delete_files(hwnd, paths)`（无 `FOF_ALLOWUNDO`），随后同上做真实存在性核验与即时扣减。
- **右键菜单**：提供快捷项（`打开`、`打开所在文件夹`、`在 HyperSearch 搜索此目录`、`复制完整路径`、`删除到回收站`、`永久删除`）以及一键展开原生 Windows Explorer 扩展右键菜单（`shell::show_context_menu`）。

---

## 6. 并发模型与错误处理

- **线程所有权不变量**：
  - 当前展示的 `std::unique_ptr<DiskTree>` **完全由 UI 线程独占**，无跨线程共享读写锁争用。
  - `scan_thread_` 在后台创建全新的 `DiskTree` 与初始 `CleanupReport`，完成后放入互斥保护的交接槽并 `PostMessageW(hwnd_, WM_DISK_SCAN_DONE, scan_gen, 0)`；UI 线程仅接收与 `active_scan_gen_` 匹配的结果。
  - `dup_thread_` 启动前在 UI 线程提取不可变的 `std::vector<DuplicateCandidate>` 值拷贝，后台执行 `BCrypt` 分级查重，通过 `WM_DUP_PROGRESS` / `WM_DUP_DONE` 回传；UI 线程在展示或删除查重结果前均校验 `tree_->is_alive(node_id)`。
- **取消与关闭**：
  - 开始新扫描或关闭窗口前，置位 `scan_cancel_` 与 `dup_cancel_`，安全 `join()` 后台线程后再释放 `IconCache`、`DIBSection` 与 `DiskTree`。
- **异常与边界兜底**：
  - 卷访问拒绝 / 非管理员：无缝回退多核 `DirScanner` 并显示管理员升级提示。
  - 移动盘被拔出 / 查重文件读锁或中途改写：安全跳过并记录跳过数，不崩溃、不误报。
  - 空盘、0 字节目录、极窄/最小化窗口（`width <= 0 || height <= 0`）：全程防除零并渲染清晰空状态提示。

---

## 7. 测试与验证计划

所有新引擎逻辑均在 `tests/test_main.cpp` 中增加自动化单元测试并由 `hs_tests.exe` 运行验证：

1. **`test_mft_allocated_and_hardlinks`**：构造内存模拟 NTFS MFT 记录（Resident `$DATA`、Non-Resident 普通 `$DATA`、Non-Resident 压缩/稀疏带 `compressed_size` `$DATA`、命名 ADS、同一 FRN 多 `$FILE_NAME` 硬链接、Extension Record），校验 `logical_size`、`allocated_size`、`kRawFlagHardlinkDup` 精确无误。
2. **`test_disk_tree_aggregation_and_deduction`**：构造含多级嵌套、硬链接、空目录、系统元数据的合成 `RawScanResult`，验证自底向上聚合、子节点降序排序、扩展名汇总；随后依次删除单文件与整个子树，断言每个祖先节点的大小/文件数/目录数、扩展名统计与从剩余文件全量重建的树完全一致。
3. **`test_cleanup_advisor_and_safety`**：验证 `ReadOnlyBlocked`（卷根、`$MFT`、虚拟占位）、`CriticalProtected`（`C:\Windows\System32`、`C:\pagefile.sys`、`C:\Program Files`）、`Caution`（`.git`）与 `Safe` 判定；验证 `node_modules`、`Windows\Temp`、`DXCache`、大 `.dmp` 命中及嵌套 `node_modules` 去重。
4. **`test_duplicate_finder_three_stage`**：在临时目录创建真实测试文件（完全相同的大文件、同大小但仅头部相同尾部不同、同大小头尾相同但中间字节不同、低于阈值文件），验证精准检出唯一真实重复组、零误报及 `wasted_bytes` 正确，并验证取消标志及时终止。
5. **`test_treemap_layout_invariants`**：测试正常分布、极端偏斜分布（99.9% vs 0.1%）、海量微小节点聚合与空输入，验证所有输出矩形在画布边界内、同级互不重叠、面积顺序单调且无 NaN/负宽高。
6. **`test_disk_tree_csv_export`**：验证导出文件带 UTF-8 BOM，正确处理中文路径、双引号、逗号转义。
7. **构建与真机验证**：使用 `cmake --preset release` 编译全目标（`HyperSearch.exe`、`hs.exe`、`hs_tests.exe`、`hs_bench.exe`），确保 `/W4` 零警告、`hs_tests.exe` 100% 通过，并在本地盘实测扫描速度、Treemap 联动、清理建议、查重与关闭释放内存。

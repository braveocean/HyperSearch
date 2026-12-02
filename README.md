# HyperSearch

> 极致性能的 Windows 全盘文件实时搜索引擎与磁盘空间分析工具（对标 [voidtools Everything](https://www.voidtools.com/zh-cn/) + [WizTree](https://diskanalyzer.com/)），基于 **Modern C++23 + 纯 Win32 API + AVX2 SIMD** 零重型依赖打造，内置 **GitHub Releases 自动更新** 与 **中文全拼 / 首字母简拼 / 输入法级模糊拼音搜索**。

## 核心特性

- **三层极速文件采集引擎**
  - **Raw NTFS `$MFT` 直接解析（管理员模式）**：通过 `FSCTL_GET_NTFS_VOLUME_DATA` 读取 `$MFT` Data Runs，8MB 大块顺序 I/O 一次性解析文件名、父 FRN、大小、创建/修改时间与属性，并在扫描前记录 USN Checkpoint 保证零丢失。
  - **`FSCTL_ENUM_USN_DATA` 安全回退**：自动兼容 ReFS 或受限 NTFS 卷。
  - **多核 `FindFirstFileExW(LARGE_FETCH)` 回退**：普通非管理员权限及 FAT32/exFAT/自定义目录开箱即用。
- **零丢变更实时监控 & 离线追平**
  - NTFS 卷使用 `FSCTL_READ_USN_JOURNAL` 阻塞监听（空闲 0% CPU），重启后直接加载本地 Front-Coding 压缩快照 `hypersearch.db` 并重放离线 USN 增量，无需全盘重扫。
  - 非管理员/非 NTFS 自动切换 `ReadDirectoryChangesW` 实时监控。
- **v4 极致无损压缩 SoA 内存数据库 + 分域 AVX2 VPTEST Bloom256 检索引擎**
  - 目录表与文件表物理分离，采用 **v4 16 项块前缀压缩 `BlockNameArena`**（含小写 `.ext` 无损去重 + 1 字节 Chop-Nibble 差量头 + `u32` 块偏移）+ **分域 256-bit Bigram Bloom**（`176` 纯字母 + `32` 十六进制 + `48` 数字/标点/UTF-8，单条硬件 AVX2 `VPTEST` 跳过 **99.8%–99.98%** 无关块）+ **超紧凑位图 `PinyinIndex`**（2,931 万条目仅占 0.56 MB 内存）+ **全无损紧凑列存**（稀疏 Rank 索引 `CompactCtimeColumn`、`u16`+Rank `CompactSizeColumn`、按频排序 `u8` `CompactExtColumn`、单 `u32` 位打包 `parent_dir + alive + attrs`），实测 **2,931 万对象仅占 ~666 MB RAM（23.7 B/条目）**。
  - 不可变排序 Base + 轻量 Delta 尾增量架构 + **零拷贝虚拟视图 (`VirtualAll`)**（3,000 万文件开窗瞬时 0.01 ms、0 MB 结果集分配）+ AVX2 `cmpeq_epi8` 单扩展名扫表 + 盘符剪枝并发路径检索 + 懒加载 32-bit 并行基数排序 + 增量窄化缓存 + 原子代数无锁查询取消。
  - **v4 零解码快照持久化**：磁盘直接顺序 `ReadFile`/`WriteFile` 加载 2,931 万条索引仅 **~184 ms**，磁盘快照仅 **659.6 MB**（并自动无缝后台升级旧版 v1 / v2 / v3 `.db` 快照，无需全盘重扫）。
- **完整 Everything 搜索语法 & 原生全拼 / 简拼 / 模糊拼音**
  - 逻辑与分组：空格 (`AND`)、`|` (`OR`)、`!` (`NOT`)、`"..."` 精确短语、通配符 `*` `?`
  - 修饰符：`case:`、`nocase:`、`ww:`、`path:`、`exact:`/`wfn:`、`file:`、`folder:`、`regex:`、`pinyin:`/`nopy:`
  - 函数与宏：`ext:`、`size:`、`dm:`、`dc:`、`attrib:`、`len:`、`depth:`/`parents:`、`parent:`、`empty:`、`dupe:`、`sizedupe:`、`content:`、`audio:`、`video:`、`pic:`、`doc:`、`zip:`、`exe:`、`code:`
  - 无回溯线性时间 **Thompson NFA 正则引擎**（自动提取 AVX2 强制字面量预筛，杜绝正则回溯卡死）
  - **完整 20,902 汉字全拼 + 首字母简拼 + 常用多音字 + 输入法级模糊拼音与高亮**：
    - 同时支持全拼（`wenjianguanli`）、首字母简拼（`wjgl`）、混合与逐字前缀（`wenj`、`wjguanli`、`cwbb_2026`）、常用多音字（`chongmingming` / `zhongyao`、`yinhang` / `yunxing`、`miyue` / `miyao` 等）与 `ü` 等价（`luse` / `lvse`）
    - `工具 -> 选项` 内置 12 项输入法级模糊拼音开关（默认开启 `z=zh`、`c=ch`、`s=sh`、`an=ang`、`en=eng`、`in=ing`、`ian=iang`、`uan=uang`；可选 `g=k`、`h=f`、`n=l`、`r=l`），修改后立即生效且无需重建索引
- **类 WizTree 极速磁盘空间分析与清理助手（`Ctrl+D` / 工具栏「空间」）**
  - **独立按需工具窗口（关闭即释放内存，对常驻搜索 0 内存负担）**：支持任意本地盘符（含 U 盘/移动硬盘）与任意指定文件夹，管理员模式下直读 Raw NTFS `$MFT`（精准提取逻辑大小与磁盘实际占用、压缩/稀疏/ADS/硬链接去重、`$BadClus` 稀疏坏簇精准解码与 `[系统保留 / 卷影副本]` 差额校准），非管理员自动回退多核 `FindFirstFileExW` + `GetCompressedFileSizeW`。
  - **五大分析视图**：虚拟自绘目录占比树形表（占比条、实际占用、逻辑大小、文件/目录数）、底部 24 色全彩 **Squarified Cushion Treemap**（悬停提示、目录树选中高亮边框双向联动、双击钻取、面包屑导航）、右侧扩展名统计面板（单击高亮树图、双击跳转筛选）、Top 大文件视图与实时筛选、UTF-8 BOM CSV 导出。
  - **安全清理辅助**：支持 `Del` 移入回收站、`Shift+Del` 永久删除、`X:\$Recycle.Bin` 专用清空与原生 Explorer 右键菜单，删除后 $O(\text{depth})$ 原地扣减所有视图无需重扫；内置系统高危路径防误删护栏、4 大类 20+ 常见缓存/开发构建产物快捷定位，以及三级漏斗多线程 `BCrypt` SHA-256 大体积重复文件检测。
- **纯 Win32 高刷原生桌面端**
  - `LVS_OWNERDATA` 虚拟列表 + `NM_CUSTOMDRAW` 关键词/拼音高亮 + 异步系统图标 LRU 缓存
  - 自动跟随 Windows 11 深色/浅色主题、Per-Monitor V2 HiDPI、全局热键 `Alt+Space`、系统托盘
  - 原生 Explorer 右键菜单 (`IContextMenu`)、OLE 拖拽 (`DoDragDrop`)、右侧 WIC/代码快速预览 (`Alt+P`)、`F2` 多文件正则批量重命名
- **内置 GitHub Releases 自动更新**
  - 启动后台静默检查 & 菜单 `帮助 -> 检查更新`，原生 `WinHTTP` 流式下载 + `BCrypt` **SHA-256** 完整性校验 + Windows 原子重命名热替换与自动重启。

## 实测性能基准（v0.2.2 · Release x64 · AVX2 + 16 线程）

### 1. 超大规模真实磁盘实测（29,316,489 对象 · 6 个本地卷）

| 测试项 | 命中数 | v0.1.1 | v0.2.2 | 提升 |
| :--- | ---: | ---: | ---: | ---: |
| **常驻内存（Private Bytes）** | 29,316,489 | 3,395.6 MB (119 B/条) | **666.5 MB (23.7 B/条)** | **-80.4% (-2.73 GB)** |
| **磁盘快照体积 (`.db` v4)** | 29,316,489 | 1,451.7 MB | **659.6 MB** | **-54.6%** |
| **快照冷启动加载 (`.db` v4)** | 29,316,489 | 5,300.3 ms | **183.7 ms** | **28.9x** |
| **空查询启动展示 (`Name ASC`)** | 29,316,489 | 13,829.1 ms | **0.01 ms** (`VirtualAll`) | **>1,000,000x** |
| **默认拼音开启子串 (`hypersearch`)** | 3 | 52.3 ms | **2.06 ms** (`Bloom+AVX2`) | **25.4x** |
| **高频扩展名 (`*.md`)** | 293,642 | — | **1.82 ms** (`AVX2 u8`) | **极速直扫** |
| **扩展名 + 关键词 (`ext:cpp;h hyper`)** | 160 | 16.7 ms | **1.47 ms** (`Bloom+AVX2`) | **11.4x** |
| **全拼 / 模糊拼音 (`wenjian` / `wengjian`)** | 95 / 82 | — | **1.99 ms / 2.08 ms** | **分域 Bloom** |
| **全拼 / 模糊拼音 (`shezhi` / `sezhi`)** | 531 / 299 | — | **2.05 ms / 2.23 ms** | **分域 Bloom** |
| **中文拼音首字母 (`wjgl`)** | 17 | 56.6 ms | **2.63 ms** (`Bloom+AVX2`) | **21.5x** |
| **路径过滤 (`d:\engine\`)** | 9,801,216 | 3,486.9 ms | **53.8 ms** | **64.8x** |
| **单字符高频 (`h`)** | 8,740,258 | 4,898.7 ms | **81.3 ms** | **60.2x** |
| **实时文件变更 (`ReadDirectoryChangesW`)** | 1 | 14.38 ms | **0.049 ms** (`O(log N)`) | **293x** |

### 2. 标准 100 万对象合成基准（`hs_bench.exe --files 1000000`）

| 测试项 | 命中数 | 实测耗时 / 指标 | 执行路径 |
| :--- | ---: | ---: | :--- |
| **热启动加载 100 万快照 (`.db` v4)** | 1,000,006 | **11.71 ms** | 零解码顺序 `ReadFile` |
| **保存 100 万快照 (`.db` v4)** | 1,000,006 | **7.21 ms** | 磁盘仅占 **20.50 MB** |
| **常驻内存（100 万对象）** | 1,000,006 | **24.86 MB** (SoA 22.62 MB) | **23.7 B/条目** |
| **精确/常见子串 (`shader_manager`)** | 2,206 | **0.17 ms** | `Bloom256 + AVX2 VPTEST` |
| **多词 AND + NOT (`vulkan manager !test`)** | 2,206 | **0.22 ms** | 多词合并 `Bloom256 + AVX2` |
| **通配符 (`vulkan_*.hlsl`)** | 1,658 | **0.59 ms** | 字面量 `Bloom256` 预筛 |
| **正则 (`regex:^mft_parser_.*\.cpp$`)** | 96 | **0.24 ms** | `Bloom256` + Thompson NFA |
| **中文拼音首字母 (`wjgl`)** | 1 | **0.07 ms** | 稀疏 `PinyinIndex` AVX2 扫描 |
| **百万对象瞬时切换排序 (`Name ASC`)** | 1,000,006 | **0.00 ms** | 零拷贝虚拟视图 (`VirtualAll`) |

## 构建说明（Windows + Visual Studio 2022/2026）

```powershell
# 在 Developer PowerShell / x64 Native Tools Command Prompt 中执行
cmake --preset release
cmake --build --preset release

# 运行单元测试
.\build\release\hs_tests.exe

# 运行 100 万文件性能压测
.\build\release\hs_bench.exe
```

## 命令行客户端（`hs.exe`）

```powershell
hs.exe "d:\engine\ ext:cpp;h"
hs.exe --sort size --desc "size:>50mb" -n 20
hs.exe --check-update
```

## 开源协议

MIT License

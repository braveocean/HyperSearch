# HyperSearch

> 极致性能的 Windows 全盘文件实时搜索引擎（对标 [voidtools Everything](https://www.voidtools.com/zh-cn/)），基于 **Modern C++23 + 纯 Win32 API + AVX2 SIMD** 零重型依赖打造，内置 **GitHub Releases 自动更新** 与 **中文拼音首字母搜索**。

## 核心特性

- **三层极速文件采集引擎**
  - **Raw NTFS `$MFT` 直接解析（管理员模式）**：通过 `FSCTL_GET_NTFS_VOLUME_DATA` 读取 `$MFT` Data Runs，8MB 大块顺序 I/O 一次性解析文件名、父 FRN、大小、创建/修改时间与属性，并在扫描前记录 USN Checkpoint 保证零丢失。
  - **`FSCTL_ENUM_USN_DATA` 安全回退**：自动兼容 ReFS 或受限 NTFS 卷。
  - **多核 `FindFirstFileExW(LARGE_FETCH)` 回退**：普通非管理员权限及 FAT32/exFAT/自定义目录开箱即用。
- **零丢变更实时监控 & 离线追平**
  - NTFS 卷使用 `FSCTL_READ_USN_JOURNAL` 阻塞监听（空闲 0% CPU），重启后直接加载本地 Front-Coding 压缩快照 `hypersearch.db` 并重放离线 USN 增量，无需全盘重扫。
  - 非管理员/非 NTFS 自动切换 `ReadDirectoryChangesW` 实时监控。
- **缓存友好 SoA 内存数据库 + AVX2 流式检索**
  - 目录表与文件表物理分离，文件名采用单份紧凑 UTF-8 连续 `NameArena`，搭配 **4KB 页反查表** 支持多核 AVX2 寄存器内实时大小写折叠流扫描。
  - 预排序主索引 + `sort_by_size` / `sort_by_mtime` Fast Sort 置换表 + 增量窄化缓存（连续打字 `< 0.1 ms`）+ 原子代数无锁查询取消。
- **完整 Everything 搜索语法 & 原生拼音**
  - 逻辑与分组：空格 (`AND`)、`|` (`OR`)、`!` (`NOT`)、`"..."` 精确短语、通配符 `*` `?`
  - 修饰符：`case:`、`nocase:`、`ww:`、`path:`、`exact:`/`wfn:`、`file:`、`folder:`、`regex:`、`pinyin:`/`nopy:`
  - 函数与宏：`ext:`、`size:`、`dm:`、`dc:`、`attrib:`、`len:`、`depth:`/`parents:`、`parent:`、`empty:`、`dupe:`、`sizedupe:`、`content:`、`audio:`、`video:`、`pic:`、`doc:`、`zip:`、`exe:`、`code:`
  - 无回溯线性时间 **Thompson NFA 正则引擎**（自动提取 AVX2 强制字面量预筛，杜绝正则回溯卡死）
  - **中文拼音首字母匹配与高亮**（如输入 `wjgl` 命中并高亮 `文件管理方案.docx`）
- **纯 Win32 高刷原生桌面端**
  - `LVS_OWNERDATA` 虚拟列表 + `NM_CUSTOMDRAW` 关键词/拼音高亮 + 异步系统图标 LRU 缓存
  - 自动跟随 Windows 11 深色/浅色主题、Per-Monitor V2 HiDPI、全局热键 `Alt+Space`、系统托盘
  - 原生 Explorer 右键菜单 (`IContextMenu`)、OLE 拖拽 (`DoDragDrop`)、右侧 WIC/代码快速预览 (`Alt+P`)、`F2` 多文件正则批量重命名
- **内置 GitHub Releases 自动更新**
  - 启动后台静默检查 & 菜单 `帮助 -> 检查更新`，原生 `WinHTTP` 流式下载 + `BCrypt` **SHA-256** 完整性校验 + Windows 原子重命名热替换与自动重启。

## 实测性能基准（1,000,006 对象 · Release x64 · AVX2 + 16 线程）

| 测试项 | 命中数 | 实测耗时 / 指标 | 执行路径 |
| :--- | ---: | ---: | :--- |
| **桌面主程序体积 (`HyperSearch.exe`)** | — | **522 KB** | 纯 Win32 静态编译（零重型依赖） |
| **热启动加载 100 万快照 (`.db`)** | 1,000,006 | **146.77 ms** | Front-Coding + `mmap` + 双线程基数排序 |
| **保存 100 万快照 (`.db`)** | 1,000,006 | **49.33 ms** | 磁盘仅占 **48.73 MB** |
| **常驻内存（含名称+路径+大小+时间+FRN+FastSort）** | 1,000,006 | **103.15 MB** | SoA 列存（108 B/条目） |
| **子串检索 (`shader_manager`)** | 2,206 | **0.32 ms** | 连续 `NameArena` AVX2 流扫描 |
| **高频宽子串 (`vulkan`)** | 43,751 | **1.43 ms** | 连续 `NameArena` AVX2 流扫描 |
| **多词 AND + NOT (`vulkan manager !test`)** | 2,206 | **0.53 ms** | 连续 `NameArena` AVX2 流扫描 |
| **路径限定 (`d:\engine_0\ ext:cpp;h`)** | 76,794 | **3.28 ms** | 并行 L1 目录位图预过滤 |
| **文件大小过滤 (`size:>100mb`)** | 5,679 | **0.57 ms** | 并行 SoA 列扫描 |
| **通配符 (`vulkan_*.hlsl`)** | 1,658 | **1.32 ms** | 并行 SoA 零递归通配 |
| **正则 (`regex:^mft_parser_.*\.cpp$`)** | 96 | **2.21 ms** | AVX2 字面量预筛 + Thompson NFA |
| **中文拼音首字母 (`wjgl`)** | 1 | **2.01 ms** | 仅对 CJK 建拼音池（ASCII 零内存） |
| **逐字输入增量窄化 (`vulkan_par`)** | 2,206 | **0.057 ms** | 增量结果集窄化缓存 |
| **百万对象瞬时切换排序（名称 / 大小 / 修改时间）** | 1,000,006 | **3.62 – 4.22 ms** | 预排序主索引 + Fast Sort 置换表 |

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

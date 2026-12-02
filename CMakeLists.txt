cmake_minimum_required(VERSION 3.24)
project(HyperSearch VERSION 0.2.3 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT WIN32)
    message(FATAL_ERROR "HyperSearch targets Windows (Win32 / NTFS MFT / USN Journal).")
endif()

add_compile_definitions(
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
    _CRT_SECURE_NO_WARNINGS
    HS_VERSION_STR="${PROJECT_VERSION}"
    HS_VERSION_MAJOR=${PROJECT_VERSION_MAJOR}
    HS_VERSION_MINOR=${PROJECT_VERSION_MINOR}
    HS_VERSION_PATCH=${PROJECT_VERSION_PATCH}
    HS_GITHUB_OWNER="braveocean"
    HS_GITHUB_REPO="HyperSearch"
)

if(MSVC)
    add_compile_options(
        /utf-8
        /W4
        /permissive-
        /Zc:__cplusplus
        /EHsc
        $<$<CONFIG:Release>:/O2>
        $<$<CONFIG:Release>:/Oi>
        $<$<CONFIG:Release>:/Ot>
        $<$<CONFIG:Release>:/GL>
        $<$<CONFIG:Release>:/Gy>
    )
    add_link_options(
        $<$<CONFIG:Release>:/LTCG>
        $<$<CONFIG:Release>:/OPT:REF>
        $<$<CONFIG:Release>:/OPT:ICF>
    )
endif()

# Core Engine Library (Shared by GUI, CLI, Tests, Benchmarks)
add_library(hs_engine STATIC
    src/core/utf8.cpp
    src/core/simd_search.cpp
    src/core/pinyin_data.cpp
    src/core/pinyin.cpp
    src/core/thread_pool.cpp
    src/core/settings.cpp
    src/ntfs/volume_utils.cpp
    src/ntfs/mft_raw_reader.cpp
    src/ntfs/usn_enum_reader.cpp
    src/ntfs/dir_scanner.cpp
    src/ntfs/usn_monitor.cpp
    src/index/file_database.cpp
    src/index/db_persistence.cpp
    src/query/regex_engine.cpp
    src/query/query_parser.cpp
    src/query/query_engine.cpp
    src/analyzer/disk_tree.cpp
    src/analyzer/disk_scanner.cpp
    src/analyzer/cleanup_advisor.cpp
    src/analyzer/duplicate_finder.cpp
    src/analyzer/treemap_layout.cpp
    src/updater/updater.cpp
)

# Enable AVX2 specifically for the SIMD compilation unit so the rest of the binary
# stays safe on non-AVX2 CPUs while AVX2 path is dispatched dynamically via CPUID.
if(MSVC)
    set_source_files_properties(src/core/simd_search.cpp PROPERTIES COMPILE_OPTIONS "/arch:AVX2")
endif()

target_include_directories(hs_engine PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(hs_engine PUBLIC
    kernel32
    advapi32
    winhttp
    bcrypt
    shell32
    ole32
    shlwapi
    psapi
)

# Native Win32 Desktop GUI Executable
add_executable(HyperSearch WIN32
    src/ui/theme.cpp
    src/ui/icon_cache.cpp
    src/ui/shell_integration.cpp
    src/ui/preview_pane.cpp
    src/ui/treemap_control.cpp
    src/ui/disk_analyzer_window.cpp
    src/ui/batch_rename_dialog.cpp
    src/ui/options_dialog.cpp
    src/ui/update_dialog.cpp
    src/ui/main_window.cpp
    src/ui/main.cpp
    resources/app.rc
)
target_link_libraries(HyperSearch PRIVATE
    hs_engine
    user32
    gdi32
    comctl32
    comdlg32
    dwmapi
    uxtheme
    windowscodecs
    oleaut32
    uuid
)
if(MSVC)
    set_target_properties(HyperSearch PROPERTIES
        LINK_FLAGS "/MANIFEST:NO"
    )
endif()

# Fast CLI Client (hs.exe)
add_executable(hs
    src/cli/hs_cli.cpp
)
target_link_libraries(hs PRIVATE hs_engine)

# Unit Tests
enable_testing()
add_executable(hs_tests
    tests/test_main.cpp
)
target_link_libraries(hs_tests PRIVATE hs_engine)
add_test(NAME HyperSearchUnitTests COMMAND hs_tests)

# Performance Benchmarks
add_executable(hs_bench
    benchmarks/bench_main.cpp
)
target_link_libraries(hs_bench PRIVATE hs_engine)

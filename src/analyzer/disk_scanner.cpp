#include "analyzer/disk_scanner.h"
#include "core/utf8.h"
#include "ntfs/dir_scanner.h"
#include "ntfs/mft_raw_reader.h"

#include <windows.h>
#include <chrono>
#include <utility>

namespace hs {

namespace {

std::string build_volume_display_label(std::string_view root_path,
                                       std::string_view volume_label,
                                       std::string_view fs_name) {
    std::string label;
    label.reserve(root_path.size() + volume_label.size() + fs_name.size() + 24);
    label.append(root_path);
    label.push_back(' ');
    if (volume_label.empty()) {
        label.append("本地磁盘");
    } else {
        label.append(volume_label);
    }
    if (!fs_name.empty()) {
        label.append(" [");
        label.append(fs_name);
        label.push_back(']');
    }
    return label;
}

bool is_ascii_letter(char ch) noexcept {
    return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z');
}

char to_upper_ascii_letter(char ch) noexcept {
    return (ch >= 'a' && ch <= 'z') ? static_cast<char>(ch - ('a' - 'A')) : ch;
}

} // namespace

std::vector<DiskScanTarget> DiskScanner::enumerate_targets() {
    const std::vector<VolumeInfo> vols = enumerate_local_volumes(true);
    std::vector<DiskScanTarget> targets;
    targets.reserve(vols.size());

    for (const VolumeInfo& v : vols) {
        DiskScanTarget t{};
        t.root_path = v.root_path;
        t.fs_name = v.fs_name;
        t.drive_letter = v.drive_letter;
        t.is_ntfs = v.is_ntfs;
        t.is_whole_volume = true;
        t.space = query_volume_space(v.root_path, true);
        t.display_label = build_volume_display_label(t.root_path, t.space.volume_label, t.fs_name);
        targets.push_back(std::move(t));
    }

    return targets;
}

DiskScanTarget DiskScanner::make_folder_target(std::string_view folder_path) {
    DiskScanTarget target{};
    if (folder_path.empty()) return target;

    std::string clean(folder_path);
    for (char& ch : clean) {
        if (ch == '/') ch = '\\';
    }
    while (clean.size() > 1 && clean.back() == '\\') {
        clean.pop_back();
    }
    if (clean.empty()) return target;

    if (clean.size() == 2 && is_ascii_letter(clean[0]) && clean[1] == ':') {
        const char drv = to_upper_ascii_letter(clean[0]);
        clean[0] = drv;
        target.root_path = std::move(clean);
        target.drive_letter = static_cast<wchar_t>(drv);
        target.is_whole_volume = true;
        target.space = query_volume_space(target.root_path, true);

        const wchar_t vol_root[4] = { target.drive_letter, L':', L'\\', L'\0' };
        wchar_t fs_buf[64] = {};
        if (GetVolumeInformationW(vol_root, nullptr, 0, nullptr, nullptr, nullptr, fs_buf, 64)) {
            target.fs_name = utf16_to_utf8(fs_buf, wcslen(fs_buf));
            target.is_ntfs = (target.fs_name == "NTFS");
        }
        target.display_label = build_volume_display_label(
            target.root_path, target.space.volume_label, target.fs_name);
        return target;
    }

    target.root_path = clean;
    target.display_label = std::move(clean);
    target.fs_name = "FOLDER";
    target.drive_letter = 0;
    target.is_ntfs = false;
    target.is_whole_volume = false;
    target.space = query_volume_space(target.root_path, false);
    return target;
}

DiskScanResult DiskScanner::scan(
    const DiskScanTarget& target,
    const ScanProgressCb& progress_cb,
    const std::atomic<bool>* cancel_flag) {

    DiskScanResult result{};
    const auto t0 = std::chrono::steady_clock::now();
    auto elapsed_now = [&]() -> double {
        const auto t1 = std::chrono::steady_clock::now();
        return std::chrono::duration<double, std::milli>(t1 - t0).count();
    };
    auto is_cancelled = [&]() noexcept -> bool {
        return cancel_flag != nullptr && cancel_flag->load(std::memory_order_relaxed);
    };

    if (target.root_path.empty()) {
        result.error_msg = "Empty scan target";
        result.elapsed_ms = elapsed_now();
        return result;
    }

    if (is_cancelled()) {
        result.cancelled = true;
        result.elapsed_ms = elapsed_now();
        return result;
    }

    const VolumeSpaceInfo space = query_volume_space(target.root_path, target.is_whole_volume);

    VolumeInfo vol{};
    vol.drive_letter = target.drive_letter;
    vol.root_path = target.root_path;
    vol.fs_name = target.fs_name;
    vol.is_ntfs = target.is_ntfs;

    RawScanResult raw{};
    if (target.is_whole_volume && target.is_ntfs && is_process_elevated()) {
        enable_volume_privileges();
        const MftScanOptions mft_opts{ .include_system_meta = true, .track_allocated = true };
        raw = MftRawReader::scan_volume(vol, progress_cb, cancel_flag, mft_opts);
    }

    if (!raw.success && !is_cancelled()) {
        const DirScanOptions dir_opts{
            .track_allocated = true,
            .cluster_size = space.cluster_size ? space.cluster_size : 4096ULL,
        };
        raw = DirScanner::scan_root(vol, 0, progress_cb, cancel_flag, dir_opts);
    }

    if (is_cancelled()) {
        result.cancelled = true;
        result.success = false;
        result.elapsed_ms = elapsed_now();
        return result;
    }

    if (!raw.success) {
        result.success = false;
        result.error_msg = std::move(raw.error_msg);
        result.elapsed_ms = elapsed_now();
        return result;
    }

    result.tree = DiskTree::build(std::move(raw), space);
    if (!result.tree) {
        result.success = false;
        result.error_msg = "Failed to build DiskTree";
        result.elapsed_ms = elapsed_now();
        return result;
    }

    reconcile_unattributed_space(*result.tree);

    result.elapsed_ms = elapsed_now();
    result.used_raw_mft = result.tree->used_raw_mft();
    result.success = true;
    return result;
}

void DiskScanner::reconcile_unattributed_space(DiskTree& tree) {
    if (!tree.space().is_whole_volume) return;

    const u64 root_alloc = tree.node(tree.root_id()).allocated_size;
    const u64 used = tree.space().used_bytes;
    if (used > root_alloc && (used - root_alloc) > kUnattributedThresholdBytes) {
        tree.append_virtual_node("[系统保留 / 卷影副本]", used - root_alloc, kDiskNodeSystemMeta);
    }
}

} // namespace hs

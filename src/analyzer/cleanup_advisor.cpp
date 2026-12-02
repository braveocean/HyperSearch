#include "analyzer/cleanup_advisor.h"
#include "core/utf8.h"

#include <algorithm>

namespace hs {

namespace {

[[nodiscard]] constexpr bool is_ascii_alpha(char ch) noexcept {
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z');
}

[[nodiscard]] bool ascii_iequals(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (ascii_lower(a[i]) != ascii_lower(b[i])) return false;
    }
    return true;
}

[[nodiscard]] bool ascii_iends_with(std::string_view s, std::string_view suffix) noexcept {
    if (s.size() < suffix.size()) return false;
    return ascii_iequals(s.substr(s.size() - suffix.size()), suffix);
}

void append_lower_norm(std::string& dst, std::string_view src) {
    for (char ch : src) {
        if (ch == '/') {
            dst.push_back('\\');
        } else {
            dst.push_back(ascii_lower(ch));
        }
    }
}

void normalize_path(std::string_view full_path,
                    std::string& out,
                    size_t& rel_offset,
                    bool& is_drive_root) {
    out.clear();
    rel_offset = 0;
    is_drive_root = false;
    if (full_path.empty()) return;

    out.reserve(full_path.size());
    append_lower_norm(out, full_path);

    while (out.size() > 1 && out.back() == '\\') {
        if (out.size() == 3 && is_ascii_alpha(out[0]) && out[1] == ':') {
            break;
        }
        out.pop_back();
    }

    if (out.size() == 2 && is_ascii_alpha(out[0]) && out[1] == ':') {
        is_drive_root = true;
        rel_offset = 2;
        return;
    }
    if (out.size() >= 3 && is_ascii_alpha(out[0]) && out[1] == ':' && out[2] == '\\') {
        rel_offset = 3;
        is_drive_root = (out.size() == 3);
    }
}

[[nodiscard]] bool matches_exact_or_under(std::string_view rel, std::string_view prefix) noexcept {
    return rel == prefix ||
           (rel.size() > prefix.size() && rel.starts_with(prefix) && rel[prefix.size()] == '\\');
}

[[nodiscard]] bool has_alive_child_named(const DiskTree& tree,
                                         u32 dir_id,
                                         std::string_view target_lower) noexcept {
    if (dir_id == kInvalidId || dir_id >= tree.node_count()) return false;
    for (u32 cid : tree.children_of(dir_id)) {
        const DiskNode& ch = tree.node(cid);
        if (!ch.is_alive()) continue;
        if (ascii_iequals(tree.name(cid), target_lower)) return true;
    }
    return false;
}

[[nodiscard]] bool is_unreal_intermediate(const DiskTree& tree,
                                          u32 self_id,
                                          u32 parent_id,
                                          std::string_view norm_path) noexcept {
    if (norm_path.find("unreal") != std::string_view::npos ||
        norm_path.find("engine") != std::string_view::npos) {
        return true;
    }
    if (parent_id == kInvalidId || parent_id >= tree.node_count()) return false;
    for (u32 sib_id : tree.children_of(parent_id)) {
        if (sib_id == self_id) continue;
        const DiskNode& sib = tree.node(sib_id);
        if (!sib.is_alive()) continue;
        const std::string_view nm = tree.name(sib_id);
        if (sib.is_dir() && (ascii_iequals(nm, "content") || ascii_iequals(nm, "source"))) {
            return true;
        }
        if (ascii_iends_with(nm, ".uproject")) {
            return true;
        }
    }
    return false;
}

struct DirRuleMatch {
    bool matched = false;
    CleanupCategory category = CleanupCategory::SystemTemp;
    const char* reason = "";
    bool is_recycle_bin = false;
};

[[nodiscard]] DirRuleMatch match_dir_rule(const DiskTree& tree,
                                          u32 nid,
                                          u32 parent_id,
                                          u32 grandparent_id,
                                          std::string_view norm,
                                          std::string_view rel,
                                          std::string_view dir_name) noexcept {
    // 1. SystemTemp rules
    if (rel == "windows\\temp") {
        return { true, CleanupCategory::SystemTemp, "Windows 系统临时目录", false };
    }
    if (rel == "$recycle.bin") {
        return { true, CleanupCategory::SystemTemp, "Windows 回收站", true };
    }
    if (rel == "windows\\softwaredistribution\\download") {
        return { true, CleanupCategory::SystemTemp, "Windows 更新下载缓存", false };
    }
    if (rel == "windows\\logs") {
        return { true, CleanupCategory::SystemTemp, "Windows 系统日志", false };
    }
    if (rel == "windows\\minidump") {
        return { true, CleanupCategory::SystemTemp, "Windows 蓝屏转储日志", false };
    }
    if (rel == "programdata\\microsoft\\windows\\wer") {
        return { true, CleanupCategory::SystemTemp, "Windows 错误报告缓存", false };
    }
    if (norm.ends_with("\\appdata\\local\\temp")) {
        return { true, CleanupCategory::SystemTemp, "用户临时文件目录 (%TEMP%)", false };
    }
    if (norm.ends_with("\\appdata\\local\\crashdumps")) {
        return { true, CleanupCategory::SystemTemp, "应用程序崩溃转储 (CrashDumps)", false };
    }

    // 2. AppAndGpuCache rules
    if (dir_name == "cache" || dir_name == "cache_data" ||
        dir_name == "code cache" || dir_name == "gpucache") {
        if (norm.find("\\chrome\\") != std::string_view::npos ||
            norm.find("\\edge\\") != std::string_view::npos ||
            norm.find("\\firefox\\") != std::string_view::npos ||
            norm.find("\\appdata\\local\\") != std::string_view::npos ||
            norm.find("\\appdata\\roaming\\") != std::string_view::npos) {
            return { true, CleanupCategory::AppAndGpuCache, "浏览器/应用缓存目录", false };
        }
    }
    if (norm.ends_with("\\nvidia\\dxcache") ||
        norm.ends_with("\\nvidia\\glcache") ||
        norm.ends_with("\\amd\\dxcache") ||
        norm.ends_with("\\amd\\glcache") ||
        norm.ends_with("\\d3dscache")) {
        return { true, CleanupCategory::AppAndGpuCache, "显卡着色器缓存 (可自动重建)", false };
    }

    // 3. DevBuildCache rules
    if (dir_name == "node_modules") {
        return { true, CleanupCategory::DevBuildCache, "Node.js 依赖目录 (node_modules)", false };
    }
    if (norm.ends_with("\\.nuget\\packages")) {
        return { true, CleanupCategory::DevBuildCache, "NuGet 本地包缓存", false };
    }
    if (norm.ends_with("\\.gradle\\caches")) {
        return { true, CleanupCategory::DevBuildCache, "Gradle 构建缓存", false };
    }
    if (norm.ends_with("\\.cargo\\registry\\cache")) {
        return { true, CleanupCategory::DevBuildCache, "Cargo 包缓存", false };
    }
    if (dir_name == "__pycache__" || dir_name == ".pytest_cache" || dir_name == ".mypy_cache") {
        return { true, CleanupCategory::DevBuildCache, "Python 编译/测试缓存", false };
    }
    if (dir_name == "deriveddatacache") {
        return { true, CleanupCategory::DevBuildCache, "引擎着色器/派生数据缓存 (DerivedDataCache)", false };
    }
    if (dir_name == "intermediate" && is_unreal_intermediate(tree, nid, parent_id, norm)) {
        return { true, CleanupCategory::DevBuildCache, "引擎中间构建产物 (Intermediate)", false };
    }
    if (norm.ends_with("\\saved\\logs") || norm.ends_with("\\saved\\crashes")) {
        return { true, CleanupCategory::DevBuildCache, "引擎运行日志/崩溃转储", false };
    }
    if (norm.ends_with("\\library\\artifacts")) {
        return { true, CleanupCategory::DevBuildCache, "Unity 构建缓存 (Library/Artifacts)", false };
    }
    if (norm.ends_with("\\target\\debug") &&
        (has_alive_child_named(tree, parent_id, "cargo.toml") ||
         has_alive_child_named(tree, grandparent_id, "cargo.toml"))) {
        return { true, CleanupCategory::DevBuildCache, "Rust Debug 构建产物", false };
    }
    if (dir_name == "cmakefiles" ||
        (dir_name == "build" && has_alive_child_named(tree, nid, "cmakecache.txt"))) {
        return { true, CleanupCategory::DevBuildCache, "CMake 构建产物目录", false };
    }

    return {};
}

[[nodiscard]] const char* match_large_junk_file(std::string_view ext_lower,
                                                std::string_view parent_norm) noexcept {
    if (ext_lower == "dmp" || ext_lower == "mdmp" || ext_lower == "tmp" ||
        ext_lower == "bak" || ext_lower == "old" || ext_lower == "log") {
        return "大体积转储/日志/临时文件";
    }
    if ((ext_lower == "iso" || ext_lower == "msi" || ext_lower == "exe") &&
        (parent_norm.ends_with("\\downloads") ||
         parent_norm.find("\\downloads\\") != std::string_view::npos)) {
        return "下载目录大体积安装包/镜像 (请核实后清理)";
    }
    return nullptr;
}

struct DfsFrame {
    u32 node_id = kInvalidId;
    u32 next_child_idx = 0;
    u32 path_len_before = 0;
    u32 parent_id = kInvalidId;
    u32 grandparent_id = kInvalidId;
    bool in_recycle_bin = false;
};

} // namespace

DeletionSafety assess_deletion_safety(std::string_view full_path, u8 node_flags) {
    if ((node_flags & kDiskNodeVirtual) != 0) {
        return DeletionSafety::ReadOnlyBlocked;
    }

    std::string norm;
    size_t rel_off = 0;
    bool is_drive_root = false;
    normalize_path(full_path, norm, rel_off, is_drive_root);

    if (norm.empty() || is_drive_root) {
        return DeletionSafety::ReadOnlyBlocked;
    }

    const std::string_view rel(norm.data() + rel_off, norm.size() - rel_off);

    if (rel == "$recycle.bin") {
        return DeletionSafety::Caution;
    }

    if (matches_exact_or_under(rel, "$extend")) {
        return DeletionSafety::ReadOnlyBlocked;
    }

    if ((node_flags & kDiskNodeSystemMeta) != 0) {
        if (!rel.starts_with("$recycle.bin\\")) {
            return DeletionSafety::ReadOnlyBlocked;
        }
    }

    if (rel == "windows" ||
        matches_exact_or_under(rel, "windows\\system32") ||
        matches_exact_or_under(rel, "windows\\syswow64") ||
        matches_exact_or_under(rel, "windows\\winsxs") ||
        matches_exact_or_under(rel, "windows\\boot") ||
        matches_exact_or_under(rel, "windows\\servicing") ||
        rel == "program files" ||
        rel == "program files (x86)" ||
        rel == "programdata" ||
        rel == "users" ||
        matches_exact_or_under(rel, "system volume information") ||
        rel == "pagefile.sys" ||
        rel == "hiberfil.sys" ||
        rel == "swapfile.sys" ||
        rel == "bootmgr" ||
        rel == "bootnxt") {
        return DeletionSafety::CriticalProtected;
    }

    const size_t slash = norm.rfind('\\');
    const std::string_view leaf = (slash == std::string::npos)
        ? std::string_view(norm)
        : std::string_view(norm).substr(slash + 1);
    if (leaf == ".git") {
        return DeletionSafety::Caution;
    }

    if (rel.starts_with("users\\")) {
        const size_t next_slash = rel.find('\\', 6);
        if (next_slash != std::string_view::npos && next_slash > 6) {
            const std::string_view rest = rel.substr(next_slash + 1);
            if (rest == "appdata\\roaming" || rest == "documents" || rest == "desktop") {
                return DeletionSafety::Caution;
            }
        }
    }

    return DeletionSafety::Safe;
}

std::string_view deletion_safety_label(DeletionSafety safety) noexcept {
    switch (safety) {
        case DeletionSafety::Safe:              return "可安全清理";
        case DeletionSafety::Caution:           return "请谨慎核实";
        case DeletionSafety::CriticalProtected: return "系统关键保护";
        case DeletionSafety::ReadOnlyBlocked:   return "系统只读禁止";
    }
    return "";
}

std::string_view cleanup_category_label(CleanupCategory cat) noexcept {
    switch (cat) {
        case CleanupCategory::SystemTemp:     return "系统临时与回收站";
        case CleanupCategory::AppAndGpuCache: return "浏览器与显卡缓存";
        case CleanupCategory::DevBuildCache:  return "开发与引擎构建缓存";
        case CleanupCategory::LargeJunkFiles: return "大体积冗余文件";
        case CleanupCategory::Count:          break;
    }
    return "";
}

CleanupReport CleanupAdvisor::analyze(const DiskTree& tree, u64 large_junk_min_bytes) {
    CleanupReport report{};
    if (tree.node_count() == 0) return report;

    const u32 root_id = tree.root_id();
    if (!tree.is_alive(root_id)) return report;
    const DiskNode& root_node = tree.node(root_id);
    if (!root_node.is_dir() || root_node.is_virtual()) return report;

    std::string cur_norm_path;
    {
        std::string raw_root;
        tree.get_full_path(root_id, raw_root);
        size_t unused_rel = 0;
        bool unused_root = false;
        normalize_path(raw_root, cur_norm_path, unused_rel, unused_root);
    }
    if (cur_norm_path.size() == 2 && is_ascii_alpha(cur_norm_path[0]) && cur_norm_path[1] == ':') {
        cur_norm_path.push_back('\\');
    }

    size_t rel_offset = 0;
    if (cur_norm_path.size() >= 3 &&
        is_ascii_alpha(cur_norm_path[0]) &&
        cur_norm_path[1] == ':' &&
        cur_norm_path[2] == '\\') {
        rel_offset = 3;
    }

    auto current_rel = [&]() noexcept -> std::string_view {
        if (rel_offset >= cur_norm_path.size()) return {};
        return std::string_view(cur_norm_path.data() + rel_offset, cur_norm_path.size() - rel_offset);
    };

    const bool root_is_recycle = (current_rel() == "$recycle.bin");
    if (root_node.is_system_meta() && !root_is_recycle) {
        return report;
    }

    auto emit_item = [&](u32 nid, const DiskNode& dn, CleanupCategory cat, const char* reason,
                         std::string_view path_for_safety, bool is_recycle_bin) {
        CleanupItem item{};
        item.node_id = nid;
        item.category = cat;
        item.safety = is_recycle_bin
            ? DeletionSafety::Caution
            : assess_deletion_safety(path_for_safety, dn.flags);
        item.allocated_size = dn.allocated_size;
        item.logical_size = dn.logical_size;
        item.file_count = dn.is_dir() ? dn.file_count : 1u;
        item.reason = reason;
        report.category_bytes[static_cast<size_t>(cat)] += item.allocated_size;
        report.total_reclaimable_bytes += item.allocated_size;
        report.items.push_back(std::move(item));
    };

    // Check root directory itself (e.g. when scanning a specific folder like D:\Proj\node_modules)
    if (root_node.allocated_size > 0) {
        const size_t slash = cur_norm_path.rfind('\\');
        const std::string_view root_leaf = (slash == std::string::npos)
            ? std::string_view(cur_norm_path)
            : std::string_view(cur_norm_path).substr(slash + 1);
        const DirRuleMatch root_match = match_dir_rule(
            tree, root_id, kInvalidId, kInvalidId, cur_norm_path, current_rel(), root_leaf);
        if (root_match.matched) {
            emit_item(root_id, root_node, root_match.category, root_match.reason,
                      cur_norm_path, root_match.is_recycle_bin);
            return report;
        }
    }

    std::vector<DfsFrame> stack;
    stack.reserve(64);
    stack.push_back(DfsFrame{
        root_id,
        0u,
        static_cast<u32>(cur_norm_path.size()),
        kInvalidId,
        kInvalidId,
        root_is_recycle
    });

    const auto& children = tree.children_storage();
    std::string file_path_tmp;

    while (!stack.empty()) {
        DfsFrame& top = stack.back();
        const DiskNode& dir_node = tree.node(top.node_id);
        if (top.next_child_idx >= dir_node.child_count) {
            cur_norm_path.resize(top.path_len_before);
            stack.pop_back();
            continue;
        }

        const u32 cid = children[dir_node.first_child + top.next_child_idx];
        ++top.next_child_idx;

        const DiskNode& ch = tree.node(cid);
        if (!ch.is_alive() || ch.is_virtual()) {
            continue;
        }

        const u32 parent_id = top.node_id;
        const u32 grandparent_id = top.parent_id;
        const bool parent_in_recycle = top.in_recycle_bin;

        if (ch.is_dir()) {
            const std::string_view raw_name = tree.name(cid);
            const bool ch_in_recycle = parent_in_recycle ||
                (parent_id == root_id && ascii_iequals(raw_name, "$recycle.bin"));

            if (ch.is_system_meta() && !ch_in_recycle) {
                continue;
            }
            if (ch.allocated_size == 0 && large_junk_min_bytes > 0) {
                continue;
            }

            const u32 prev_len = static_cast<u32>(cur_norm_path.size());
            if (!cur_norm_path.empty() && cur_norm_path.back() != '\\') {
                cur_norm_path.push_back('\\');
            }
            const u32 seg_start = static_cast<u32>(cur_norm_path.size());
            append_lower_norm(cur_norm_path, raw_name);

            const std::string_view dir_name(cur_norm_path.data() + seg_start,
                                            cur_norm_path.size() - seg_start);
            const DirRuleMatch match = match_dir_rule(
                tree, cid, parent_id, grandparent_id, cur_norm_path, current_rel(), dir_name);
            if (match.matched) {
                if (ch.allocated_size > 0) {
                    emit_item(cid, ch, match.category, match.reason, cur_norm_path, match.is_recycle_bin);
                }
                cur_norm_path.resize(prev_len);
                continue; // Do NOT traverse children (nested deduplication)
            }

            if (ch.child_count == 0) {
                cur_norm_path.resize(prev_len);
                continue;
            }

            stack.push_back(DfsFrame{
                cid,
                0u,
                prev_len,
                parent_id,
                grandparent_id,
                ch_in_recycle
            });
        } else {
            if (ch.is_hardlink()) continue;
            if (ch.is_system_meta() && !parent_in_recycle) continue;
            if (ch.allocated_size < large_junk_min_bytes) continue;

            const std::string_view ext_lower = tree.ext_name(ch.ext_id);
            if (ext_lower.empty()) continue;

            const char* reason = match_large_junk_file(ext_lower, cur_norm_path);
            if (reason != nullptr) {
                file_path_tmp.assign(cur_norm_path);
                if (!file_path_tmp.empty() && file_path_tmp.back() != '\\') {
                    file_path_tmp.push_back('\\');
                }
                append_lower_norm(file_path_tmp, tree.name(cid));
                emit_item(cid, ch, CleanupCategory::LargeJunkFiles, reason, file_path_tmp, false);
            }
        }
    }

    std::sort(report.items.begin(), report.items.end(),
              [](const CleanupItem& a, const CleanupItem& b) noexcept {
                  if (a.allocated_size != b.allocated_size) return a.allocated_size > b.allocated_size;
                  if (a.logical_size != b.logical_size) return a.logical_size > b.logical_size;
                  return a.node_id < b.node_id;
              });

    return report;
}

} // namespace hs

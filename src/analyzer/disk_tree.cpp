#include "analyzer/disk_tree.h"
#include "core/flat_hash_map.h"
#include "core/utf8.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>

namespace hs {

namespace {

constexpr u32 kMaxPathWalkDepth = 512;
constexpr size_t kCsvFlushThreshold = 128 * 1024;

void append_csv_field(std::string& out, std::string_view sv) {
    bool needs_quote = false;
    for (char c : sv) {
        if (c == ',' || c == '"' || c == '\r' || c == '\n') {
            needs_quote = true;
            break;
        }
    }
    if (!needs_quote) {
        out.append(sv.data(), sv.size());
        return;
    }
    out.push_back('"');
    for (char c : sv) {
        if (c == '"') out.push_back('"');
        out.push_back(c);
    }
    out.push_back('"');
}

struct CsvWriter {
    FILE* fp = nullptr;
    std::string buf;

    bool open(const std::wstring& path) {
        if (path.empty()) return false;
        fp = _wfopen(path.c_str(), L"wb");
        if (!fp) return false;
        buf.reserve(kCsvFlushThreshold + 4096);
        buf.append("\xEF\xBB\xBF"
                   "\xE8\xB7\xAF\xE5\xBE\x84,"                                 // 路径
                   "\xE7\xB1\xBB\xE5\x9E\x8B,"                                 // 类型
                   "\xE5\xAE\x9E\xE9\x99\x85\xE5\x8D\xA0\xE7\x94\xA8(\xE5\xAD\x97\xE8\x8A\x82)," // 实际占用(字节)
                   "\xE9\x80\xBB\xE8\xBE\x91\xE5\xA4\xA7\xE5\xB0\x8F(\xE5\xAD\x97\xE8\x8A\x82)," // 逻辑大小(字节)
                   "\xE5\x8D\xA0\xE6\xAF\x94(%),"                              // 占比(%)
                   "\xE6\x96\x87\xE4\xBB\xB6\xE6\x95\xB0,"                     // 文件数
                   "\xE7\x9B\xAE\xE5\xBD\x95\xE6\x95\xB0,"                     // 目录数
                   "\xE4\xBF\xAE\xE6\x94\xB9\xE6\x97\xB6\xE9\x97\xB4\r\n");    // 修改时间
        return flush();
    }

    bool write_row(const DiskTree& tree, u32 node_id, u64 denom, bool use_allocated, std::string& path_tmp) {
        const DiskNode& n = tree.node(node_id);
        tree.get_full_path(node_id, path_tmp);
        append_csv_field(buf, path_tmp);
        buf.push_back(',');

        const char* type_str = n.is_dir()
            ? "\xE7\x9B\xAE\xE5\xBD\x95"      // 目录
            : (n.is_virtual()
                ? "\xE8\x99\x9A\xE6\x8B\x9F"  // 虚拟
                : "\xE6\x96\x87\xE4\xBB\xB6"); // 文件
        buf.append(type_str);

        const u64 num = use_allocated ? n.allocated_size : n.logical_size;
        const double pct = (denom > 0)
            ? (static_cast<double>(num) * 100.0 / static_cast<double>(denom))
            : 0.0;

        char num_buf[160];
        const int len = std::snprintf(
            num_buf, sizeof(num_buf), ",%llu,%llu,%.2f,%u,%u,",
            static_cast<unsigned long long>(n.allocated_size),
            static_cast<unsigned long long>(n.logical_size),
            pct,
            n.file_count,
            n.folder_count);
        if (len > 0) {
            buf.append(num_buf, static_cast<size_t>(len));
        }

        const std::string mtime_str = format_filetime_local(n.mtime);
        append_csv_field(buf, mtime_str);
        buf.append("\r\n");

        if (buf.size() >= kCsvFlushThreshold) {
            return flush();
        }
        return true;
    }

    bool flush() {
        if (!fp) return false;
        if (buf.empty()) return true;
        const size_t written = std::fwrite(buf.data(), 1, buf.size(), fp);
        const bool ok = (written == buf.size());
        buf.clear();
        return ok;
    }

    bool finish() {
        if (!fp) return false;
        const bool ok = flush();
        const int rc = std::fclose(fp);
        fp = nullptr;
        return ok && (rc == 0);
    }

    ~CsvWriter() {
        if (fp) {
            std::fclose(fp);
            fp = nullptr;
        }
    }
};

constexpr std::array<u32, 16> kDarkPalette = {
    0x00E05260u, // 0: Video (Coral Crimson)
    0x00E88B38u, // 1: Archive / Disk Image (Warm Amber)
    0x009B6BDFu, // 2: Game Assets (Rich Violet)
    0x004D8CE8u, // 3: Executables & Libraries (Cobalt Blue)
    0x003DB87Au, // 4: Images & Textures (Emerald Green)
    0x002CB5B8u, // 5: Audio (Bright Teal)
    0x004DAEE8u, // 6: Documents (Sky Blue)
    0x0080C342u, // 7: Code & Config (Fresh Lime)
    0x00D9AE38u, // 8: Databases, Logs & Binaries (Warm Gold)
    0x00DC64A8u, // 9: 3D, CAD & Fonts (Rose Magenta)
    0x006E78E8u, // 10: Other 0 (Periwinkle Indigo)
    0x00E8724Eu, // 11: Other 1 (Terracotta)
    0x004AC49Bu, // 12: Other 2 (Seafoam Mint)
    0x00BA7CE2u, // 13: Other 3 (Orchid)
    0x006EA5D8u, // 14: Other 4 (Steel Azure)
    0x007E8894u, // 15: No Extension / Neutral (Cool Slate)
};

constexpr std::array<u32, 16> kLightPalette = {
    0x00D13848u, // 0: Video
    0x00D9721Cu, // 1: Archive / Disk Image
    0x007E49C9u, // 2: Game Assets
    0x002E6FD1u, // 3: Executables & Libraries
    0x0024995Eu, // 4: Images & Textures
    0x001B9598u, // 5: Audio
    0x002A8ECAu, // 6: Documents
    0x005FA327u, // 7: Code & Config
    0x00BC8F1Au, // 8: Databases, Logs & Binaries
    0x00C2448Cu, // 9: 3D, CAD & Fonts
    0x00525CD1u, // 10: Other 0
    0x00D15734u, // 11: Other 1
    0x002BA17Au, // 12: Other 2
    0x009B59C7u, // 13: Other 3
    0x004A84BDu, // 14: Other 4
    0x0066707Cu, // 15: No Extension / Neutral
};

bool in_list(std::string_view s, std::initializer_list<std::string_view> list) noexcept {
    for (std::string_view item : list) {
        if (s == item) return true;
    }
    return false;
}

} // namespace

std::unique_ptr<DiskTree> DiskTree::build(RawScanResult&& scan, VolumeSpaceInfo space) {
    std::unique_ptr<DiskTree> tree(new DiskTree());
    tree->names_ = std::move(scan.names);
    tree->volume_ = std::move(scan.volume);
    tree->space_ = std::move(space);
    tree->scan_ms_ = scan.elapsed_ms;
    tree->used_raw_mft_ = tree->volume_.used_raw_mft;
    tree->access_denied_dirs_ = scan.access_denied_dirs;

    u32 found_root_rec_idx = kInvalidId;
    u32 dir_count = 0;
    for (size_t i = 0; i < scan.records.size(); ++i) {
        const RawRecord& r = scan.records[i];
        if (r.is_dir != 0) {
            ++dir_count;
            if (found_root_rec_idx == kInvalidId && r.frn == scan.root_frn) {
                found_root_rec_idx = static_cast<u32>(i);
            }
        }
    }

    const bool need_synth_root = (found_root_rec_idx == kInvalidId);
    const size_t est_nodes = scan.records.size() + (need_synth_root ? 1u : 0u);
    tree->nodes_.reserve(est_nodes);

    std::vector<u64> parent_frns;
    parent_frns.reserve(est_nodes);

    FlatU64Map frn_to_dir(static_cast<size_t>(dir_count) + 4u);

    if (need_synth_root) {
        std::string_view root_nm = tree->volume_.root_path;
        if (root_nm.empty()) root_nm = "\\";
        if (root_nm.size() > 65535u) root_nm = root_nm.substr(0, 65535u);

        DiskNode root{};
        root.parent = kInvalidId;
        root.name_off = tree->names_.append(root_nm);
        root.name_len = static_cast<u16>(root_nm.size());
        root.flags = kDiskNodeDir | kDiskNodeAlive;
        tree->nodes_.push_back(root);
        parent_frns.push_back(scan.root_frn);
        tree->root_id_ = 0;
        frn_to_dir.insert_or_assign(scan.root_frn, 0);
    }

    for (size_t i = 0; i < scan.records.size(); ++i) {
        const RawRecord& r = scan.records[i];
        const bool is_root_rec = (i == found_root_rec_idx);
        if (!is_root_rec && r.name_len == 0) {
            continue;
        }

        const u32 nid = static_cast<u32>(tree->nodes_.size());
        DiskNode dn{};
        dn.parent = kInvalidId;
        dn.name_off = r.name_off;
        dn.name_len = r.name_len;

        if (is_root_rec && r.name_len == 0) {
            std::string_view root_nm = tree->volume_.root_path;
            if (root_nm.empty()) root_nm = "\\";
            if (root_nm.size() > 65535u) root_nm = root_nm.substr(0, 65535u);
            dn.name_off = tree->names_.append(root_nm);
            dn.name_len = static_cast<u16>(root_nm.size());
        }

        dn.flags = kDiskNodeAlive;
        if (r.is_dir != 0) {
            dn.flags |= kDiskNodeDir;
        }
        if ((r.flags & kRawFlagHardlinkDup) != 0) {
            dn.flags |= kDiskNodeHardlink;
        }
        if ((r.flags & kRawFlagSystemMeta) != 0) {
            dn.flags |= kDiskNodeSystemMeta;
        }

        if (r.is_dir == 0) {
            const std::string_view nm = tree->names_.get(dn.name_off, dn.name_len);
            dn.ext_id = tree->exts_.intern(FileDatabase::extract_ext(nm));
            dn.logical_size = r.file_size;
            dn.allocated_size = ((r.flags & kRawFlagHardlinkDup) != 0) ? 0ULL : r.allocated_size;
        }
        dn.mtime = r.date_modified;

        tree->nodes_.push_back(dn);
        parent_frns.push_back(r.parent_frn);

        if (is_root_rec) {
            tree->root_id_ = nid;
            frn_to_dir.insert_or_assign(scan.root_frn, nid);
        } else if (r.is_dir != 0) {
            if (r.frn != scan.root_frn && frn_to_dir.find(r.frn) == nullptr) {
                frn_to_dir.insert_or_assign(r.frn, nid);
            }
        }
    }

    // Release raw record staging vector as early as possible
    std::vector<RawRecord>().swap(scan.records);

    const u32 n = static_cast<u32>(tree->nodes_.size());
    for (u32 i = 0; i < n; ++i) {
        if (i == tree->root_id_) {
            tree->nodes_[i].parent = kInvalidId;
            continue;
        }
        const u32* p = frn_to_dir.find(parent_frns[i]);
        tree->nodes_[i].parent = (p != nullptr && *p != i) ? *p : tree->root_id_;
    }

    // Break any parent-pointer cycle before building CSR so every node is reachable from root_id_
    {
        std::vector<u8> visit_state(n, 0);
        visit_state[tree->root_id_] = 2;
        std::vector<u32> chain;
        for (u32 i = 0; i < n; ++i) {
            if (visit_state[i] != 0) continue;
            chain.clear();
            u32 cur = i;
            while (cur != kInvalidId && visit_state[cur] == 0) {
                visit_state[cur] = 1;
                chain.push_back(cur);
                cur = tree->nodes_[cur].parent;
            }
            if (cur != kInvalidId && visit_state[cur] == 1) {
                tree->nodes_[cur].parent = tree->root_id_;
            }
            for (u32 x : chain) {
                visit_state[x] = 2;
            }
        }
    }

    // Build flat CSR children_ in 2 linear passes
    for (u32 i = 0; i < n; ++i) {
        if (i != tree->root_id_) {
            ++tree->nodes_[tree->nodes_[i].parent].child_count;
        }
    }
    u32 total_children = 0;
    std::vector<u32> write_cur(n, 0);
    for (u32 i = 0; i < n; ++i) {
        tree->nodes_[i].first_child = total_children;
        write_cur[i] = total_children;
        total_children += tree->nodes_[i].child_count;
    }
    tree->children_.resize(total_children);
    for (u32 i = 0; i < n; ++i) {
        if (i != tree->root_id_) {
            const u32 p = tree->nodes_[i].parent;
            tree->children_[write_cur[p]++] = i;
        }
    }

    // Iterative BFS from root_id_ followed by bottom-up reverse aggregation
    std::vector<u32> order;
    order.reserve(n);
    order.push_back(tree->root_id_);
    for (size_t q = 0; q < order.size(); ++q) {
        const u32 u = order[q];
        const u32 fc = tree->nodes_[u].first_child;
        const u32 cc = tree->nodes_[u].child_count;
        const bool parent_sys_meta = tree->nodes_[u].is_system_meta();
        for (u32 k = 0; k < cc; ++k) {
            const u32 cid = tree->children_[fc + k];
            if (parent_sys_meta) {
                tree->nodes_[cid].flags |= kDiskNodeSystemMeta;
            }
            order.push_back(cid);
        }
    }
    for (size_t idx = order.size(); idx-- > 1; ) {
        const u32 cid = order[idx];
        const DiskNode& ch = tree->nodes_[cid];
        DiskNode& p = tree->nodes_[ch.parent];
        p.logical_size += ch.logical_size;
        p.allocated_size += ch.allocated_size;
        if (ch.is_dir()) {
            p.folder_count += 1u + ch.folder_count;
            p.file_count += ch.file_count;
        } else {
            p.file_count += 1u;
        }
        if (ch.mtime > p.mtime) {
            p.mtime = ch.mtime;
        }
    }

    // Sort every directory's child span descending by size
    for (u32 i = 0; i < n; ++i) {
        if (tree->nodes_[i].child_count > 1) {
            tree->sort_child_range(tree->nodes_[i].first_child, tree->nodes_[i].child_count);
        }
    }

    // Populate files_by_size_ with all alive non-dir, non-virtual nodes
    for (u32 i = 0; i < n; ++i) {
        const DiskNode& dn = tree->nodes_[i];
        if (dn.is_alive() && !dn.is_dir() && !dn.is_virtual()) {
            tree->files_by_size_.push_back(i);
        }
    }
    std::sort(tree->files_by_size_.begin(), tree->files_by_size_.end(),
              [&tree](u32 a_id, u32 b_id) noexcept {
                  const DiskNode& a = tree->nodes_[a_id];
                  const DiskNode& b = tree->nodes_[b_id];
                  if (a.allocated_size != b.allocated_size) return a.allocated_size > b.allocated_size;
                  if (a.logical_size != b.logical_size) return a.logical_size > b.logical_size;
                  return a_id < b_id;
              });

    // Accumulate and sort extension statistics
    const u32 ext_cnt = tree->exts_.count();
    std::vector<ExtStat> accum(ext_cnt);
    tree->ext_id_to_color_.resize(ext_cnt);
    for (u32 eid = 0; eid < ext_cnt; ++eid) {
        const u8 col = classify_ext_color(tree->exts_.name(static_cast<u16>(eid)));
        tree->ext_id_to_color_[eid] = col;
        accum[eid].ext_id = static_cast<u16>(eid);
        accum[eid].color_idx = col;
    }
    for (u32 fid : tree->files_by_size_) {
        const DiskNode& fn = tree->nodes_[fid];
        ExtStat& st = accum[fn.ext_id];
        st.allocated_size += fn.allocated_size;
        st.logical_size += fn.logical_size;
        ++st.file_count;
    }
    tree->ext_stats_.reserve(ext_cnt);
    for (const ExtStat& st : accum) {
        if (st.file_count > 0) {
            tree->ext_stats_.push_back(st);
        }
    }
    std::sort(tree->ext_stats_.begin(), tree->ext_stats_.end(),
              [](const ExtStat& a, const ExtStat& b) noexcept {
                  if (a.allocated_size != b.allocated_size) return a.allocated_size > b.allocated_size;
                  if (a.logical_size != b.logical_size) return a.logical_size > b.logical_size;
                  return a.ext_id < b.ext_id;
              });
    tree->rebuild_ext_lookup();

    return tree;
}

std::string_view DiskTree::name(u32 id) const noexcept {
    if (id >= nodes_.size()) return {};
    const DiskNode& n = nodes_[id];
    return names_.get(n.name_off, n.name_len);
}

void DiskTree::get_full_path(u32 id, std::string& out) const {
    out.clear();
    if (id >= nodes_.size()) return;
    if (id == root_id_) {
        const std::string_view rn = name(root_id_);
        out.assign(rn.data(), rn.size());
        if (out.size() == 2 && out[1] == ':') {
            out.push_back('\\');
        }
        return;
    }

    u32 stack_buf[kMaxPathWalkDepth];
    u32 depth = 0;
    u32 cur = id;
    while (cur != kInvalidId && cur < nodes_.size() && depth < kMaxPathWalkDepth) {
        stack_buf[depth++] = cur;
        if (cur == root_id_) break;
        cur = nodes_[cur].parent;
    }
    for (u32 idx = depth; idx-- > 0; ) {
        const std::string_view seg = name(stack_buf[idx]);
        if (!out.empty() && out.back() != '\\' && out.back() != '/') {
            out.push_back('\\');
        }
        out.append(seg.data(), seg.size());
    }
}

std::string DiskTree::get_full_path_str(u32 id) const {
    std::string out;
    get_full_path(id, out);
    return out;
}

std::span<const u32> DiskTree::children_of(u32 dir_id) const noexcept {
    if (dir_id >= nodes_.size()) return {};
    const DiskNode& d = nodes_[dir_id];
    if (d.child_count == 0) return {};
    return std::span<const u32>(children_.data() + d.first_child, d.child_count);
}

u8 DiskTree::ext_color_index(u16 ext_id) const noexcept {
    if (ext_id < ext_id_to_color_.size()) {
        return ext_id_to_color_[ext_id];
    }
    return classify_ext_color(exts_.name(ext_id));
}

DeletionDelta DiskTree::mark_deleted(u32 node_id) {
    DeletionDelta delta{};
    if (node_id >= nodes_.size() ||
        node_id == root_id_ ||
        !nodes_[node_id].is_alive() ||
        nodes_[node_id].is_system_meta() ||
        nodes_[node_id].is_virtual()) {
        return delta;
    }

    std::vector<u32> st;
    st.push_back(node_id);
    while (!st.empty()) {
        const u32 u = st.back();
        st.pop_back();
        if (u >= nodes_.size() || !nodes_[u].is_alive()) continue;

        DiskNode& nu = nodes_[u];
        nu.flags &= static_cast<u8>(~kDiskNodeAlive);

        if (!nu.is_dir()) {
            delta.logical_freed += nu.logical_size;
            delta.allocated_freed += nu.allocated_size;
            ++delta.files_removed;

            if (nu.ext_id < ext_id_to_stat_.size()) {
                const u32 stat_idx = ext_id_to_stat_[nu.ext_id];
                if (stat_idx < ext_stats_.size()) {
                    ExtStat& es = ext_stats_[stat_idx];
                    es.allocated_size = (es.allocated_size > nu.allocated_size)
                        ? (es.allocated_size - nu.allocated_size) : 0ULL;
                    es.logical_size = (es.logical_size > nu.logical_size)
                        ? (es.logical_size - nu.logical_size) : 0ULL;
                    if (es.file_count > 0) --es.file_count;
                }
            }
        } else {
            ++delta.folders_removed;
            const u32 fc = nu.first_child;
            const u32 cc = nu.child_count;
            for (u32 k = 0; k < cc; ++k) {
                const u32 cid = children_[fc + k];
                if (cid < nodes_.size() && nodes_[cid].is_alive()) {
                    st.push_back(cid);
                }
            }
        }
    }

    u32 p = nodes_[node_id].parent;
    u32 depth_guard = 0;
    while (p != kInvalidId && p < nodes_.size() && depth_guard < nodes_.size()) {
        DiskNode& np = nodes_[p];
        np.logical_size = (np.logical_size > delta.logical_freed)
            ? (np.logical_size - delta.logical_freed) : 0ULL;
        np.allocated_size = (np.allocated_size > delta.allocated_freed)
            ? (np.allocated_size - delta.allocated_freed) : 0ULL;
        np.file_count = (np.file_count > delta.files_removed)
            ? (np.file_count - delta.files_removed) : 0u;
        np.folder_count = (np.folder_count > delta.folders_removed)
            ? (np.folder_count - delta.folders_removed) : 0u;
        if (np.child_count > 1) {
            sort_child_range(np.first_child, np.child_count);
        }
        p = np.parent;
        ++depth_guard;
    }

    space_.used_bytes = (space_.used_bytes > delta.allocated_freed)
        ? (space_.used_bytes - delta.allocated_freed) : 0ULL;
    space_.free_bytes += delta.allocated_freed;
    if (space_.total_bytes > 0 && space_.free_bytes > space_.total_bytes) {
        space_.free_bytes = space_.total_bytes;
    }

    std::erase_if(ext_stats_, [](const ExtStat& e) noexcept { return e.file_count == 0; });
    std::sort(ext_stats_.begin(), ext_stats_.end(),
              [](const ExtStat& a, const ExtStat& b) noexcept {
                  if (a.allocated_size != b.allocated_size) return a.allocated_size > b.allocated_size;
                  if (a.logical_size != b.logical_size) return a.logical_size > b.logical_size;
                  return a.ext_id < b.ext_id;
              });
    rebuild_ext_lookup();

    return delta;
}

u32 DiskTree::append_virtual_node(std::string_view display_name, u64 allocated_bytes, u8 extra_flags) {
    if (nodes_.empty() || root_id_ >= nodes_.size()) return kInvalidId;
    if (display_name.size() > 65535u) {
        display_name = display_name.substr(0, 65535u);
    }

    const u32 new_id = static_cast<u32>(nodes_.size());
    DiskNode vn{};
    vn.parent = root_id_;
    vn.name_off = names_.append(display_name);
    vn.name_len = static_cast<u16>(display_name.size());
    vn.flags = static_cast<u8>(kDiskNodeAlive | kDiskNodeVirtual | extra_flags);
    vn.logical_size = allocated_bytes;
    vn.allocated_size = allocated_bytes;
    nodes_.push_back(vn);

    DiskNode& root = nodes_[root_id_];
    const u32 old_fc = root.first_child;
    const u32 old_cc = root.child_count;
    const u32 new_fc = static_cast<u32>(children_.size());
    children_.resize(static_cast<size_t>(new_fc) + old_cc + 1u);
    if (old_cc > 0) {
        std::memmove(children_.data() + new_fc, children_.data() + old_fc,
                     static_cast<size_t>(old_cc) * sizeof(u32));
    }
    children_[static_cast<size_t>(new_fc) + old_cc] = new_id;
    root.first_child = new_fc;
    root.child_count = old_cc + 1u;
    root.allocated_size += allocated_bytes;
    root.logical_size += allocated_bytes;

    if (root.child_count > 1) {
        sort_child_range(root.first_child, root.child_count);
    }

    return new_id;
}

bool DiskTree::export_tree_csv(const std::wstring& path, u32 root_node) const {
    if (nodes_.empty()) return false;
    const u32 start = (root_node == kInvalidId) ? root_id_ : root_node;
    if (start >= nodes_.size() || !nodes_[start].is_alive()) return false;

    CsvWriter writer;
    if (!writer.open(path)) return false;

    const DiskNode& sn = nodes_[start];
    const bool use_allocated = (sn.allocated_size > 0);
    const u64 denom = use_allocated ? sn.allocated_size : sn.logical_size;

    std::string path_tmp;
    path_tmp.reserve(512);

    std::vector<u32> st;
    st.push_back(start);
    while (!st.empty()) {
        const u32 u = st.back();
        st.pop_back();
        if (u >= nodes_.size() || !nodes_[u].is_alive()) continue;

        if (!writer.write_row(*this, u, denom, use_allocated, path_tmp)) {
            return false;
        }

        const DiskNode& nu = nodes_[u];
        for (u32 k = nu.child_count; k-- > 0; ) {
            const u32 cid = children_[static_cast<size_t>(nu.first_child) + k];
            if (cid < nodes_.size() && nodes_[cid].is_alive()) {
                st.push_back(cid);
            }
        }
    }

    return writer.finish();
}

bool DiskTree::export_nodes_csv(const std::wstring& path, const std::vector<u32>& node_ids) const {
    if (nodes_.empty()) return false;
    CsvWriter writer;
    if (!writer.open(path)) return false;

    const DiskNode& rn = nodes_[root_id_];
    const bool use_allocated = (rn.allocated_size > 0);
    const u64 denom = use_allocated ? rn.allocated_size : rn.logical_size;

    std::string path_tmp;
    path_tmp.reserve(512);
    for (u32 id : node_ids) {
        if (id < nodes_.size() && nodes_[id].is_alive()) {
            if (!writer.write_row(*this, id, denom, use_allocated, path_tmp)) {
                return false;
            }
        }
    }

    return writer.finish();
}

u32 DiskTree::palette_rgb(u8 color_idx, bool dark_theme) noexcept {
    const u8 idx = static_cast<u8>(color_idx & 0x0Fu);
    return dark_theme ? kDarkPalette[idx] : kLightPalette[idx];
}

u8 DiskTree::classify_ext_color(std::string_view ext_lower) noexcept {
    if (ext_lower.empty()) return 15u;

    char low_buf[32];
    std::string_view ext = ext_lower;
    if (ext_lower.size() <= sizeof(low_buf)) {
        bool has_upper = false;
        for (char c : ext_lower) {
            if (c >= 'A' && c <= 'Z') {
                has_upper = true;
                break;
            }
        }
        if (has_upper) {
            for (size_t i = 0; i < ext_lower.size(); ++i) {
                low_buf[i] = ascii_lower(ext_lower[i]);
            }
            ext = std::string_view(low_buf, ext_lower.size());
        }
    }

    // 0: Video
    if (in_list(ext, { "mp4", "mkv", "avi", "mov", "wmv", "flv", "webm", "m4v", "mpg", "mpeg", "m2ts", "vob", "3gp", "rmvb" })) {
        return 0u;
    }
    // 1: Archive & Disk Images
    if (in_list(ext, { "zip", "7z", "rar", "tar", "gz", "bz2", "xz", "zst", "iso", "img", "vhd", "vhdx", "vmdk", "cab", "wim", "esd", "dmg" })) {
        return 1u;
    }
    // 2: Game Assets & Packages
    if (in_list(ext, { "pak", "uasset", "umap", "upk", "unity3d", "asset", "bundle", "vpk", "gcf", "bsa", "ba2", "rpf", "wad", "cas", "sb", "toc", "utoc", "ucas" })) {
        return 2u;
    }
    // 3: Executables & Libraries
    if (in_list(ext, { "exe", "dll", "sys", "msi", "msix", "appx", "bat", "cmd", "ps1", "com", "scr", "so", "dylib", "lib", "a", "pdb" })) {
        return 3u;
    }
    // 4: Images & Textures
    if (in_list(ext, { "png", "jpg", "jpeg", "gif", "bmp", "webp", "tiff", "tif", "psd", "tga", "dds", "exr", "hdr", "raw", "cr2", "nef", "svg", "ico", "heic", "avif" })) {
        return 4u;
    }
    // 5: Audio
    if (in_list(ext, { "mp3", "flac", "wav", "aac", "ogg", "opus", "wma", "m4a", "aiff", "alac", "mid", "midi" })) {
        return 5u;
    }
    // 6: Documents & Ebooks
    if (in_list(ext, { "pdf", "doc", "docx", "xls", "xlsx", "ppt", "pptx", "txt", "md", "rtf", "odt", "ods", "odp", "csv", "epub", "mobi", "chm" })) {
        return 6u;
    }
    // 7: Code & Config
    if (in_list(ext, { "cpp", "c", "h", "hpp", "cc", "cxx", "cs", "java", "py", "js", "ts", "tsx", "jsx", "rs", "go", "rb", "php", "swift", "kt", "lua", "hlsl", "glsl", "json", "xml", "yaml", "yml", "toml", "ini", "cfg", "cmake" })) {
        return 7u;
    }
    // 8: Databases, Logs & Binary Data
    if (in_list(ext, { "db", "sqlite", "sqlite3", "mdf", "ldf", "bak", "log", "dmp", "etl", "tmp", "cache", "bin", "dat", "idx" })) {
        return 8u;
    }
    // 9: 3D Models, CAD & Fonts
    if (in_list(ext, { "fbx", "obj", "gltf", "glb", "blend", "max", "ma", "mb", "stl", "step", "dwg", "dxf", "ttf", "otf", "woff", "woff2" })) {
        return 9u;
    }

    // Deterministic FNV-1a spread across slots 0..14 (leaving slot 15 neutral for empty ext)
    u32 h = 2166136261u;
    for (unsigned char ch : ext) {
        h ^= static_cast<u32>(ascii_lower(static_cast<char>(ch)));
        h *= 16777619u;
    }
    return static_cast<u8>(h % 15u);
}

void DiskTree::sort_child_range(u32 first_child, u32 child_count) noexcept {
    if (child_count <= 1) return;
    auto begin = children_.begin() + static_cast<ptrdiff_t>(first_child);
    auto end = begin + static_cast<ptrdiff_t>(child_count);
    std::sort(begin, end, [this](u32 a_id, u32 b_id) noexcept {
        const DiskNode& a = nodes_[a_id];
        const DiskNode& b = nodes_[b_id];
        if (a.is_alive() != b.is_alive()) return a.is_alive() && !b.is_alive();
        if (a.allocated_size != b.allocated_size) return a.allocated_size > b.allocated_size;
        if (a.logical_size != b.logical_size) return a.logical_size > b.logical_size;
        if (a.is_dir() != b.is_dir()) return a.is_dir() && !b.is_dir();
        if (a.name_len != b.name_len) return a.name_len < b.name_len;
        return a_id < b_id;
    });
}

void DiskTree::rebuild_ext_lookup() {
    ext_id_to_stat_.assign(exts_.count(), kInvalidId);
    for (size_t i = 0; i < ext_stats_.size(); ++i) {
        const u16 eid = ext_stats_[i].ext_id;
        if (eid < ext_id_to_stat_.size()) {
            ext_id_to_stat_[eid] = static_cast<u32>(i);
        }
    }
}

} // namespace hs

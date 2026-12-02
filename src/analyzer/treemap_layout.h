#pragma once

#include "analyzer/disk_tree.h"
#include <vector>

namespace hs {

struct TreemapRect {
    u32   node_id    = kInvalidId;
    float x0 = 0.0f, y0 = 0.0f, x1 = 0.0f, y1 = 0.0f; // Pixel coords [x0, x1) x [y0, y1)
    u8    color_idx  = 0;
    u8    depth      = 0;
    bool  is_dir     = false;
    bool  is_grouped = false; // True when representing coalesced tiny tail items under parent dir
};

struct TreemapOptions {
    int   max_depth      = 24;
    float min_rect_area  = 9.0f;
    float tiny_item_area = 3.0f;
    int   max_rects      = 60000;
};

// Pure geometric Bruls-Huizing-van Wijk Squarified Treemap layout.
// Uses allocated_size as weight; falls back to logical_size when root.allocated_size == 0 && root.logical_size > 0
// (e.g., folders containing only NTFS Resident small files).
void compute_squarified_treemap(
    const DiskTree& tree,
    u32 root_node_id,
    float width,
    float height,
    std::vector<TreemapRect>& out_rects,
    const TreemapOptions& opts = {});

} // namespace hs

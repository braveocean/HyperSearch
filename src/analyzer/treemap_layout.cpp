#include "analyzer/treemap_layout.h"

#include <algorithm>
#include <cmath>

namespace hs {

namespace {

struct LayoutItem {
    u32    node_id    = kInvalidId;
    double weight     = 0.0;
    u8     color_idx  = DiskTree::kNoExtColorIdx;
    bool   is_dir     = false;
    bool   is_grouped = false;
};

[[nodiscard]] double worst_aspect(double r_min, double r_max, double sum, double s2) noexcept {
    const double sum2 = sum * sum;
    if (sum2 <= 0.0 || s2 <= 0.0 || r_min <= 0.0) {
        return 1e300;
    }
    const double a = (s2 * r_max) / sum2;
    const double b = sum2 / (s2 * r_min);
    return (a > b) ? a : b;
}

class SquarifiedLayouter {
public:
    SquarifiedLayouter(const DiskTree& tree, bool use_logical,
                       const TreemapOptions& opts, std::vector<TreemapRect>& out) noexcept
        : tree_(tree), use_logical_(use_logical), opts_(opts), out_(out) {}

    void layout_subtree(u32 dir_id, float x0, float y0, float x1, float y1, int depth) {
        if (static_cast<int>(out_.size()) >= opts_.max_rects) return;
        if (x1 - x0 <= 0.0f || y1 - y0 <= 0.0f) return;

        const auto children = tree_.children_of(dir_id);
        if (children.empty()) return;

        std::vector<LayoutItem> items;
        items.reserve(children.size());
        double total_weight = 0.0;
        bool sorted = true;

        for (u32 cid : children) {
            if (cid >= tree_.node_count() || !tree_.is_alive(cid)) continue;
            const DiskNode& cn = tree_.node(cid);
            const double w = weight_of(cn);
            if (w <= 0.0) continue;
            if (!items.empty() && w > items.back().weight) {
                sorted = false;
            }
            LayoutItem it{};
            it.node_id = cid;
            it.weight = w;
            it.is_dir = cn.is_dir();
            it.color_idx = cn.is_dir() ? dominant_color_of(cid) : tree_.ext_color_index(cn.ext_id);
            items.push_back(it);
            total_weight += w;
        }

        if (items.empty() || total_weight <= 0.0) return;
        if (!sorted) {
            std::stable_sort(items.begin(), items.end(), [](const LayoutItem& a, const LayoutItem& b) noexcept {
                return a.weight > b.weight;
            });
        }

        const double total_area = static_cast<double>(x1 - x0) * static_cast<double>(y1 - y0);
        if (total_area <= 0.0) return;

        // Coalesce tiny tail items into a single synthetic grouped rect to avoid sub-pixel slivers
        if (opts_.tiny_item_area > 0.0f && items.size() >= 3) {
            size_t split_idx = items.size();
            for (size_t i = 0; i < items.size(); ++i) {
                const double proj_area = (items[i].weight / total_weight) * total_area;
                if (proj_area < static_cast<double>(opts_.tiny_item_area) && (items.size() - i) >= 3) {
                    split_idx = i;
                    break;
                }
            }
            if (split_idx < items.size()) {
                double tiny_sum = 0.0;
                const u8 tail_color = items[split_idx].color_idx;
                for (size_t i = split_idx; i < items.size(); ++i) {
                    tiny_sum += items[i].weight;
                }
                items.resize(split_idx);
                LayoutItem grouped{};
                grouped.node_id = dir_id;
                grouped.weight = tiny_sum;
                grouped.color_idx = tail_color;
                grouped.is_dir = false;
                grouped.is_grouped = true;
                auto pos = std::lower_bound(items.begin(), items.end(), grouped.weight,
                                            [](const LayoutItem& a, double w) noexcept {
                                                return a.weight > w;
                                            });
                items.insert(pos, grouped);
            }
        }

        float rx0 = x0;
        float ry0 = y0;
        float rx1 = x1;
        float ry1 = y1;
        double rem_weight = total_weight;
        size_t idx = 0;
        const size_t n = items.size();

        while (idx < n && static_cast<int>(out_.size()) < opts_.max_rects) {
            const float rw = rx1 - rx0;
            const float rh = ry1 - ry0;
            if (rw <= 1e-4f || rh <= 1e-4f || rem_weight <= 0.0) {
                break;
            }

            if ((rw <= 0.5f || rh <= 0.5f) && (n - idx) >= 2) {
                TreemapRect gr{};
                gr.node_id = dir_id;
                gr.x0 = rx0;
                gr.y0 = ry0;
                gr.x1 = rx1;
                gr.y1 = ry1;
                gr.color_idx = items[idx].color_idx;
                gr.depth = static_cast<u8>(depth);
                gr.is_dir = false;
                gr.is_grouped = true;
                out_.push_back(gr);
                break;
            }

            const double rem_area = static_cast<double>(rw) * static_cast<double>(rh);
            const double scale = rem_area / rem_weight;
            const double short_side = static_cast<double>(std::min(rw, rh));
            const double s2 = short_side * short_side;

            size_t row_end = idx + 1;
            double row_weight_sum = items[idx].weight;
            double row_area_sum = row_weight_sum * scale;
            double row_max = row_area_sum;
            double row_min = row_area_sum;
            double cur_worst = worst_aspect(row_min, row_max, row_area_sum, s2);

            while (row_end < n) {
                const double cand_area = items[row_end].weight * scale;
                const double next_sum = row_area_sum + cand_area;
                const double next_min = std::min(row_min, cand_area);
                const double next_max = std::max(row_max, cand_area);
                const double next_worst = worst_aspect(next_min, next_max, next_sum, s2);
                if (next_worst <= cur_worst) {
                    row_weight_sum += items[row_end].weight;
                    row_area_sum = next_sum;
                    row_min = next_min;
                    row_max = next_max;
                    cur_worst = next_worst;
                    ++row_end;
                } else {
                    break;
                }
            }

            if (rw >= rh) {
                // Vertical strip on left side of remaining box
                const double rem_h = static_cast<double>(ry1 - ry0);
                const double strip_w = (row_end == n) ? static_cast<double>(rw) : (row_area_sum / rem_h);
                const float strip_x0 = rx0;
                const float strip_x1 = (row_end == n)
                    ? rx1
                    : std::clamp(static_cast<float>(static_cast<double>(rx0) + strip_w), rx0, rx1);

                double cur_y = static_cast<double>(ry0);
                for (size_t k = idx; k < row_end; ++k) {
                    const float iy0 = std::clamp(static_cast<float>(cur_y), ry0, ry1);
                    const double frac = (row_weight_sum > 0.0) ? (items[k].weight / row_weight_sum) : 0.0;
                    const double next_y = (k + 1 == row_end)
                        ? static_cast<double>(ry1)
                        : (cur_y + rem_h * frac);
                    const float iy1 = (k + 1 == row_end)
                        ? ry1
                        : std::clamp(static_cast<float>(next_y), iy0, ry1);
                    cur_y = next_y;

                    emit_or_recurse(items[k], strip_x0, iy0, strip_x1, iy1, depth);
                    if (static_cast<int>(out_.size()) >= opts_.max_rects) break;
                }

                rx0 = strip_x1;
            } else {
                // Horizontal strip on top side of remaining box
                const double rem_w = static_cast<double>(rx1 - rx0);
                const double strip_h = (row_end == n) ? static_cast<double>(rh) : (row_area_sum / rem_w);
                const float strip_y0 = ry0;
                const float strip_y1 = (row_end == n)
                    ? ry1
                    : std::clamp(static_cast<float>(static_cast<double>(ry0) + strip_h), ry0, ry1);

                double cur_x = static_cast<double>(rx0);
                for (size_t k = idx; k < row_end; ++k) {
                    const float ix0 = std::clamp(static_cast<float>(cur_x), rx0, rx1);
                    const double frac = (row_weight_sum > 0.0) ? (items[k].weight / row_weight_sum) : 0.0;
                    const double next_x = (k + 1 == row_end)
                        ? static_cast<double>(rx1)
                        : (cur_x + rem_w * frac);
                    const float ix1 = (k + 1 == row_end)
                        ? rx1
                        : std::clamp(static_cast<float>(next_x), ix0, rx1);
                    cur_x = next_x;

                    emit_or_recurse(items[k], ix0, strip_y0, ix1, strip_y1, depth);
                    if (static_cast<int>(out_.size()) >= opts_.max_rects) break;
                }

                ry0 = strip_y1;
            }

            rem_weight = std::max(0.0, rem_weight - row_weight_sum);
            idx = row_end;
        }
    }

private:
    [[nodiscard]] double weight_of(const DiskNode& n) const noexcept {
        return static_cast<double>(use_logical_ ? n.logical_size : n.allocated_size);
    }

    [[nodiscard]] u8 dominant_color_of(u32 dir_id) const noexcept {
        // Walk largest alive child down to a file so collapsed small directories inherit
        // a real representative file-type color instead of flat gray.
        u32 cur = dir_id;
        for (int hops = 0; hops < 12; ++hops) {
            const auto children = tree_.children_of(cur);
            u32 best_child = kInvalidId;
            for (u32 cid : children) {
                if (cid < tree_.node_count() && tree_.is_alive(cid) && weight_of(tree_.node(cid)) > 0.0) {
                    best_child = cid;
                    break; // children_of is already sorted DESC by allocated_size
                }
            }
            if (best_child == kInvalidId) break;
            const DiskNode& cn = tree_.node(best_child);
            if (!cn.is_dir()) {
                return tree_.ext_color_index(cn.ext_id);
            }
            cur = best_child;
        }
        // Fallback: deterministic vivid hue from directory name so even folders of extensionless files look distinct
        const std::string_view nm = tree_.name(dir_id);
        if (nm.empty()) return DiskTree::kNoExtColorIdx;
        return DiskTree::classify_ext_color(nm);
    }

    [[nodiscard]] bool has_layoutable_children(u32 dir_id) const noexcept {
        const auto children = tree_.children_of(dir_id);
        for (u32 cid : children) {
            if (cid < tree_.node_count() && tree_.is_alive(cid) && weight_of(tree_.node(cid)) > 0.0) {
                return true;
            }
        }
        return false;
    }

    void emit_or_recurse(const LayoutItem& item, float ix0, float iy0, float ix1, float iy1, int depth) {
        if (ix1 <= ix0 || iy1 <= iy0) return;
        if (static_cast<int>(out_.size()) >= opts_.max_rects) return;

        const float iw = ix1 - ix0;
        const float ih = iy1 - iy0;
        const float iarea = iw * ih;
        const int max_d = std::min(opts_.max_depth, 255);
        const bool can_subdivide = item.is_dir && !item.is_grouped &&
                                   (depth + 1 < max_d) &&
                                   (iarea >= opts_.min_rect_area) &&
                                   (iw >= 4.0f) && (ih >= 4.0f) &&
                                   (static_cast<int>(out_.size()) + 1 < opts_.max_rects) &&
                                   has_layoutable_children(item.node_id);

        TreemapRect tr{};
        tr.node_id = item.node_id;
        tr.x0 = ix0;
        tr.y0 = iy0;
        tr.x1 = ix1;
        tr.y1 = iy1;
        tr.color_idx = item.color_idx;
        tr.depth = static_cast<u8>(depth);
        tr.is_dir = item.is_dir && !item.is_grouped;
        tr.is_grouped = item.is_grouped;
        out_.push_back(tr);

        if (can_subdivide) {
            float sx0 = ix0;
            float sy0 = iy0;
            float sx1 = ix1;
            float sy1 = iy1;
            if (depth < 3 && iw >= 20.0f && ih >= 20.0f) {
                sx0 += 1.0f;
                sy0 += 1.0f;
                sx1 -= 1.0f;
                sy1 -= 1.0f;
            }
            layout_subtree(item.node_id, sx0, sy0, sx1, sy1, depth + 1);
        }
    }

    const DiskTree&           tree_;
    bool                      use_logical_;
    const TreemapOptions&     opts_;
    std::vector<TreemapRect>& out_;
};

} // namespace

void compute_squarified_treemap(
    const DiskTree& tree,
    u32 root_node_id,
    float width,
    float height,
    std::vector<TreemapRect>& out_rects,
    const TreemapOptions& opts) {
    out_rects.clear();

    if (!std::isfinite(width) || !std::isfinite(height)) return;
    if (width < 1.0f || height < 1.0f) return;
    if (opts.max_depth <= 0 || opts.max_rects <= 0) return;
    if (root_node_id >= tree.node_count() || !tree.is_alive(root_node_id)) return;

    const DiskNode& root = tree.node(root_node_id);
    const bool use_logical = (root.allocated_size == 0 && root.logical_size > 0);
    const double root_weight = static_cast<double>(use_logical ? root.logical_size : root.allocated_size);
    if (root_weight <= 0.0) return;

    if (out_rects.capacity() == 0) {
        out_rects.reserve(std::min<size_t>(static_cast<size_t>(opts.max_rects), 1024u));
    }

    SquarifiedLayouter layouter(tree, use_logical, opts, out_rects);
    layouter.layout_subtree(root_node_id, 0.0f, 0.0f, width, height, 0);
}

} // namespace hs

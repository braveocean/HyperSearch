#pragma once

#include "analyzer/disk_tree.h"
#include "analyzer/treemap_layout.h"
#include "ui/theme.h"

#include <windows.h>
#include <functional>
#include <string>
#include <vector>

namespace hs {

// Pure Win32 double-buffered Cushion Treemap control (32-bit DIBSection cache + instant hover/select overlay).
class TreemapControl {
public:
    static constexpr u16 kNoExtHighlight = 0xFFFFu;

    TreemapControl() = default;
    ~TreemapControl();

    TreemapControl(const TreemapControl&) = delete;
    TreemapControl& operator=(const TreemapControl&) = delete;

    bool create(HWND parent, HINSTANCE hinst, const ThemePalette* theme, int ctrl_id);
    void destroy();

    [[nodiscard]] HWND hwnd() const noexcept { return hwnd_; }
    void set_theme(const ThemePalette* theme);
    void set_data(const DiskTree* tree, u32 drill_root_id);
    void set_selected_node(u32 node_id);
    void set_highlight_ext(u16 ext_id);
    void rebuild_bitmap();

    // Callbacks fired on UI thread
    std::function<void(u32 node_id)>                  on_select;
    std::function<void(u32 dir_id)>                   on_drill;
    std::function<void(u32 node_id, POINT screen_pt)> on_context_menu;

private:
    static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

    void free_dib() noexcept;
    void ensure_dib(int w, int h);
    void render_cushion_rect(const TreemapRect& r, u32 base_rgb, bool dimmed, int w, int h) noexcept;
    [[nodiscard]] int hit_test(int x, int y) const noexcept;
    void paint(HDC hdc);
    [[nodiscard]] bool find_node_bounds(u32 target_node_id, RECT& out_rc) const noexcept;

    HWND                hwnd_ = nullptr;
    const ThemePalette* theme_ = nullptr;
    const DiskTree*     tree_ = nullptr;
    u32                 drill_root_ = kInvalidId;
    u32                 selected_node_ = kInvalidId;
    u16                 highlight_ext_ = kNoExtHighlight;

    std::vector<TreemapRect> rects_;
    std::vector<int>         leaf_indices_; // Indices into rects_ that are painted leaf tiles

    HBITMAP dib_ = nullptr;
    u32*    dib_bits_ = nullptr;
    int     dib_w_ = 0;
    int     dib_h_ = 0;

    int     hovered_rect_idx_ = -1;
    int     hover_quad_ = -1;
    bool    tracking_mouse_ = false;
};

} // namespace hs

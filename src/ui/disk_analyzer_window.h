#pragma once

#include "analyzer/cleanup_advisor.h"
#include "analyzer/disk_scanner.h"
#include "analyzer/disk_tree.h"
#include "analyzer/duplicate_finder.h"
#include "ui/icon_cache.h"
#include "ui/theme.h"
#include "ui/treemap_control.h"

#include <windows.h>
#include <commctrl.h>
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

namespace hs {

// WizTree-style independent top-level Win32 Disk Space Analyzer window.
class DiskAnalyzerWindow {
public:
    DiskAnalyzerWindow(HINSTANCE hinst,
                       bool dark_theme,
                       std::function<void(const std::string&)> on_search_in_main,
                       std::function<void()> on_relaunch_admin,
                       std::function<void()> on_closed);
    ~DiskAnalyzerWindow();

    DiskAnalyzerWindow(const DiskAnalyzerWindow&) = delete;
    DiskAnalyzerWindow& operator=(const DiskAnalyzerWindow&) = delete;

    bool create_and_show(HWND reference_wnd = nullptr);
    void bring_to_front();
    void close_and_destroy();
    void apply_theme(bool dark);

    [[nodiscard]] bool is_open() const noexcept { return hwnd_ != nullptr && IsWindow(hwnd_) != FALSE; }
    [[nodiscard]] bool is_in_modal() const noexcept { return modal_depth_ > 0; }
    [[nodiscard]] HWND hwnd() const noexcept { return hwnd_; }

    // Handles window-scoped keyboard shortcuts (called from MainWindow::run_message_loop)
    bool handle_accelerator(const MSG& msg);

private:
    static constexpr UINT WM_DA_ICON_READY    = WM_APP + 10;
    static constexpr UINT WM_DA_SCAN_PROGRESS = WM_APP + 11;
    static constexpr UINT WM_DA_SCAN_DONE     = WM_APP + 12;
    static constexpr UINT WM_DA_DUP_PROGRESS  = WM_APP + 13;
    static constexpr UINT WM_DA_DUP_DONE      = WM_APP + 14;

    static constexpr UINT_PTR kTimerFileFilter = 201;
    static constexpr UINT_PTR kTimerScanAnim   = 202;

    struct VisibleRow {
        u32  node_id  = kInvalidId;
        u16  depth    = 0;
        bool expanded = false;
    };

    struct DupRow {
        u32  group_idx = 0;
        u32  node_id   = kInvalidId;
        bool checked   = false;
    };

    struct ModalScope;

    static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    static LRESULT CALLBACK tab_subclass_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp,
                                              UINT_PTR uid, DWORD_PTR ref_data);

    void create_controls();
    void init_custom_gdi();
    void free_custom_gdi() noexcept;
    void rescale_columns(int old_dpi, int new_dpi);
    void layout();
    void switch_tab(int tab_idx);
    void paint(HDC hdc);
    void paint_capacity_bar(HDC hdc);
    void paint_breadcrumb(HDC hdc);
    void paint_status_bar(HDC hdc);
    void paint_splitters(HDC hdc);
    void paint_ext_header(HDC hdc);

    // Target enumeration & scanning
    void refresh_targets(bool preserve_selection = true);
    void populate_target_combo();
    void on_target_combo_changed();
    void start_scan();
    void cancel_scan();
    void on_scan_done(u64 gen);

    // View builders & filters
    [[nodiscard]] bool has_alive_children(u32 dir_id) const noexcept;
    void rebuild_tree_rows();
    void toggle_tree_expand(int row_idx, bool recursive_expand_only = false);
    void reveal_and_select_node(u32 node_id);
    void drill_treemap_to(u32 dir_id);
    void apply_file_filters();
    void sort_filtered_files();
    void update_files_sort_arrows();
    void apply_cleanup_filter();
    void update_cleanup_summary();
    void rebuild_dup_rows(const std::unordered_set<u32>* checked_ids = nullptr);
    void start_dup_search();
    void cancel_and_join_dup_worker();
    void on_dup_done(u64 gen);
    void apply_dup_keep_strategy();
    void update_dup_status();
    void update_breadcrumb_buttons();
    void refresh_views_after_tree_mutation();
    void set_status_message(const std::wstring& msg);

    // ListView callbacks
    void on_tree_getdispinfo(NMLVDISPINFOW* di);
    LRESULT on_tree_customdraw(NMLVCUSTOMDRAW* cd);
    void on_tree_click(const NMITEMACTIVATE* nmia);
    void on_tree_dblclick(const NMITEMACTIVATE* nmia);
    void on_tree_keydown(const NMLVKEYDOWN* kd);

    void on_files_getdispinfo(NMLVDISPINFOW* di);
    LRESULT on_files_customdraw(NMLVCUSTOMDRAW* cd);
    void on_files_column_click(int col);

    void on_cleanup_getdispinfo(NMLVDISPINFOW* di);
    LRESULT on_cleanup_customdraw(NMLVCUSTOMDRAW* cd);
    void on_cleanup_click(const NMITEMACTIVATE* nmia);

    void on_dups_getdispinfo(NMLVDISPINFOW* di);
    LRESULT on_dups_customdraw(NMLVCUSTOMDRAW* cd);
    void on_dups_click(const NMITEMACTIVATE* nmia);

    void on_ext_getdispinfo(NMLVDISPINFOW* di);
    LRESULT on_ext_customdraw(NMLVCUSTOMDRAW* cd);
    void on_ext_click(const NMITEMACTIVATE* nmia);
    void on_ext_dblclick(const NMITEMACTIVATE* nmia);

    void on_command(int id, int code);
    LRESULT on_notify(NMHDR* nm);
    int resolve_node_icon_index(u32 node_id);
    void draw_checkbox_cell(HDC hdc, HWND lv, int row, COLORREF bg_col, bool checked,
                            u32 node_id, const std::wstring& text);
    void handle_list_common_keydown(int tab_idx, HWND lv, const NMLVKEYDOWN* kd);

    // Actions & deletion
    [[nodiscard]] std::vector<u32> get_list_selected_node_ids(HWND lv, int tab_idx) const;
    [[nodiscard]] std::vector<u32> get_active_selected_node_ids() const;
    void open_nodes(const std::vector<u32>& ids);
    void open_nodes_folders(const std::vector<u32>& ids);
    void copy_nodes_paths(const std::vector<u32>& ids);
    void show_nodes_context_menu(const std::vector<u32>& ids, POINT screen_pt);
    void delete_nodes(std::vector<u32> ids, bool permanent);
    void export_csv();

    HINSTANCE hinst_ = nullptr;
    HWND      hwnd_  = nullptr;
    bool      initial_dark_ = true;
    bool      in_destructor_ = false;
    std::atomic<bool> closing_{ false };

    std::function<void(const std::string&)> on_search_in_main_;
    std::function<void()>                   on_relaunch_admin_;
    std::function<void()>                   on_closed_;

    ThemePalette theme_{};
    HFONT        font_ui_italic_ = nullptr;
    HBRUSH       br_muted_ = nullptr;
    HBRUSH       br_border_ = nullptr;
    HPEN         pen_check_ = nullptr;

    IconCache icon_cache_;
    int       iml_icon_w_ = 16;
    int       iml_icon_h_ = 16;

    // Top toolbar controls
    HWND combo_target_ = nullptr;
    HWND btn_scan_     = nullptr;
    HWND btn_refresh_  = nullptr;
    HWND btn_export_   = nullptr;
    HWND btn_elevate_  = nullptr;

    // Mode tabs & ListViews
    HWND tab_mode_ = nullptr;
    int  active_tab_ = 0;

    HWND lv_tree_ = nullptr;

    HWND edit_file_filter_ = nullptr;
    HWND edit_ext_filter_  = nullptr;
    HWND combo_file_min_   = nullptr;
    HWND lbl_file_count_   = nullptr;
    HWND lv_files_         = nullptr;

    HWND combo_cleanup_cat_   = nullptr;
    HWND btn_cleanup_sel_all_ = nullptr;
    HWND btn_cleanup_clear_   = nullptr;
    HWND btn_cleanup_run_     = nullptr;
    HWND lbl_cleanup_summary_ = nullptr;
    HWND lv_cleanup_          = nullptr;

    HWND combo_dup_min_  = nullptr;
    HWND btn_dup_scan_   = nullptr;
    HWND combo_dup_keep_ = nullptr;
    HWND btn_dup_auto_   = nullptr;
    HWND btn_dup_del_    = nullptr;
    HWND lbl_dup_status_ = nullptr;
    HWND lv_dups_        = nullptr;

    // Right extension panel
    HWND lv_ext_ = nullptr;

    // Bottom treemap bar & control
    HWND btn_tm_up_        = nullptr;
    HWND btn_tm_root_      = nullptr;
    HWND btn_tm_clear_ext_ = nullptr;
    HWND btn_tm_toggle_    = nullptr;
    TreemapControl treemap_;
    bool treemap_visible_ = true;

    // Layout & splitter state
    float ext_split_ratio_     = 0.26f; // right panel width ratio [0.16, 0.45]
    float treemap_split_ratio_ = 0.34f; // bottom panel height ratio [0.18, 0.65]
    RECT  cap_bar_rc_{};
    RECT  ext_hdr_rc_{};
    RECT  v_splitter_rc_{};
    RECT  h_splitter_rc_{};
    RECT  tm_breadcrumb_rc_{};
    RECT  status_rc_{};
    bool  dragging_v_ = false;
    bool  dragging_h_ = false;

    // Targets & active DiskTree (UI thread exclusively owns tree_)
    std::vector<DiskScanTarget> targets_;
    size_t                      base_volume_count_ = 0;
    int                         selected_target_idx_ = 0;
    std::unique_ptr<DiskTree>   tree_;
    u64                         tree_gen_ = 0;
    int                         modal_depth_ = 0;
    bool                        has_deferred_scan_done_ = false;
    u64                         deferred_scan_done_gen_ = 0;
    u32                         drill_root_ = kInvalidId;
    u16                         active_ext_filter_ = TreemapControl::kNoExtHighlight;
    bool                        suppress_tree_sync_ = false;

    // Tree tab data
    std::vector<VisibleRow> tree_rows_;
    std::unordered_set<u32> expanded_dirs_;

    // File view tab data
    std::vector<u32> filtered_files_;
    u64              filtered_files_bytes_ = 0;
    int              file_sort_col_ = 2; // 实际占用
    bool             file_sort_asc_ = false;

    // Cleanup tab data
    CleanupReport           cleanup_report_;
    std::vector<u32>        cleanup_filtered_;
    std::unordered_set<u32> cleanup_checked_;

    // Duplicate tab data
    std::vector<DuplicateGroup> dup_groups_;
    std::vector<DupRow>         dup_rows_;

    // Background scan worker
    std::atomic<bool> scan_cancel_{ false };
    std::atomic<bool> scanning_{ false };
    std::atomic<u64>  scan_gen_{ 0 };
    std::atomic<u64>  scan_progress_scanned_{ 0 };
    std::atomic<u64>  scan_progress_estimated_{ 0 };
    std::atomic<wchar_t> scan_progress_drive_{ L'C' };
    int               scan_anim_step_ = 0;
    std::thread       scan_thread_;
    std::mutex        scan_res_mtx_;
    DiskScanResult    pending_scan_result_;
    u64               pending_scan_gen_ = 0;

    // Background duplicate worker
    std::atomic<bool> dup_cancel_{ false };
    std::atomic<bool> dup_running_{ false };
    std::atomic<u64>  dup_gen_{ 0 };
    std::atomic<u32>  dup_prog_stage_{ 1 };
    std::atomic<u64>  dup_prog_done_{ 0 };
    std::atomic<u64>  dup_prog_total_{ 0 };
    std::thread       dup_thread_;
    std::mutex        dup_res_mtx_;
    std::vector<DuplicateGroup> pending_dup_groups_;
    u64               pending_dup_gen_ = 0;

    // UI thread scratch & status
    std::wstring status_text_ = L"就绪 · 请选择目标盘符或文件夹并点击“扫描”";
    std::wstring disp_scratch_;
    std::string  path_scratch_;
};

} // namespace hs

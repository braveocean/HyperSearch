#pragma once

#include "core/types.h"
#include "core/settings.h"
#include "index/file_database.h"
#include "ntfs/usn_monitor.h"
#include "query/query_engine.h"
#include "updater/updater.h"
#include "ui/theme.h"
#include "ui/icon_cache.h"
#include "ui/preview_pane.h"

#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace hs {

class DiskAnalyzerWindow;

class MainWindow {
public:
    MainWindow();
    ~MainWindow();

    bool create(HINSTANCE hinst,
                int show_cmd,
                bool start_minimized = false,
                bool force_rebuild = false,
                bool open_analyzer = false,
                std::function<void()> on_release_instance_mutex = nullptr);
    int  run_message_loop();

    static constexpr UINT kMsgActivateExisting = WM_APP + 101;

private:
    static constexpr UINT WM_ICON_READY       = WM_APP + 1;
    static constexpr UINT WM_INDEX_PROGRESS   = WM_APP + 2;
    static constexpr UINT WM_INDEX_READY      = WM_APP + 3;
    static constexpr UINT WM_QUERY_DONE       = WM_APP + 4;
    static constexpr UINT WM_USN_UPDATED      = WM_APP + 5;
    static constexpr UINT WM_UPDATE_AVAILABLE     = WM_APP + 6;
    static constexpr UINT WM_TRAY_ICON            = WM_APP + 7;
    static constexpr UINT WM_DISK_ANALYZER_CLOSED = WM_APP + 8;
    static constexpr UINT WM_RELAUNCH_ADMIN       = WM_APP + 9;

    static constexpr int      kHotkeyIdToggle      = 1;
    static constexpr UINT_PTR kTimerSelectionSync  = 101;
    static constexpr UINT_PTR kTimerUsnRefresh     = 102;

    static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    static LRESULT CALLBACK search_edit_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp,
                                             UINT_PTR uid, DWORD_PTR ref_data);

    void create_menus();
    void create_controls();
    void apply_theme(bool dark);
    void sync_toolbar_heights(int bar_h);
    void layout();
    void setup_tray_icon();
    void remove_tray_icon();
    void schedule_selection_sync();
    void toggle_auto_start();
    void open_options_dialog();
    void open_disk_analyzer();
    void search_folder_in_main(const std::string& dir_utf8);

    // Background indexing & querying
    void start_indexing(bool force_rebuild);
    void schedule_query(bool reset_scroll = true);
    void query_worker_loop();
    void apply_query_result(QueryResult&& qr, bool reset_scroll);
    void start_silent_update_check();

    // UI updates & actions
    void update_status_bar();
    void update_sort_arrows();
    void update_toggle_styles();
    void update_window_title();
    void on_listview_getdispinfo(NMLVDISPINFOW* di);
    LRESULT on_listview_customdraw(NMLVCUSTOMDRAW* cd);
    void on_listview_column_click(int col);
    void on_listview_right_click();
    void on_listview_begin_drag();
    void on_command(int id, int code);

    std::vector<EntryRef> get_selected_entries() const;
    std::vector<std::wstring> get_selected_full_paths() const;
    void open_selected();
    void open_selected_folder();
    void copy_selected_paths(bool name_only);
    void rename_selected();
    void delete_selected();
    void export_results_csv();
    void relaunch_as_admin(bool reopen_analyzer = false);
    void save_database_now();
    void toggle_visibility();

    HINSTANCE    hinst_ = nullptr;
    HWND         hwnd_ = nullptr;
    HWND         edit_search_ = nullptr;
    HWND         btn_case_ = nullptr;
    HWND         btn_word_ = nullptr;
    HWND         btn_path_ = nullptr;
    HWND         btn_regex_ = nullptr;
    HWND         btn_pinyin_ = nullptr;
    HWND         combo_filter_ = nullptr;
    HWND         btn_preview_ = nullptr;
    HWND         btn_disk_analyzer_ = nullptr;
    HWND         listview_ = nullptr;
    HWND         statusbar_ = nullptr;
    HMENU        menu_bar_ = nullptr;

    ThemePalette theme_{};
    AppSettings  settings_{};
    IconCache    icon_cache_;
    PreviewPane  preview_pane_;
    std::unique_ptr<DiskAnalyzerWindow> disk_analyzer_;
    NOTIFYICONDATAW nid_{};
    bool         tray_added_ = false;
    bool         really_closing_ = false;
    bool         skip_save_on_exit_ = false;
    bool         compact_density_ = true;
    std::function<void()> on_release_instance_mutex_;

    // Engine core
    FileDatabase db_;
    std::unique_ptr<QueryEngine> query_engine_;
    FsMonitor    fs_monitor_;

    // Query & results state (UI thread owns displayed_result_)
    SearchOptions search_opts_{};
    SortSpec      sort_spec_{ SortColumn::Name, true };
    std::string   current_query_utf8_;
    QueryResult   displayed_;

    // Async query dispatch
    std::atomic<u64> query_gen_{ 0 };
    std::atomic<bool> shutting_down_{ false };
    std::mutex   query_req_mtx_;
    std::condition_variable query_req_cv_;
    std::string  pending_query_;
    SearchOptions pending_opts_{};
    SortSpec     pending_sort_{};
    u64          pending_gen_ = 0;
    bool         pending_reset_scroll_ = true;
    std::thread  query_thread_;

    std::mutex   query_out_mtx_;
    QueryResult  ready_result_;
    u64          ready_gen_ = 0;
    bool         ready_reset_scroll_ = true;
    bool         dirty_on_show_ = false;

    // Indexing thread
    std::atomic<bool> cancel_index_{ false };
    std::atomic<bool> indexing_{ false };
    std::thread  index_thread_;
    std::wstring index_status_text_;
    double       last_index_ms_ = 0.0;
    bool         used_raw_mft_ = false;
    std::atomic<u64> usn_event_count_{ 0 };

    // Auto-updater
    std::thread  update_check_thread_;
    ReleaseInfo  available_release_;
    bool         has_update_banner_ = false;

    // Temporary scratch buffer for LVN_GETDISPINFOW (UI thread only)
    std::wstring disp_scratch_;
    std::string  path_scratch_;
};

} // namespace hs

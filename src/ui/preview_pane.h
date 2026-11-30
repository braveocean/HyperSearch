#pragma once

#include "core/types.h"
#include "index/file_database.h"
#include "ui/theme.h"
#include <windows.h>
#include <string>

namespace hs {

// Collapsible right-hand Quick Preview Pane (Alt+P):
// Renders WIC hardware-decoded image thumbnails, UTF-8/UTF-16 text/code snippets, and NTFS MFT metadata.
class PreviewPane {
public:
    PreviewPane() = default;
    ~PreviewPane();

    bool create(HWND parent, HINSTANCE hinst, const ThemePalette* theme);
    void destroy();
    void set_theme(const ThemePalette* theme);
    void set_bounds(int x, int y, int w, int h);
    void show(bool visible);
    [[nodiscard]] bool is_visible() const noexcept { return visible_; }
    [[nodiscard]] HWND hwnd() const noexcept { return hwnd_; }

    void update_selection(const FileDatabase& db, const std::vector<EntryRef>& selected, bool force = false);

private:
    static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    void on_paint(HDC hdc, const RECT& rc);
    void clear_bitmap();
    void load_image_thumbnail(const std::wstring& path);
    void load_text_snippet(const std::wstring& path);

    HWND hwnd_ = nullptr;
    const ThemePalette* theme_ = nullptr;
    bool visible_ = true;

    std::wstring title_;
    std::wstring full_path_;
    std::wstring meta_lines_;
    std::wstring text_snippet_;
    HBITMAP      thumb_bmp_ = nullptr;
    int          thumb_w_ = 0;
    int          thumb_h_ = 0;
    int          img_orig_w_ = 0;
    int          img_orig_h_ = 0;
    bool         multi_select_ = false;
    std::vector<EntryRef> last_selected_;
};

} // namespace hs

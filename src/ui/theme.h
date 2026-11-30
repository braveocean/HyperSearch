#pragma once

#include <windows.h>

namespace hs {

struct ThemePalette {
    bool     dark = true;
    COLORREF bg = 0;
    COLORREF surface = 0;
    COLORREF chrome = 0;
    COLORREF border = 0;
    COLORREF fg = 0;
    COLORREF muted = 0;
    COLORREF accent = 0;
    COLORREF accent_fg = 0;
    COLORREF sel_bg = 0;
    COLORREF hover_bg = 0;
    COLORREF mark_bg = 0;
    COLORREF mark_fg = 0;
    COLORREF row_alt = 0;

    HBRUSH   br_bg = nullptr;
    HBRUSH   br_surface = nullptr;
    HBRUSH   br_chrome = nullptr;
    HBRUSH   br_sel_bg = nullptr;
    HBRUSH   br_row_alt = nullptr;
    HBRUSH   br_mark_bg = nullptr;
    HFONT    font_ui = nullptr;
    HFONT    font_ui_bold = nullptr;
    HFONT    font_mono = nullptr;
    int      dpi = 96;
};

bool is_system_dark_mode() noexcept;
void init_theme_palette(ThemePalette& pal, bool dark, int dpi) noexcept;
void free_theme_palette(ThemePalette& pal) noexcept;
void apply_dark_titlebar(HWND hwnd, bool dark) noexcept;
int  scale_dpi(int px, int dpi) noexcept;

} // namespace hs

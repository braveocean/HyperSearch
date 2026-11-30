#include "ui/theme.h"
#include <dwmapi.h>
#include <uxtheme.h>

namespace hs {

bool is_system_dark_mode() noexcept {
    DWORD val = 1;
    DWORD sz = sizeof(val);
    if (RegGetValueW(HKEY_CURRENT_USER,
                     L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                     L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &val, &sz) == ERROR_SUCCESS) {
        return val == 0;
    }
    return false;
}

int scale_dpi(int px, int dpi) noexcept {
    return MulDiv(px, dpi, 96);
}

void free_theme_palette(ThemePalette& pal) noexcept {
    if (pal.br_bg)        { DeleteObject(pal.br_bg); pal.br_bg = nullptr; }
    if (pal.br_surface)   { DeleteObject(pal.br_surface); pal.br_surface = nullptr; }
    if (pal.br_chrome)    { DeleteObject(pal.br_chrome); pal.br_chrome = nullptr; }
    if (pal.br_sel_bg)    { DeleteObject(pal.br_sel_bg); pal.br_sel_bg = nullptr; }
    if (pal.br_row_alt)   { DeleteObject(pal.br_row_alt); pal.br_row_alt = nullptr; }
    if (pal.br_mark_bg)   { DeleteObject(pal.br_mark_bg); pal.br_mark_bg = nullptr; }
    if (pal.font_ui)      { DeleteObject(pal.font_ui); pal.font_ui = nullptr; }
    if (pal.font_ui_bold) { DeleteObject(pal.font_ui_bold); pal.font_ui_bold = nullptr; }
    if (pal.font_mono)    { DeleteObject(pal.font_mono); pal.font_mono = nullptr; }
}

void init_theme_palette(ThemePalette& pal, bool dark, int dpi) noexcept {
    free_theme_palette(pal);
    pal.dark = dark;
    pal.dpi  = dpi > 0 ? dpi : 96;

    if (dark) {
        pal.bg        = RGB(28, 28, 28);
        pal.surface   = RGB(32, 32, 32);
        pal.chrome    = RGB(43, 43, 43);
        pal.border    = RGB(58, 58, 58);
        pal.fg        = RGB(243, 243, 243);
        pal.muted     = RGB(164, 164, 164);
        pal.accent    = RGB(76, 194, 255);
        pal.accent_fg = RGB(12, 25, 34);
        pal.sel_bg    = RGB(35, 68, 92);
        pal.hover_bg  = RGB(44, 44, 44);
        pal.mark_bg   = RGB(115, 92, 22);
        pal.mark_fg   = RGB(254, 240, 138);
        pal.row_alt   = RGB(31, 31, 31);
    } else {
        pal.bg        = RGB(255, 255, 255);
        pal.surface   = RGB(250, 250, 250);
        pal.chrome    = RGB(243, 243, 243);
        pal.border    = RGB(214, 214, 214);
        pal.fg        = RGB(27, 27, 27);
        pal.muted     = RGB(95, 99, 104);
        pal.accent    = RGB(0, 103, 192);
        pal.accent_fg = RGB(255, 255, 255);
        pal.sel_bg    = RGB(204, 232, 255);
        pal.hover_bg  = RGB(242, 246, 250);
        pal.mark_bg   = RGB(255, 235, 130);
        pal.mark_fg   = RGB(20, 20, 20);
        pal.row_alt   = RGB(252, 252, 252);
    }

    pal.br_bg      = CreateSolidBrush(pal.bg);
    pal.br_surface = CreateSolidBrush(pal.surface);
    pal.br_chrome  = CreateSolidBrush(pal.chrome);
    pal.br_sel_bg  = CreateSolidBrush(pal.sel_bg);
    pal.br_row_alt = CreateSolidBrush(pal.row_alt);
    pal.br_mark_bg = CreateSolidBrush(pal.mark_bg);

    const int ui_h   = -scale_dpi(13, pal.dpi);
    const int mono_h = -scale_dpi(12, pal.dpi);
    pal.font_ui = CreateFontW(ui_h, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                              DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                              CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    pal.font_ui_bold = CreateFontW(ui_h, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                                   DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                   CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    pal.font_mono = CreateFontW(mono_h, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                CLEARTYPE_QUALITY, FIXED_PITCH | FF_MODERN, L"Consolas");
}

void apply_dark_titlebar(HWND hwnd, bool dark) noexcept {
    if (!hwnd) return;
    const BOOL val = dark ? TRUE : FALSE;
    // DWMWA_USE_IMMERSIVE_DARK_MODE = 20 (Win11 / Win10 20H1+)
    constexpr DWORD kDwmDark = 20;
    DwmSetWindowAttribute(hwnd, kDwmDark, &val, sizeof(val));
}

} // namespace hs

#include "ui/batch_rename_dialog.h"
#include "core/utf8.h"

#include <commctrl.h>
#include <algorithm>
#include <regex>
#include <string>
#include <unordered_set>

namespace hs {

namespace {

constexpr wchar_t kRenameWndClass[] = L"HyperSearchBatchRenameModal";
constexpr int kIdEditFind    = 201;
constexpr int kIdEditReplace = 202;
constexpr int kIdChkRegex    = 203;
constexpr int kIdListPreview = 204;
constexpr int kIdBtnApply    = 205;
constexpr int kIdBtnCancel   = 206;

struct RenameItem {
    EntryRef    ref;
    std::string dir_utf8;
    std::string old_name;
    std::string new_name;
};

struct RenameState {
    FileDatabase*        db = nullptr;
    const ThemePalette*  theme = nullptr;
    std::vector<RenameItem> items;
    HWND hwnd = nullptr;
    HWND edit_find = nullptr;
    HWND edit_repl = nullptr;
    HWND chk_regex = nullptr;
    HWND list_preview = nullptr;
    bool done = false;
    int  renamed_count = 0;
};

std::string get_edit_utf8(HWND edit) {
    const int len = GetWindowTextLengthW(edit);
    if (len <= 0) return {};
    std::wstring w(static_cast<size_t>(len), L'\0');
    GetWindowTextW(edit, w.data(), len + 1);
    return utf16_to_utf8(w);
}

std::string replace_seq_tokens(const std::string& s, size_t index_1based) {
    std::string out = s;
    char num_buf[16];
    std::snprintf(num_buf, sizeof(num_buf), "%02zu", index_1based);
    size_t pos = 0;
    while ((pos = out.find("{n}", pos)) != std::string::npos) {
        out.replace(pos, 3, num_buf);
        pos += std::strlen(num_buf);
    }
    return out;
}

void recompute_preview(RenameState* st) {
    const std::string find_s = get_edit_utf8(st->edit_find);
    const std::string repl_s = get_edit_utf8(st->edit_repl);
    const bool use_re = (SendMessageW(st->chk_regex, BM_GETCHECK, 0, 0) == BST_CHECKED);

    std::regex re;
    bool re_ok = false;
    if (use_re && !find_s.empty()) {
        try {
            re = std::regex(find_s, std::regex_constants::ECMAScript | std::regex_constants::icase);
            re_ok = true;
        } catch (...) {
            re_ok = false;
        }
    }

    ListView_DeleteAllItems(st->list_preview);
    for (size_t i = 0; i < st->items.size(); ++i) {
        auto& it = st->items[i];
        const std::string repl_n = replace_seq_tokens(repl_s, i + 1);

        if (st->items.size() == 1 && !use_re) {
            it.new_name = repl_n.empty() ? it.old_name : repl_n;
        } else if (use_re && re_ok) {
            try {
                it.new_name = std::regex_replace(it.old_name, re, repl_n);
            } catch (...) {
                it.new_name = it.old_name;
            }
        } else if (!find_s.empty()) {
            it.new_name = it.old_name;
            const size_t p = it.new_name.find(find_s);
            if (p != std::string::npos) it.new_name.replace(p, find_s.size(), repl_n);
        } else {
            it.new_name = it.old_name;
        }

        std::wstring old_w = utf8_to_utf16(it.old_name);
        std::wstring new_w = utf8_to_utf16(it.new_name);
        LVITEMW lvi{};
        lvi.mask = LVIF_TEXT;
        lvi.iItem = static_cast<int>(i);
        lvi.pszText = old_w.data();
        ListView_InsertItem(st->list_preview, &lvi);
        ListView_SetItemText(st->list_preview, static_cast<int>(i), 1, new_w.data());
    }
}

void apply_renames(RenameState* st) {
    // Check collisions within batch
    std::unordered_set<std::string> targets_seen;
    for (const auto& it : st->items) {
        if (it.new_name.empty()) {
            MessageBoxW(st->hwnd, L"新文件名不能为空。", L"批量重命名", MB_ICONWARNING);
            return;
        }
        const std::string full_low = to_lower_ascii(it.dir_utf8 + "\\" + it.new_name);
        if (!targets_seen.insert(full_low).second) {
            MessageBoxW(st->hwnd, L"检测到重命名目标存在同名冲突，请调整规则或添加 {n} 序号。",
                        L"重命名冲突", MB_ICONWARNING);
            return;
        }
    }

    int ok_cnt = 0;
    int fail_cnt = 0;
    for (const auto& it : st->items) {
        if (it.new_name == it.old_name) continue;
        const std::wstring old_full = utf8_to_utf16(it.dir_utf8 + "\\" + it.old_name);
        const std::wstring new_full = utf8_to_utf16(it.dir_utf8 + "\\" + it.new_name);
        if (MoveFileExW(old_full.c_str(), new_full.c_str(), 0)) {
            st->db->update_entry_name(it.ref, it.new_name);
            ++ok_cnt;
        } else {
            ++fail_cnt;
        }
    }

    st->renamed_count = ok_cnt;
    if (fail_cnt > 0) {
        std::wstring msg = L"成功重命名 " + std::to_wstring(ok_cnt) + L" 项，" +
                           std::to_wstring(fail_cnt) + L" 项失败（可能被占用或无权限）。";
        MessageBoxW(st->hwnd, msg.c_str(), L"批量重命名", MB_ICONINFORMATION);
    }
    st->done = true;
    DestroyWindow(st->hwnd);
}

LRESULT CALLBACK rename_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = reinterpret_cast<RenameState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        st = static_cast<RenameState*>(cs->lpCreateParams);
        st->hwnd = hwnd;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
    }
    if (!st) return DefWindowProcW(hwnd, msg, wp, lp);

    switch (msg) {
        case WM_COMMAND: {
            const int id = LOWORD(wp);
            const int code = HIWORD(wp);
            if ((id == kIdEditFind || id == kIdEditReplace) && code == EN_CHANGE) {
                recompute_preview(st);
            } else if (id == kIdChkRegex && code == BN_CLICKED) {
                recompute_preview(st);
            } else if (id == kIdBtnApply) {
                apply_renames(st);
            } else if (id == kIdBtnCancel) {
                st->done = true;
                DestroyWindow(hwnd);
            }
            return 0;
        }
        case WM_CLOSE:
            st->done = true;
            DestroyWindow(hwnd);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace

int show_batch_rename_dialog(HWND parent, HINSTANCE hinst, const ThemePalette& theme,
                             FileDatabase& db, const std::vector<EntryRef>& targets) {
    if (targets.empty()) return 0;

    RenameState st;
    st.db = &db;
    st.theme = &theme;

    {
        std::shared_lock<std::shared_mutex> lk(db.mutex());
        st.items.reserve(targets.size());
        std::string pdir;
        for (EntryRef r : targets) {
            if (!db.is_alive(r)) continue;
            db.get_entry_parent_path(r, pdir);
            if (pdir.empty()) continue; // skip volume roots
            RenameItem ri;
            ri.ref = r;
            ri.dir_utf8 = pdir;
            ri.old_name = std::string(db.get_name(r));
            ri.new_name = ri.old_name;
            st.items.push_back(std::move(ri));
        }
    }
    if (st.items.empty()) return 0;

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = rename_wnd_proc;
    wc.hInstance = hinst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
    wc.lpszClassName = kRenameWndClass;
    RegisterClassExW(&wc);

    const int W = scale_dpi(640, theme.dpi);
    const int H = scale_dpi(440, theme.dpi);
    RECT prc{};
    GetWindowRect(parent, &prc);
    const int X = prc.left + ((prc.right - prc.left) - W) / 2;
    const int Y = prc.top + ((prc.bottom - prc.top) - H) / 2;

    const std::wstring title = (st.items.size() == 1)
        ? L"重命名 (F2)"
        : (L"批量重命名 (" + std::to_wstring(st.items.size()) + L" 项)");

    HWND dlg = CreateWindowExW(
        WS_EX_DLGMODALFRAME, kRenameWndClass, title.c_str(),
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_VISIBLE,
        X, Y, W, H, parent, nullptr, hinst, &st);
    if (!dlg) return 0;

    apply_dark_titlebar(dlg, theme.dark);

    RECT crc{};
    GetClientRect(dlg, &crc);
    const int client_w = crc.right - crc.left;
    const int client_h = crc.bottom - crc.top;
    const int pad   = scale_dpi(14, theme.dpi);
    const int gap   = scale_dpi(10, theme.dpi);
    const int cw    = client_w - pad * 2;
    const int half  = (cw - gap) / 2;
    const int lbl_h = scale_dpi(20, theme.dpi);
    const int ed_h  = scale_dpi(26, theme.dpi);
    const int chk_h = scale_dpi(22, theme.dpi);
    const int btn_h = scale_dpi(30, theme.dpi);
    const bool single = (st.items.size() == 1);

    HWND lbl1 = CreateWindowExW(0, L"STATIC", single ? L"原文件名:" : L"查找模式 (支持正则):",
                                WS_CHILD | WS_VISIBLE, pad, pad, half, lbl_h, dlg, nullptr, hinst, nullptr);
    HWND lbl2 = CreateWindowExW(0, L"STATIC", single ? L"新文件名:" : L"替换为 ($1/$2 及 {n} 序号):",
                                WS_CHILD | WS_VISIBLE, pad + half + gap, pad, half, lbl_h, dlg, nullptr, hinst, nullptr);

    const int ed_y = pad + lbl_h + scale_dpi(4, theme.dpi);
    st.edit_find = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT",
                                   single ? utf8_to_utf16(st.items[0].old_name).c_str() : L"^(.*)\\.([^.]+)$",
                                   WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL | (single ? ES_READONLY : 0),
                                   pad, ed_y, half, ed_h, dlg,
                                   reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdEditFind)), hinst, nullptr);

    st.edit_repl = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT",
                                   single ? utf8_to_utf16(st.items[0].old_name).c_str() : L"$1_v2_{n}.$2",
                                   WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL | WS_TABSTOP,
                                   pad + half + gap, ed_y, half, ed_h, dlg,
                                   reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdEditReplace)), hinst, nullptr);

    const int chk_y = ed_y + ed_h + scale_dpi(6, theme.dpi);
    st.chk_regex = CreateWindowExW(0, L"BUTTON", L"使用正则表达式",
                                   WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                                   pad, chk_y, scale_dpi(180, theme.dpi), chk_h, dlg,
                                   reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdChkRegex)), hinst, nullptr);
    SendMessageW(st.chk_regex, BM_SETCHECK, single ? BST_UNCHECKED : BST_CHECKED, 0);

    const int btn_y = client_h - pad - btn_h;
    const int lv_y  = chk_y + chk_h + scale_dpi(6, theme.dpi);
    const int lv_h  = std::max(scale_dpi(100, theme.dpi), btn_y - gap - lv_y);
    st.list_preview = CreateWindowExW(WS_EX_CLIENTEDGE, WC_LISTVIEWW, L"",
                                      WS_CHILD | WS_VISIBLE | LVS_REPORT | LVS_SINGLESEL,
                                      pad, lv_y, cw, lv_h, dlg,
                                      reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdListPreview)), hinst, nullptr);
    ListView_SetExtendedListViewStyle(st.list_preview, LVS_EX_FULLROWSELECT | LVS_EX_GRIDLINES | LVS_EX_DOUBLEBUFFER);

    LVCOLUMNW col{};
    col.mask = LVCF_TEXT | LVCF_WIDTH;
    col.cx = cw / 2 - scale_dpi(12, theme.dpi);
    col.pszText = const_cast<LPWSTR>(L"原文件名");
    ListView_InsertColumn(st.list_preview, 0, &col);
    col.pszText = const_cast<LPWSTR>(L"新文件名预览");
    ListView_InsertColumn(st.list_preview, 1, &col);

    const int w_ok     = scale_dpi(110, theme.dpi);
    const int w_cancel = scale_dpi(88, theme.dpi);
    HWND btn_ok = CreateWindowExW(0, L"BUTTON", L"应用重命名",
                                  WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON | WS_TABSTOP,
                                  client_w - pad - w_cancel - gap - w_ok, btn_y, w_ok, btn_h, dlg,
                                  reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdBtnApply)), hinst, nullptr);
    HWND btn_cancel = CreateWindowExW(0, L"BUTTON", L"取消",
                                      WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON | WS_TABSTOP,
                                      client_w - pad - w_cancel, btn_y, w_cancel, btn_h, dlg,
                                      reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdBtnCancel)), hinst, nullptr);

    for (HWND c : { lbl1, lbl2, st.edit_find, st.edit_repl, st.chk_regex, st.list_preview, btn_ok, btn_cancel }) {
        SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(theme.font_ui), TRUE);
    }

    recompute_preview(&st);
    SetFocus(st.edit_repl);
    SendMessageW(st.edit_repl, EM_SETSEL, 0, -1);

    EnableWindow(parent, FALSE);
    MSG msg{};
    while (!st.done && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == WM_KEYDOWN && msg.wParam == VK_ESCAPE) {
            st.done = true;
            DestroyWindow(dlg);
            break;
        }
        if (msg.message == WM_KEYDOWN && msg.wParam == VK_RETURN) {
            apply_renames(&st);
            continue;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    EnableWindow(parent, TRUE);
    SetForegroundWindow(parent);

    return st.renamed_count;
}

} // namespace hs

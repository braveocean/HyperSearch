#include "ui/shell_integration.h"

#include <commctrl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <ole2.h>
#include <wincodec.h>
#include <cstring>
#include <cwchar>

namespace hs::shell {

namespace {

constexpr UINT kShellCmdFirst         = 1;
constexpr UINT kShellCmdLast          = 0x7000;
constexpr UINT kCustomCmdBase         = 0x7100;
constexpr UINT kCustomCmdOpenItem     = 0x7100;
constexpr UINT kCustomCmdOpenFolder   = 0x7101;
constexpr UINT kCustomCmdCopyFullPath = 0x7102;
constexpr UINT kCustomCmdProperties   = 0x7103;

struct ContextMenuHook {
    IContextMenu2* cm2 = nullptr;
    IContextMenu3* cm3 = nullptr;
    HMENU          root_menu = nullptr;
};

LRESULT CALLBACK context_menu_subclass_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp,
                                            UINT_PTR, DWORD_PTR ref_data) {
    auto* ctx = reinterpret_cast<ContextMenuHook*>(ref_data);
    if (ctx) {
        if (msg == WM_MEASUREITEM) {
            auto* mis = reinterpret_cast<MEASUREITEMSTRUCT*>(lp);
            if (mis && mis->CtlType == ODT_MENU && mis->itemID >= kCustomCmdBase) {
                return DefSubclassProc(hwnd, msg, wp, lp);
            }
        } else if (msg == WM_DRAWITEM) {
            auto* dis = reinterpret_cast<DRAWITEMSTRUCT*>(lp);
            if (dis && dis->CtlType == ODT_MENU && dis->itemID >= kCustomCmdBase) {
                return DefSubclassProc(hwnd, msg, wp, lp);
            }
        } else if (msg == WM_INITMENUPOPUP) {
            if (reinterpret_cast<HMENU>(wp) == ctx->root_menu) {
                return DefSubclassProc(hwnd, msg, wp, lp);
            }
        }

        if (ctx->cm3) {
            if (msg == WM_MENUCHAR) {
                LRESULT res = 0;
                if (SUCCEEDED(ctx->cm3->HandleMenuMsg2(msg, wp, lp, &res))) {
                    return res;
                }
            } else if (msg == WM_INITMENUPOPUP || msg == WM_DRAWITEM || msg == WM_MEASUREITEM) {
                LRESULT res = 0;
                if (SUCCEEDED(ctx->cm3->HandleMenuMsg2(msg, wp, lp, &res))) {
                    return (msg == WM_INITMENUPOPUP) ? 0 : res;
                }
            }
        } else if (ctx->cm2) {
            if (msg == WM_INITMENUPOPUP || msg == WM_DRAWITEM || msg == WM_MEASUREITEM) {
                if (SUCCEEDED(ctx->cm2->HandleMenuMsg(msg, wp, lp))) {
                    return (msg == WM_INITMENUPOPUP) ? 0 : TRUE;
                }
            }
        }
    }
    return DefSubclassProc(hwnd, msg, wp, lp);
}

// Converts an HICON into a 32-bit premultiplied BGRA DIB HBITMAP suitable for Win32 MIIM_BITMAP
// (renders with exact alpha transparency in both Windows 10/11 Light and Dark modes).
HBITMAP create_menu_bitmap_from_stock_icon(HWND hwnd, SHSTOCKICONID siid) {
    SHSTOCKICONINFO sii{};
    sii.cbSize = sizeof(sii);
    if (FAILED(SHGetStockIconInfo(siid, SHGSI_ICON | SHGSI_SMALLICON, &sii)) || !sii.hIcon) {
        return nullptr;
    }

    HBITMAP hbmp = nullptr;
    IWICImagingFactory* factory = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                   IID_PPV_ARGS(&factory))) && factory) {
        IWICBitmap* wic_icon = nullptr;
        if (SUCCEEDED(factory->CreateBitmapFromHICON(sii.hIcon, &wic_icon)) && wic_icon) {
            IWICFormatConverter* conv = nullptr;
            if (SUCCEEDED(factory->CreateFormatConverter(&conv)) && conv) {
                if (SUCCEEDED(conv->Initialize(wic_icon, GUID_WICPixelFormat32bppPBGRA,
                                               WICBitmapDitherTypeNone, nullptr, 0.0,
                                               WICBitmapPaletteTypeCustom))) {
                    UINT w = 0, h = 0;
                    conv->GetSize(&w, &h);
                    const UINT dpi = hwnd ? GetDpiForWindow(hwnd) : GetDpiForSystem();
                    const UINT target_w = static_cast<UINT>(GetSystemMetricsForDpi(SM_CXSMICON, dpi ? dpi : 96u));
                    const UINT target_h = static_cast<UINT>(GetSystemMetricsForDpi(SM_CYSMICON, dpi ? dpi : 96u));
                    IWICBitmapSource* src = conv;
                    IWICBitmapScaler* scaler = nullptr;
                    if (target_w > 0 && target_h > 0 && (w != target_w || h != target_h)) {
                        if (SUCCEEDED(factory->CreateBitmapScaler(&scaler)) && scaler &&
                            SUCCEEDED(scaler->Initialize(conv, target_w, target_h,
                                                         WICBitmapInterpolationModeFant))) {
                            src = scaler;
                            w = target_w;
                            h = target_h;
                        }
                    }

                    if (w > 0 && h > 0) {
                        BITMAPINFO bi{};
                        bi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
                        bi.bmiHeader.biWidth       = static_cast<LONG>(w);
                        bi.bmiHeader.biHeight      = -static_cast<LONG>(h); // top-down DIB
                        bi.bmiHeader.biPlanes      = 1;
                        bi.bmiHeader.biBitCount    = 32;
                        bi.bmiHeader.biCompression = BI_RGB;
                        void* bits = nullptr;
                        hbmp = CreateDIBSection(nullptr, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
                        if (hbmp && bits) {
                            const UINT stride = w * 4;
                            if (FAILED(src->CopyPixels(nullptr, stride, stride * h,
                                                       static_cast<BYTE*>(bits)))) {
                                DeleteObject(hbmp);
                                hbmp = nullptr;
                            }
                        }
                    }
                    if (scaler) scaler->Release();
                }
                conv->Release();
            }
            wic_icon->Release();
        }
        factory->Release();
    }

    DestroyIcon(sii.hIcon);
    return hbmp;
}

std::wstring parent_dir_of(const std::wstring& full_path) {
    size_t len = full_path.size();
    while (len > 0 && (full_path[len - 1] == L'\\' || full_path[len - 1] == L'/')) {
        if (len == 3 && full_path[1] == L':') return {}; // drive root has no filesystem parent
        --len;
    }
    if (len == 0) return {};
    const size_t slash = full_path.find_last_of(L"\\/", len - 1);
    if (slash == std::wstring::npos) return {};
    if (slash == 2 && full_path[1] == L':') return full_path.substr(0, 3); // "C:\"
    return full_path.substr(0, slash);
}

void open_parent_dir_fallback(const std::wstring& full_path) {
    std::wstring dir = parent_dir_of(full_path);
    if (dir.empty() && full_path.size() == 3 && full_path[1] == L':') {
        dir = full_path;
    }
    if (!dir.empty()) {
        ShellExecuteW(nullptr, L"explore", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
}

class SimpleDropSource : public IDropSource {
public:
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG r = --ref_;
        if (r == 0) delete this;
        return r;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (riid == IID_IUnknown || riid == IID_IDropSource) {
            *ppv = static_cast<IDropSource*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE QueryContinueDrag(BOOL fEscapePressed, DWORD grfKeyState) override {
        if (fEscapePressed) return DRAGDROP_S_CANCEL;
        if ((grfKeyState & (MK_LBUTTON | MK_RBUTTON)) == 0) return DRAGDROP_S_DROP;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GiveFeedback(DWORD) override {
        return DRAGDROP_S_USEDEFAULTCURSORS;
    }
private:
    ULONG ref_ = 1;
};

bool run_sh_delete(HWND hwnd, const std::vector<std::wstring>& paths, FILEOP_FLAGS flags) {
    if (paths.empty()) return false;
    std::wstring multi;
    for (const auto& p : paths) {
        if (p.empty()) continue;
        multi.append(p);
        multi.push_back(L'\0');
    }
    if (multi.empty()) return false;
    multi.push_back(L'\0');

    SHFILEOPSTRUCTW op{};
    op.hwnd = hwnd;
    op.wFunc = FO_DELETE;
    op.pFrom = multi.c_str();
    op.fFlags = flags;
    return SHFileOperationW(&op) == 0 && !op.fAnyOperationsAborted;
}

} // namespace

void open_item(HWND hwnd, const std::wstring& full_path) {
    ShellExecuteW(hwnd, L"open", full_path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

void open_containing_folder(const std::wstring& full_path) {
    if (full_path.empty()) return;
    PIDLIST_ABSOLUTE pidl = ILCreateFromPathW(full_path.c_str());
    if (pidl) {
        const HRESULT hr = SHOpenFolderAndSelectItems(pidl, 0, nullptr, 0);
        ILFree(pidl);
        if (SUCCEEDED(hr)) return;
    }
    open_parent_dir_fallback(full_path);
}

void open_containing_folders(const std::vector<std::wstring>& full_paths) {
    if (full_paths.empty()) return;
    if (full_paths.size() == 1) {
        open_containing_folder(full_paths[0]);
        return;
    }

    // Collect all selected items sharing the same parent folder as full_paths[0]
    // so Explorer opens that folder with every selected sibling highlighted at once.
    const std::wstring target_parent = parent_dir_of(full_paths[0]);
    if (target_parent.empty()) {
        open_containing_folder(full_paths[0]);
        return;
    }

    PIDLIST_ABSOLUTE parent_pidl = ILCreateFromPathW(target_parent.c_str());
    if (!parent_pidl) {
        open_containing_folder(full_paths[0]);
        return;
    }

    std::vector<PIDLIST_ABSOLUTE> owned_pidls;
    std::vector<PCUITEMID_CHILD>  child_pidls;
    owned_pidls.reserve(full_paths.size());
    child_pidls.reserve(full_paths.size());

    for (const auto& p : full_paths) {
        const std::wstring par = parent_dir_of(p);
        if (_wcsicmp(par.c_str(), target_parent.c_str()) != 0) continue;
        PIDLIST_ABSOLUTE item_pidl = ILCreateFromPathW(p.c_str());
        if (item_pidl) {
            PCUITEMID_CHILD last = ILFindLastID(item_pidl);
            if (last) {
                owned_pidls.push_back(item_pidl);
                child_pidls.push_back(last);
            } else {
                ILFree(item_pidl);
            }
        }
    }

    HRESULT hr = E_FAIL;
    if (!child_pidls.empty()) {
        hr = SHOpenFolderAndSelectItems(
            parent_pidl,
            static_cast<UINT>(child_pidls.size()),
            child_pidls.data(),
            0);
    }

    for (auto* id : owned_pidls) ILFree(id);
    ILFree(parent_pidl);

    if (FAILED(hr)) {
        open_containing_folder(full_paths[0]);
    }
}

void show_properties(HWND hwnd, const std::wstring& full_path) {
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.hwnd = hwnd;
    sei.lpVerb = L"properties";
    sei.lpFile = full_path.c_str();
    sei.nShow = SW_SHOW;
    sei.fMask = SEE_MASK_INVOKEIDLIST;
    ShellExecuteExW(&sei);
}

void copy_text_to_clipboard(HWND hwnd, const std::wstring& text) {
    if (!OpenClipboard(hwnd)) return;
    EmptyClipboard();
    const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (hMem) {
        void* p = GlobalLock(hMem);
        if (p) {
            std::memcpy(p, text.c_str(), bytes);
            GlobalUnlock(hMem);
            SetClipboardData(CF_UNICODETEXT, hMem);
        } else {
            GlobalFree(hMem);
        }
    }
    CloseClipboard();
}

void copy_files_to_clipboard(HWND hwnd, const std::vector<std::wstring>& paths, bool cut) {
    if (paths.empty() || !OpenClipboard(hwnd)) return;
    EmptyClipboard();

    size_t chars = 1; // double null
    for (const auto& p : paths) chars += p.size() + 1;

    const size_t total_bytes = sizeof(DROPFILES) + chars * sizeof(wchar_t);
    HGLOBAL hDrop = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, total_bytes);
    if (hDrop) {
        auto* df = static_cast<DROPFILES*>(GlobalLock(hDrop));
        if (df) {
            df->pFiles = sizeof(DROPFILES);
            df->fWide = TRUE;
            auto* dst = reinterpret_cast<wchar_t*>(reinterpret_cast<BYTE*>(df) + sizeof(DROPFILES));
            for (const auto& p : paths) {
                std::memcpy(dst, p.c_str(), (p.size() + 1) * sizeof(wchar_t));
                dst += p.size() + 1;
            }
            *dst = L'\0';
            GlobalUnlock(hDrop);
            SetClipboardData(CF_HDROP, hDrop);
        } else {
            GlobalFree(hDrop);
        }
    }

    const UINT fmt_eff = RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT);
    HGLOBAL hEff = GlobalAlloc(GMEM_MOVEABLE, sizeof(DWORD));
    if (hEff) {
        auto* peff = static_cast<DWORD*>(GlobalLock(hEff));
        if (peff) {
            *peff = cut ? DROPEFFECT_MOVE : DROPEFFECT_COPY;
            GlobalUnlock(hEff);
            SetClipboardData(fmt_eff, hEff);
        } else {
            GlobalFree(hEff);
        }
    }
    CloseClipboard();
}

bool recycle_files(HWND hwnd, const std::vector<std::wstring>& paths) {
    return run_sh_delete(hwnd, paths, FOF_ALLOWUNDO);
}

bool permanent_delete_files(HWND hwnd, const std::vector<std::wstring>& paths) {
    return run_sh_delete(hwnd, paths, FOF_NOCONFIRMATION);
}

bool empty_recycle_bin(HWND hwnd, wchar_t drive_letter) {
    const bool valid_drive = (drive_letter >= L'A' && drive_letter <= L'Z') ||
                             (drive_letter >= L'a' && drive_letter <= L'z');
    if (!valid_drive) return false;
    wchar_t root[4] = { drive_letter, L':', L'\\', L'\0' };
    const HRESULT hr = SHEmptyRecycleBinW(hwnd, root, SHERB_NOCONFIRMATION | SHERB_NOSOUND);
    return SUCCEEDED(hr) || hr == E_UNEXPECTED;
}

bool path_exists_on_disk(const std::wstring& full_path) noexcept {
    if (full_path.empty()) return false;

    const wchar_t* query = full_path.c_str();
    std::wstring extended;
    const bool already_prefixed =
        (full_path.rfind(L"\\\\?\\", 0) == 0) || (full_path.rfind(L"\\\\.\\", 0) == 0);
    if (!already_prefixed && full_path.size() > 240) {
        extended = full_path;
        for (wchar_t& ch : extended) {
            if (ch == L'/') ch = L'\\';
        }
        if (extended.rfind(L"\\\\", 0) == 0) {
            extended = L"\\\\?\\UNC\\" + extended.substr(2);
        } else {
            extended = L"\\\\?\\" + extended;
        }
        query = extended.c_str();
    }

    const DWORD attrs = GetFileAttributesW(query);
    if (attrs != INVALID_FILE_ATTRIBUTES) {
        return true;
    }
    const DWORD err = GetLastError();
    return err == ERROR_SHARING_VIOLATION || err == ERROR_ACCESS_DENIED || err == ERROR_LOCK_VIOLATION;
}

bool pick_folder_dialog(HWND owner, std::wstring& out_folder) {
    out_folder.clear();
    const HRESULT hr_com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    const bool need_uninit = (hr_com == S_OK || hr_com == S_FALSE);

    bool picked = false;
    IFileOpenDialog* pfd = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                                   IID_PPV_ARGS(&pfd))) && pfd) {
        DWORD opts = 0;
        if (SUCCEEDED(pfd->GetOptions(&opts))) {
            pfd->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
        }
        pfd->SetTitle(L"选择要分析磁盘占用的文件夹");
        if (SUCCEEDED(pfd->Show(owner))) {
            IShellItem* psi = nullptr;
            if (SUCCEEDED(pfd->GetResult(&psi)) && psi) {
                PWSTR psz = nullptr;
                if (SUCCEEDED(psi->GetDisplayName(SIGDN_FILESYSPATH, &psz)) && psz) {
                    out_folder.assign(psz);
                    CoTaskMemFree(psz);
                    picked = !out_folder.empty();
                }
                psi->Release();
            }
        }
        pfd->Release();
    }

    if (need_uninit) {
        CoUninitialize();
    }
    return picked;
}

void show_context_menu(HWND hwnd, POINT screen_pt, const std::vector<std::wstring>& full_paths) {
    if (full_paths.empty()) return;

    HMENU hMenu = CreatePopupMenu();
    if (!hMenu) return;

    PIDLIST_ABSOLUTE pidl = ILCreateFromPathW(full_paths[0].c_str());
    IShellFolder* parent_folder = nullptr;
    PCUITEMID_CHILD child_pidl = nullptr;
    IContextMenu* cm = nullptr;
    IContextMenu2* cm2 = nullptr;
    IContextMenu3* cm3 = nullptr;

    if (pidl) {
        if (SUCCEEDED(SHBindToParent(pidl, IID_PPV_ARGS(&parent_folder), &child_pidl)) && parent_folder) {
            if (SUCCEEDED(parent_folder->GetUIObjectOf(hwnd, 1, &child_pidl, IID_IContextMenu,
                                                       nullptr, reinterpret_cast<void**>(&cm))) && cm) {
                cm->QueryContextMenu(hMenu, 0, kShellCmdFirst, kShellCmdLast, CMF_NORMAL | CMF_EXPLORE);
                cm->QueryInterface(IID_PPV_ARGS(&cm3));
                if (!cm3) cm->QueryInterface(IID_PPV_ARGS(&cm2));
            }
        }
    }

    HBITMAP hbmp_folder = create_menu_bitmap_from_stock_icon(hwnd, SIID_FOLDEROPEN);

    const bool has_shell_menu = (cm != nullptr && GetMenuItemCount(hMenu) > 0);
    UINT insert_pos = 0;
    if (has_shell_menu) {
        // Place right below the bold default action (e.g. "打开(O)"), matching Everything's menu layout.
        const UINT def_pos = GetMenuDefaultItem(hMenu, TRUE, GMDI_USEDISABLED);
        insert_pos = (def_pos == 0) ? 1u : 0u;
    } else {
        // Fallback menu when Shell IContextMenu is unavailable (e.g. >MAX_PATH or inaccessible target).
        MENUITEMINFOW open_mi{};
        open_mi.cbSize     = sizeof(open_mi);
        open_mi.fMask      = MIIM_ID | MIIM_STRING | MIIM_STATE;
        open_mi.wID        = kCustomCmdOpenItem;
        open_mi.fState     = MFS_DEFAULT;
        open_mi.dwTypeData = const_cast<wchar_t*>(L"打开(&O)");
        InsertMenuItemW(hMenu, insert_pos++, TRUE, &open_mi);
    }

    // Custom HyperSearch item: "打开文件所在文件夹"
    {
        MENUITEMINFOW mi{};
        mi.cbSize     = sizeof(mi);
        mi.fMask      = MIIM_ID | MIIM_STRING | (hbmp_folder ? MIIM_BITMAP : 0u);
        mi.wID        = kCustomCmdOpenFolder;
        mi.dwTypeData = const_cast<wchar_t*>(L"打开文件所在文件夹(&P)\tCtrl+Enter");
        mi.hbmpItem   = hbmp_folder;
        InsertMenuItemW(hMenu, insert_pos++, TRUE, &mi);
    }

    // Custom HyperSearch item: "复制完整路径"
    {
        MENUITEMINFOW mi{};
        mi.cbSize     = sizeof(mi);
        mi.fMask      = MIIM_ID | MIIM_STRING;
        mi.wID        = kCustomCmdCopyFullPath;
        mi.dwTypeData = const_cast<wchar_t*>(L"复制完整路径\tCtrl+Shift+C");
        InsertMenuItemW(hMenu, insert_pos++, TRUE, &mi);
    }

    if (has_shell_menu) {
        // Add a clean separator before the remaining Shell extension entries (unless one already sits there).
        const int count = GetMenuItemCount(hMenu);
        if (static_cast<int>(insert_pos) < count) {
            MENUITEMINFOW next_mi{};
            next_mi.cbSize = sizeof(next_mi);
            next_mi.fMask  = MIIM_FTYPE;
            if (!GetMenuItemInfoW(hMenu, insert_pos, TRUE, &next_mi) ||
                (next_mi.fType & MFT_SEPARATOR) == 0) {
                InsertMenuW(hMenu, insert_pos, MF_BYPOSITION | MF_SEPARATOR, 0, nullptr);
            }
        }
    } else {
        InsertMenuW(hMenu, insert_pos++, MF_BYPOSITION | MF_SEPARATOR, 0, nullptr);
        MENUITEMINFOW prop_mi{};
        prop_mi.cbSize     = sizeof(prop_mi);
        prop_mi.fMask      = MIIM_ID | MIIM_STRING;
        prop_mi.wID        = kCustomCmdProperties;
        prop_mi.dwTypeData = const_cast<wchar_t*>(L"属性(&R)");
        InsertMenuItemW(hMenu, insert_pos++, TRUE, &prop_mi);
    }

    ContextMenuHook hook{ cm2, cm3, hMenu };
    constexpr UINT_PTR kContextMenuSubclassId = 0x4853434Du;
    bool subclassed = false;
    if (cm2 || cm3) {
        subclassed = SetWindowSubclass(hwnd, context_menu_subclass_proc,
                                       kContextMenuSubclassId,
                                       reinterpret_cast<DWORD_PTR>(&hook)) != FALSE;
    }

    const UINT cmd = TrackPopupMenuEx(
        hMenu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_LEFTALIGN,
        screen_pt.x, screen_pt.y, hwnd, nullptr);

    if (subclassed) {
        RemoveWindowSubclass(hwnd, context_menu_subclass_proc, kContextMenuSubclassId);
    }

    if (cmd == kCustomCmdOpenFolder) {
        open_containing_folders(full_paths);
    } else if (cmd == kCustomCmdCopyFullPath) {
        std::wstring joined;
        for (size_t i = 0; i < full_paths.size(); ++i) {
            if (i > 0) joined += L"\r\n";
            joined += full_paths[i];
        }
        copy_text_to_clipboard(hwnd, joined);
    } else if (cmd == kCustomCmdOpenItem) {
        open_item(hwnd, full_paths[0]);
    } else if (cmd == kCustomCmdProperties) {
        show_properties(hwnd, full_paths[0]);
    } else if (cm && cmd >= kShellCmdFirst && cmd <= kShellCmdLast) {
        CMINVOKECOMMANDINFOEX cmi{};
        cmi.cbSize   = sizeof(cmi);
        cmi.fMask    = CMIC_MASK_UNICODE | CMIC_MASK_PTINVOKE;
        cmi.hwnd     = hwnd;
        cmi.lpVerb   = MAKEINTRESOURCEA(cmd - kShellCmdFirst);
        cmi.lpVerbW  = MAKEINTRESOURCEW(cmd - kShellCmdFirst);
        cmi.nShow    = SW_SHOWNORMAL;
        cmi.ptInvoke = screen_pt;
        cm->InvokeCommand(reinterpret_cast<LPCMINVOKECOMMANDINFO>(&cmi));
    }

    DestroyMenu(hMenu);
    if (hbmp_folder) DeleteObject(hbmp_folder);
    if (cm3) cm3->Release();
    if (cm2) cm2->Release();
    if (cm) cm->Release();
    if (parent_folder) parent_folder->Release();
    if (pidl) ILFree(pidl);
}

void start_drag_drop(const std::vector<std::wstring>& full_paths) {
    if (full_paths.empty()) return;

    // Build IDataObject from IShellItemArray (supports multi-folder selections seamlessly!)
    std::vector<PIDLIST_ABSOLUTE> owned_pidls;
    std::vector<PCIDLIST_ABSOLUTE> const_pidls;
    owned_pidls.reserve(full_paths.size());
    const_pidls.reserve(full_paths.size());
    for (const auto& p : full_paths) {
        PIDLIST_ABSOLUTE id = ILCreateFromPathW(p.c_str());
        if (id) {
            owned_pidls.push_back(id);
            const_pidls.push_back(id);
        }
    }
    if (const_pidls.empty()) return;

    IShellItemArray* sia = nullptr;
    HRESULT hr = SHCreateShellItemArrayFromIDLists(
        static_cast<UINT>(const_pidls.size()),
        const_pidls.data(),
        &sia);

    if (SUCCEEDED(hr) && sia) {
        IDataObject* data_obj = nullptr;
        hr = sia->BindToHandler(nullptr, BHID_DataObject, IID_PPV_ARGS(&data_obj));
        if (SUCCEEDED(hr) && data_obj) {
            auto* drop_src = new SimpleDropSource();
            DWORD effect = 0;
            DoDragDrop(data_obj, drop_src, DROPEFFECT_COPY | DROPEFFECT_MOVE | DROPEFFECT_LINK, &effect);
            drop_src->Release();
            data_obj->Release();
        }
        sia->Release();
    }

    for (auto* id : owned_pidls) ILFree(id);
}

} // namespace hs::shell

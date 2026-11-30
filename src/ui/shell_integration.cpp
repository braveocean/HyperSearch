#include "ui/shell_integration.h"

#include <shellapi.h>
#include <shlobj.h>
#include <ole2.h>
#include <cstring>

namespace hs::shell {

namespace {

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

} // namespace

void open_item(HWND hwnd, const std::wstring& full_path) {
    ShellExecuteW(hwnd, L"open", full_path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

void open_containing_folder(const std::wstring& full_path) {
    PIDLIST_ABSOLUTE pidl = ILCreateFromPathW(full_path.c_str());
    if (pidl) {
        SHOpenFolderAndSelectItems(pidl, 0, nullptr, 0);
        ILFree(pidl);
    } else {
        const size_t slash = full_path.rfind(L'\\');
        if (slash != std::wstring::npos) {
            const std::wstring dir = full_path.substr(0, slash);
            ShellExecuteW(nullptr, L"explore", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }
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
    if (paths.empty()) return false;
    std::wstring multi;
    for (const auto& p : paths) {
        multi.append(p);
        multi.push_back(L'\0');
    }
    multi.push_back(L'\0');

    SHFILEOPSTRUCTW op{};
    op.hwnd = hwnd;
    op.wFunc = FO_DELETE;
    op.pFrom = multi.c_str();
    op.fFlags = FOF_ALLOWUNDO;
    return SHFileOperationW(&op) == 0 && !op.fAnyOperationsAborted;
}

void show_context_menu(HWND hwnd, POINT screen_pt, const std::vector<std::wstring>& full_paths) {
    if (full_paths.empty()) return;

    // Bind parent folder for first item (or desktop multi-item shell menu)
    PIDLIST_ABSOLUTE pidl = ILCreateFromPathW(full_paths[0].c_str());
    if (!pidl) return;

    IShellFolder* parent_folder = nullptr;
    PCUITEMID_CHILD child_pidl = nullptr;
    HRESULT hr = SHBindToParent(pidl, IID_PPV_ARGS(&parent_folder), &child_pidl);
    if (FAILED(hr) || !parent_folder) {
        ILFree(pidl);
        return;
    }

    IContextMenu* cm = nullptr;
    hr = parent_folder->GetUIObjectOf(hwnd, 1, &child_pidl, IID_IContextMenu, nullptr,
                                      reinterpret_cast<void**>(&cm));
    if (SUCCEEDED(hr) && cm) {
        HMENU hMenu = CreatePopupMenu();
        if (hMenu) {
            cm->QueryContextMenu(hMenu, 0, 1, 0x7FFF, CMF_NORMAL | CMF_EXPLORE);
            const UINT cmd = TrackPopupMenuEx(
                hMenu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_LEFTALIGN,
                screen_pt.x, screen_pt.y, hwnd, nullptr);
            if (cmd > 0) {
                CMINVOKECOMMANDINFOEX cmi{};
                cmi.cbSize = sizeof(cmi);
                cmi.fMask = CMIC_MASK_UNICODE | CMIC_MASK_PTINVOKE;
                cmi.hwnd = hwnd;
                cmi.lpVerb = MAKEINTRESOURCEA(cmd - 1);
                cmi.lpVerbW = MAKEINTRESOURCEW(cmd - 1);
                cmi.nShow = SW_SHOWNORMAL;
                cmi.ptInvoke = screen_pt;
                cm->InvokeCommand(reinterpret_cast<LPCMINVOKECOMMANDINFO>(&cmi));
            }
            DestroyMenu(hMenu);
        }
        cm->Release();
    }

    parent_folder->Release();
    ILFree(pidl);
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

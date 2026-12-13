#include "Blink/FileOps/ShellSelectBridge.h"
#include "Blink/Core/FileBrowser.h"

#include <exdisp.h>
#include <knownfolders.h>
#include <oleauto.h>
#include <servprov.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <shobjidl.h>
#include <wrl/client.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace blink::ops {

namespace {

using Microsoft::WRL::ComPtr;

constexpr GUID kClsidShellWindows = {
    0x9ba05972, 0xf6a8, 0x11cf, {0xa4, 0x42, 0x00, 0xa0, 0xc9, 0x0a, 0x8f, 0x39}
};
constexpr GUID kSidTopLevelBrowser = {
    0x4c96be40, 0x915c, 0x11cf, {0x99, 0xd3, 0x00, 0xaa, 0x00, 0x4a, 0xe8, 0x37}
};

constexpr UINT kSvsiSelectMask = 0x0003u;      // SVSI_SELECT (0x1) | SVSI_EDIT (0x3)
constexpr UINT kSvsiDeselectOthers = 0x0004u;  // SVSI_DESELECTOTHERS
constexpr UINT kMsgBridgeSync = WM_APP + 0x51;
constexpr UINT kMsgBridgeQuit = WM_APP + 0x52;

struct SharedBridgeState {
    std::mutex mu;
    bool alive = true;
    HWND hwnd = nullptr;
    std::wstring current_dir;
    std::vector<PIDLIST_ABSOLUTE> alias_pidls;
    ShellSelectBridge::SelectItemsCallback on_select;
    std::vector<std::wstring> accumulated_select;
    ULONGLONG last_select_tick_ms = 0;

    void ClearAliasPidlsLocked() {
        for (auto* p : alias_pidls) {
            if (p) CoTaskMemFree(p);
        }
        alias_pidls.clear();
    }

    ~SharedBridgeState() {
        ClearAliasPidlsLocked();
    }
};

bool InitVariantFromPidlBytes(PCIDLIST_ABSOLUTE pidl, VARIANT* pvar) {
    if (!pvar) return false;
    VariantInit(pvar);
    if (!pidl) return false;
    const UINT cb = ILGetSize(pidl);
    if (cb == 0) return false;
    SAFEARRAY* psa = SafeArrayCreateVector(VT_UI1, 0, cb);
    if (!psa) return false;
    void* dst = nullptr;
    if (FAILED(SafeArrayAccessData(psa, &dst)) || !dst) {
        SafeArrayDestroy(psa);
        return false;
    }
    std::memcpy(dst, pidl, cb);
    SafeArrayUnaccessData(psa);
    pvar->vt = VT_ARRAY | VT_UI1;
    pvar->parray = psa;
    return true;
}

std::wstring TryResolveChildWithParentPidl(PCIDLIST_ABSOLUTE parent_pidl,
                                           const std::wstring& folder_dir,
                                           PCUITEMID_CHILD child_pidl) {
    if (!parent_pidl || !child_pidl) return {};
    if (PIDLIST_ABSOLUTE full = ILCombine(parent_pidl, child_pidl)) {
        PWSTR psz = nullptr;
        std::wstring out;
        if (SUCCEEDED(SHGetNameFromIDList(full, SIGDN_FILESYSPATH, &psz)) && psz) {
            out = psz;
            CoTaskMemFree(psz);
        }
        CoTaskMemFree(full);
        if (!out.empty()) return out;
    }
    ComPtr<IShellFolder> sf;
    if (SUCCEEDED(SHBindToObject(nullptr, parent_pidl, nullptr, IID_PPV_ARGS(&sf))) && sf) {
        STRRET sr{};
        if (SUCCEEDED(sf->GetDisplayNameOf(child_pidl, SHGDN_FORPARSING, &sr))) {
            PWSTR name_w = nullptr;
            if (SUCCEEDED(StrRetToStrW(&sr, child_pidl, &name_w)) && name_w) {
                std::wstring parsed = name_w;
                CoTaskMemFree(name_w);
                if (!parsed.empty() &&
                    (parsed.find(L':') != std::wstring::npos || parsed.starts_with(L"\\\\"))) {
                    return parsed;
                }
            }
        }
        STRRET sr_rel{};
        if (SUCCEEDED(sf->GetDisplayNameOf(child_pidl, SHGDN_INFOLDER | SHGDN_FORPARSING, &sr_rel))) {
            PWSTR name_w = nullptr;
            if (SUCCEEDED(StrRetToStrW(&sr_rel, child_pidl, &name_w)) && name_w) {
                std::wstring leaf = name_w;
                CoTaskMemFree(name_w);
                if (!leaf.empty()) {
                    return (leaf.find(L':') != std::wstring::npos || leaf.starts_with(L"\\\\"))
                        ? leaf
                        : core::JoinPath(folder_dir, leaf);
                }
            }
        }
    }
    return {};
}

std::wstring ResolveChildPidlToFullPath(PCIDLIST_ABSOLUTE slot_pidl,
                                        const std::vector<PIDLIST_ABSOLUTE>& fallback_pidls,
                                        const std::wstring& folder_dir,
                                        PCUITEMID_CHILD child_pidl) {
    if (!child_pidl) return {};
    if (slot_pidl) {
        std::wstring r = TryResolveChildWithParentPidl(slot_pidl, folder_dir, child_pidl);
        if (!r.empty()) return r;
    }
    for (const auto* alt : fallback_pidls) {
        if (!alt || (slot_pidl && ILIsEqual(alt, slot_pidl))) continue;
        std::wstring r = TryResolveChildWithParentPidl(alt, folder_dir, child_pidl);
        if (!r.empty()) return r;
    }
    PWSTR abs_psz = nullptr;
    if (SUCCEEDED(SHGetNameFromIDList(reinterpret_cast<PCIDLIST_ABSOLUTE>(child_pidl),
                                      SIGDN_FILESYSPATH, &abs_psz)) && abs_psz) {
        std::wstring out = abs_psz;
        CoTaskMemFree(abs_psz);
        return out;
    }
    return {};
}

std::vector<PIDLIST_ABSOLUTE> CollectDirectoryAliasPidls(const std::wstring& norm) {
    std::vector<PIDLIST_ABSOLUTE> pidls;
    if (norm.empty()) return pidls;

    auto push_unique = [&](PIDLIST_ABSOLUTE p) {
        if (!p) return;
        for (const auto* existing : pidls) {
            if (ILIsEqual(existing, p)) {
                CoTaskMemFree(p);
                return;
            }
        }
        pidls.push_back(p);
    };

    if (core::IsPotentiallySlowOrVirtualPath(norm)) {
        IBindCtx* pbc = nullptr;
        if (SUCCEEDED(CreateBindCtx(0, &pbc)) && pbc) {
            BIND_OPTS bo{sizeof(bo)};
            bo.grfMode = STGM_CREATE;
            pbc->SetBindOptions(&bo);
            PIDLIST_ABSOLUTE sp = nullptr;
            if (SUCCEEDED(SHParseDisplayName(norm.c_str(), pbc, &sp, 0, nullptr))) {
                push_unique(sp);
            }
            pbc->Release();
        }
        if (pidls.empty()) {
            push_unique(ILCreateFromPathW(norm.c_str()));
        }
        return pidls;
    }

    // 1. Canonical Shell-parsed PIDL
    PIDLIST_ABSOLUTE parsed = nullptr;
    if (SUCCEEDED(SHParseDisplayName(norm.c_str(), nullptr, &parsed, 0, nullptr))) {
        push_unique(parsed);
    }

    // 2. Direct FileSystem PIDL (This PC \ C:\...)
    push_unique(ILCreateFromPathW(norm.c_str()));

    // 3. Standard KnownFolder virtual alias PIDLs (Desktop root PIDL, This PC\Downloads, Documents, etc.)
    static const KNOWNFOLDERID kKnownFolders[] = {
        FOLDERID_Desktop,
        FOLDERID_Downloads,
        FOLDERID_Documents,
        FOLDERID_Pictures,
        FOLDERID_Music,
        FOLDERID_Videos,
        FOLDERID_Profile
    };
    const std::wstring norm_low = core::ToLowerFast(norm);
    for (const auto& fid : kKnownFolders) {
        PWSTR kf_raw = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(fid, KF_FLAG_DONT_VERIFY, nullptr, &kf_raw)) && kf_raw) {
            const std::wstring kf_norm = core::ExpandLocalShortPath(kf_raw);
            CoTaskMemFree(kf_raw);
            if (!kf_norm.empty() && core::ToLowerFast(kf_norm) == norm_low) {
                PIDLIST_ABSOLUTE kf_pidl = nullptr;
                if (SUCCEEDED(SHGetKnownFolderIDList(fid, KF_FLAG_DONT_VERIFY, nullptr, &kf_pidl))) {
                    push_unique(kf_pidl);
                }
            }
        }
    }

    // 4. UserFiles (::{59031a47-3f72-44a7-89c5-5595fe6b30ee}\<subpath>) alias for paths under C:\Users\<user>
    PWSTR prof_raw = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Profile, KF_FLAG_DONT_VERIFY, nullptr, &prof_raw)) && prof_raw) {
        const std::wstring prof_norm = core::ExpandLocalShortPath(prof_raw);
        CoTaskMemFree(prof_raw);
        const std::wstring prof_low = core::ToLowerFast(prof_norm);
        if (!prof_low.empty() && norm_low.size() >= prof_low.size() &&
            norm_low.compare(0, prof_low.size(), prof_low) == 0 &&
            (norm_low.size() == prof_low.size() || norm_low[prof_low.size()] == L'\\')) {
            const std::wstring rel = norm.substr(prof_norm.size());
            const std::wstring uf_parse = L"::{59031a47-3f72-44a7-89c5-5595fe6b30ee}" + rel;
            PIDLIST_ABSOLUTE uf_pidl = nullptr;
            if (SUCCEEDED(SHParseDisplayName(uf_parse.c_str(), nullptr, &uf_pidl, 0, nullptr))) {
                push_unique(uf_pidl);
            }
        }
    }

    return pidls;
}

class BlinkShellView final : public IShellView, public IFolderView, public IPersistFolder2 {
public:
    BlinkShellView(std::shared_ptr<SharedBridgeState> state, PCIDLIST_ABSOLUTE bound_pidl)
        : state_(std::move(state)),
          slot_pidl_(bound_pidl ? ILCloneFull(bound_pidl) : nullptr) {}

    ~BlinkShellView() {
        if (slot_pidl_) {
            CoTaskMemFree(slot_pidl_);
            slot_pidl_ = nullptr;
        }
    }

    void SetBoundPidl(PCIDLIST_ABSOLUTE pidl) {
        if (slot_pidl_) {
            CoTaskMemFree(slot_pidl_);
            slot_pidl_ = nullptr;
        }
        if (pidl) slot_pidl_ = ILCloneFull(pidl);
    }

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IOleWindow) || riid == __uuidof(IShellView)) {
            *ppv = static_cast<IShellView*>(this);
        } else if (riid == __uuidof(IFolderView)) {
            *ppv = static_cast<IFolderView*>(this);
        } else if (riid == __uuidof(IPersist) || riid == __uuidof(IPersistFolder) || riid == __uuidof(IPersistFolder2)) {
            *ppv = static_cast<IPersistFolder2*>(this);
        } else {
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return refs_.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG r = refs_.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (r == 0) delete this;
        return r;
    }

    // IOleWindow
    HRESULT STDMETHODCALLTYPE GetWindow(HWND* phwnd) override {
        if (!phwnd) return E_POINTER;
        std::lock_guard<std::mutex> lk(state_->mu);
        *phwnd = state_->hwnd;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE ContextSensitiveHelp(BOOL) override { return E_NOTIMPL; }

    // IShellView
    HRESULT STDMETHODCALLTYPE TranslateAccelerator(MSG*) override { return S_FALSE; }
    HRESULT STDMETHODCALLTYPE EnableModeless(BOOL) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE UIActivate(UINT) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE Refresh() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE CreateViewWindow(IShellView*, LPCFOLDERSETTINGS, IShellBrowser*, RECT*, HWND* phWnd) override {
        if (phWnd) *phWnd = nullptr;
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE DestroyViewWindow() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE GetCurrentInfo(LPFOLDERSETTINGS pfs) override {
        if (!pfs) return E_POINTER;
        pfs->ViewMode = FVM_DETAILS;
        pfs->fFlags = 0;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE AddPropertySheetPages(DWORD, LPFNSVADDPROPSHEETPAGE, LPARAM) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SaveViewState() override { return S_OK; }

    HRESULT STDMETHODCALLTYPE SelectItem(PCUITEMID_CHILD pidlItem, SVSIF uFlags) override {
        ShellSelectBridge::SelectItemsCallback cb;
        std::wstring dir_copy;
        std::vector<std::wstring> batch_copy;
        {
            std::lock_guard<std::mutex> lk(state_->mu);
            if (!state_->alive) return S_OK;
            const ULONGLONG now_ms = GetTickCount64();
            if ((uFlags & kSvsiDeselectOthers) != 0 || pidlItem == nullptr ||
                (state_->last_select_tick_ms > 0 && (now_ms - state_->last_select_tick_ms) > 600)) {
                state_->accumulated_select.clear();
            }
            if (pidlItem != nullptr && (uFlags & kSvsiSelectMask) != 0) {
                std::wstring resolved = ResolveChildPidlToFullPath(
                    slot_pidl_, state_->alias_pidls, state_->current_dir, pidlItem);
                if (!resolved.empty()) {
                    state_->last_select_tick_ms = now_ms;
                    state_->accumulated_select.push_back(std::move(resolved));
                    cb = state_->on_select;
                    dir_copy = state_->current_dir;
                    batch_copy = state_->accumulated_select;
                }
            }
        }
        if (cb && !batch_copy.empty()) {
            cb(dir_copy, std::move(batch_copy));
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetItemObject(UINT, REFIID, void** ppv) override {
        if (ppv) *ppv = nullptr;
        return E_NOTIMPL;
    }

    // IFolderView
    HRESULT STDMETHODCALLTYPE GetCurrentViewMode(UINT* pViewMode) override {
        if (!pViewMode) return E_POINTER;
        *pViewMode = FVM_DETAILS;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetCurrentViewMode(UINT) override { return S_OK; }

    HRESULT STDMETHODCALLTYPE GetFolder(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (riid == __uuidof(IPersistFolder2) || riid == __uuidof(IPersistFolder) || riid == __uuidof(IPersist)) {
            return QueryInterface(riid, ppv);
        }
        PIDLIST_ABSOLUTE cloned = slot_pidl_ ? ILCloneFull(slot_pidl_) : nullptr;
        if (!cloned) {
            std::lock_guard<std::mutex> lk(state_->mu);
            if (!state_->alias_pidls.empty() && state_->alias_pidls[0]) {
                cloned = ILCloneFull(state_->alias_pidls[0]);
            }
        }
        if (!cloned) return E_FAIL;
        const HRESULT hr = SHBindToObject(nullptr, cloned, nullptr, riid, ppv);
        CoTaskMemFree(cloned);
        return hr;
    }

    HRESULT STDMETHODCALLTYPE Item(int, PITEMID_CHILD* ppidl) override {
        if (ppidl) *ppidl = nullptr;
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE ItemCount(UINT, int* pcItems) override {
        if (pcItems) *pcItems = 0;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Items(UINT, REFIID, void** ppv) override {
        if (ppv) *ppv = nullptr;
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE GetSelectionMarkedItem(int* piItem) override {
        if (piItem) *piItem = -1;
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE GetFocusedItem(int* piItem) override {
        if (piItem) *piItem = -1;
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE GetItemPosition(PCUITEMID_CHILD, POINT* ppt) override {
        if (ppt) *ppt = {0, 0};
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetSpacing(POINT* ppt) override {
        if (ppt) *ppt = {100, 100};
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetDefaultSpacing(POINT* ppt) override {
        if (ppt) *ppt = {100, 100};
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetAutoArrange() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE SelectItem(int, DWORD) override { return S_OK; }

    HRESULT STDMETHODCALLTYPE SelectAndPositionItems(UINT cidl,
                                                     PCUITEMID_CHILD_ARRAY apidl,
                                                     POINT*,
                                                     DWORD dwFlags) override {
        ShellSelectBridge::SelectItemsCallback cb;
        std::wstring dir_copy;
        std::vector<std::wstring> batch_copy;
        {
            std::lock_guard<std::mutex> lk(state_->mu);
            if (!state_->alive) return S_OK;
            const ULONGLONG now_ms = GetTickCount64();
            if ((dwFlags & kSvsiDeselectOthers) != 0 || cidl == 0 ||
                (state_->last_select_tick_ms > 0 && (now_ms - state_->last_select_tick_ms) > 600)) {
                state_->accumulated_select.clear();
            }
            if (cidl > 0 && apidl != nullptr && ((dwFlags & kSvsiSelectMask) != 0 || dwFlags == 0)) {
                for (UINT i = 0; i < cidl; ++i) {
                    if (!apidl[i]) continue;
                    std::wstring resolved = ResolveChildPidlToFullPath(
                        slot_pidl_, state_->alias_pidls, state_->current_dir, apidl[i]);
                    if (!resolved.empty()) {
                        state_->accumulated_select.push_back(std::move(resolved));
                    }
                }
                if (!state_->accumulated_select.empty()) {
                    state_->last_select_tick_ms = now_ms;
                    cb = state_->on_select;
                    dir_copy = state_->current_dir;
                    batch_copy = state_->accumulated_select;
                }
            }
        }
        if (cb && !batch_copy.empty()) {
            cb(dir_copy, std::move(batch_copy));
        }
        return S_OK;
    }

    // IPersist / IPersistFolder / IPersistFolder2
    HRESULT STDMETHODCALLTYPE GetClassID(CLSID* pClassID) override {
        if (!pClassID) return E_POINTER;
        *pClassID = CLSID_NULL;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Initialize(PCIDLIST_ABSOLUTE) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE GetCurFolder(PIDLIST_ABSOLUTE* ppidl) override {
        if (!ppidl) return E_POINTER;
        *ppidl = nullptr;
        if (slot_pidl_) {
            *ppidl = ILCloneFull(slot_pidl_);
            return *ppidl ? S_OK : E_OUTOFMEMORY;
        }
        std::lock_guard<std::mutex> lk(state_->mu);
        if (state_->alias_pidls.empty() || !state_->alias_pidls[0]) return S_FALSE;
        *ppidl = ILCloneFull(state_->alias_pidls[0]);
        return *ppidl ? S_OK : E_OUTOFMEMORY;
    }

private:
    std::atomic<ULONG> refs_{1};
    std::shared_ptr<SharedBridgeState> state_;
    PIDLIST_ABSOLUTE slot_pidl_ = nullptr;
};

class BlinkShellBrowser final : public IShellBrowser, public IServiceProvider {
public:
    BlinkShellBrowser(std::shared_ptr<SharedBridgeState> state, BlinkShellView* view)
        : state_(std::move(state)), view_(view) {
        if (view_) view_->AddRef();
    }

    ~BlinkShellBrowser() {
        if (view_) view_->Release();
    }

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IOleWindow) || riid == __uuidof(IShellBrowser)) {
            *ppv = static_cast<IShellBrowser*>(this);
        } else if (riid == __uuidof(IServiceProvider)) {
            *ppv = static_cast<IServiceProvider*>(this);
        } else {
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return refs_.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG r = refs_.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (r == 0) delete this;
        return r;
    }

    // IOleWindow
    HRESULT STDMETHODCALLTYPE GetWindow(HWND* phwnd) override {
        if (!phwnd) return E_POINTER;
        std::lock_guard<std::mutex> lk(state_->mu);
        *phwnd = state_->hwnd;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE ContextSensitiveHelp(BOOL) override { return E_NOTIMPL; }

    // IServiceProvider
    HRESULT STDMETHODCALLTYPE QueryService(REFGUID guidService, REFIID riid, void** ppvObject) override {
        if (!ppvObject) return E_POINTER;
        *ppvObject = nullptr;
        if (guidService == kSidTopLevelBrowser || guidService == __uuidof(IShellBrowser)) {
            if (riid == __uuidof(IShellView) || riid == __uuidof(IFolderView) ||
                riid == __uuidof(IPersistFolder2) || riid == __uuidof(IPersistFolder)) {
                return view_ ? view_->QueryInterface(riid, ppvObject) : E_NOINTERFACE;
            }
            return QueryInterface(riid, ppvObject);
        }
        if (guidService == __uuidof(IFolderView) || guidService == __uuidof(IShellView)) {
            return view_ ? view_->QueryInterface(riid, ppvObject) : E_NOINTERFACE;
        }
        return E_NOINTERFACE;
    }

    // IShellBrowser
    HRESULT STDMETHODCALLTYPE InsertMenusSB(HMENU, LPOLEMENUGROUPWIDTHS) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetMenuSB(HMENU, HOLEMENU, HWND) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE RemoveMenusSB(HMENU) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetStatusTextSB(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE EnableModelessSB(BOOL) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE TranslateAcceleratorSB(MSG*, WORD) override { return S_FALSE; }
    HRESULT STDMETHODCALLTYPE BrowseObject(PCUIDLIST_RELATIVE, UINT) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetViewStateStream(DWORD, IStream** ppStrm) override {
        if (ppStrm) *ppStrm = nullptr;
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE GetControlWindow(UINT, HWND* phwnd) override {
        if (phwnd) *phwnd = nullptr;
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE SendControlMsg(UINT, UINT, WPARAM, LPARAM, LRESULT* pret) override {
        if (pret) *pret = 0;
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE QueryActiveShellView(IShellView** ppshv) override {
        if (!ppshv) return E_POINTER;
        *ppshv = nullptr;
        if (!view_) return E_FAIL;
        return view_->QueryInterface(__uuidof(IShellView), reinterpret_cast<void**>(ppshv));
    }
    HRESULT STDMETHODCALLTYPE OnViewWindowActive(IShellView*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE SetToolbarItems(LPTBBUTTONSB, UINT, UINT) override { return S_OK; }

private:
    std::atomic<ULONG> refs_{1};
    std::shared_ptr<SharedBridgeState> state_;
    BlinkShellView* view_ = nullptr;
};

// Document object returned by IWebBrowserApp::get_Document().
// Windows SHOpenFolderAndSelectItems queries IDispatch -> IServiceProvider -> QueryService(IID_IFolderView, IID_IShellView)!
class BlinkDocumentServiceProvider final : public IDispatch, public IServiceProvider {
public:
    BlinkDocumentServiceProvider(BlinkShellBrowser* browser, BlinkShellView* view)
        : browser_(browser), view_(view) {
        if (browser_) browser_->AddRef();
        if (view_) view_->AddRef();
    }

    ~BlinkDocumentServiceProvider() {
        if (view_) view_->Release();
        if (browser_) browser_->Release();
    }

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDispatch)) {
            *ppv = static_cast<IDispatch*>(this);
        } else if (riid == __uuidof(IServiceProvider)) {
            *ppv = static_cast<IServiceProvider*>(this);
        } else {
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return refs_.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG r = refs_.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (r == 0) delete this;
        return r;
    }

    // IDispatch
    HRESULT STDMETHODCALLTYPE GetTypeInfoCount(UINT* pctinfo) override {
        if (pctinfo) *pctinfo = 0;
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE GetTypeInfo(UINT, LCID, ITypeInfo** ppTInfo) override {
        if (ppTInfo) *ppTInfo = nullptr;
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE GetIDsOfNames(REFIID, LPOLESTR*, UINT, LCID, DISPID*) override {
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE Invoke(DISPID, REFIID, LCID, WORD, DISPPARAMS*, VARIANT*, EXCEPINFO*, UINT*) override {
        return E_NOTIMPL;
    }

    // IServiceProvider
    HRESULT STDMETHODCALLTYPE QueryService(REFGUID guidService, REFIID riid, void** ppvObject) override {
        if (!ppvObject) return E_POINTER;
        *ppvObject = nullptr;
        if (guidService == __uuidof(IFolderView) || guidService == __uuidof(IShellView)) {
            return view_ ? view_->QueryInterface(riid, ppvObject) : E_NOINTERFACE;
        }
        if (browser_) {
            return browser_->QueryService(guidService, riid, ppvObject);
        }
        return E_NOINTERFACE;
    }

private:
    std::atomic<ULONG> refs_{1};
    BlinkShellBrowser* browser_ = nullptr;
    BlinkShellView* view_ = nullptr;
};

class BlinkWebBrowserApp final : public IWebBrowserApp, public IServiceProvider {
public:
    BlinkWebBrowserApp(std::shared_ptr<SharedBridgeState> state,
                       HWND fallback_hwnd,
                       BlinkShellBrowser* browser,
                       BlinkShellView* view,
                       BlinkDocumentServiceProvider* doc)
        : state_(std::move(state)),
          fallback_hwnd_(fallback_hwnd),
          browser_(browser),
          view_(view),
          doc_(doc) {
        if (browser_) browser_->AddRef();
        if (view_) view_->AddRef();
        if (doc_) doc_->AddRef();
    }

    ~BlinkWebBrowserApp() {
        if (doc_) doc_->Release();
        if (view_) view_->Release();
        if (browser_) browser_->Release();
    }

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDispatch) ||
            riid == __uuidof(IWebBrowser) || riid == __uuidof(IWebBrowserApp)) {
            *ppv = static_cast<IWebBrowserApp*>(this);
        } else if (riid == __uuidof(IServiceProvider)) {
            *ppv = static_cast<IServiceProvider*>(this);
        } else {
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return refs_.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG r = refs_.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (r == 0) delete this;
        return r;
    }

    // IServiceProvider
    HRESULT STDMETHODCALLTYPE QueryService(REFGUID guidService, REFIID riid, void** ppvObject) override {
        if (!ppvObject) return E_POINTER;
        *ppvObject = nullptr;
        if (doc_) {
            const HRESULT hr = doc_->QueryService(guidService, riid, ppvObject);
            if (SUCCEEDED(hr)) return hr;
        }
        return E_NOINTERFACE;
    }

    // IDispatch
    HRESULT STDMETHODCALLTYPE GetTypeInfoCount(UINT* pctinfo) override {
        if (pctinfo) *pctinfo = 0;
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE GetTypeInfo(UINT, LCID, ITypeInfo** ppTInfo) override {
        if (ppTInfo) *ppTInfo = nullptr;
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE GetIDsOfNames(REFIID, LPOLESTR*, UINT, LCID, DISPID*) override {
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE Invoke(DISPID, REFIID, LCID, WORD, DISPPARAMS*, VARIANT*, EXCEPINFO*, UINT*) override {
        return E_NOTIMPL;
    }

    // IWebBrowser
    HRESULT STDMETHODCALLTYPE GoBack() override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GoForward() override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GoHome() override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GoSearch() override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Navigate(BSTR, VARIANT*, VARIANT*, VARIANT*, VARIANT*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Refresh() override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Refresh2(VARIANT*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Stop() override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE get_Application(IDispatch** ppDisp) override {
        if (!ppDisp) return E_POINTER;
        *ppDisp = static_cast<IWebBrowserApp*>(this);
        AddRef();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_Parent(IDispatch** ppDisp) override {
        if (ppDisp) *ppDisp = nullptr;
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE get_Container(IDispatch** ppDisp) override {
        if (ppDisp) *ppDisp = nullptr;
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE get_Document(IDispatch** ppDisp) override {
        if (!ppDisp) return E_POINTER;
        *ppDisp = nullptr;
        if (!doc_) return E_FAIL;
        return doc_->QueryInterface(__uuidof(IDispatch), reinterpret_cast<void**>(ppDisp));
    }
    HRESULT STDMETHODCALLTYPE get_TopLevelContainer(VARIANT_BOOL* pBool) override {
        if (!pBool) return E_POINTER;
        *pBool = VARIANT_TRUE;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_Type(BSTR* Type) override {
        if (!Type) return E_POINTER;
        *Type = SysAllocString(L"Shell Folder");
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_Left(LONG* pl) override { if (pl) *pl = 0; return S_OK; }
    HRESULT STDMETHODCALLTYPE put_Left(LONG) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE get_Top(LONG* pl) override { if (pl) *pl = 0; return S_OK; }
    HRESULT STDMETHODCALLTYPE put_Top(LONG) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE get_Width(LONG* pl) override { if (pl) *pl = 800; return S_OK; }
    HRESULT STDMETHODCALLTYPE put_Width(LONG) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE get_Height(LONG* pl) override { if (pl) *pl = 600; return S_OK; }
    HRESULT STDMETHODCALLTYPE put_Height(LONG) override { return S_OK; }

    HRESULT STDMETHODCALLTYPE get_LocationName(BSTR* LocationName) override {
        if (!LocationName) return E_POINTER;
        std::wstring dir;
        {
            std::lock_guard<std::mutex> lk(state_->mu);
            dir = state_->current_dir;
        }
        const size_t sl = dir.find_last_of(L'\\');
        const std::wstring leaf = (sl != std::wstring::npos && sl + 1 < dir.size()) ? dir.substr(sl + 1) : dir;
        *LocationName = SysAllocString(leaf.c_str());
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE get_LocationURL(BSTR* LocationURL) override {
        if (!LocationURL) return E_POINTER;
        std::wstring dir;
        {
            std::lock_guard<std::mutex> lk(state_->mu);
            dir = state_->current_dir;
        }
        if (dir.empty()) {
            *LocationURL = SysAllocString(L"");
            return S_OK;
        }
        wchar_t url_buf[MAX_PATH * 4]{};
        DWORD url_cch = static_cast<DWORD>(std::size(url_buf));
        if (SUCCEEDED(UrlCreateFromPathW(dir.c_str(), url_buf, &url_cch, 0)) && url_buf[0] != L'\0') {
            *LocationURL = SysAllocString(url_buf);
        } else {
            std::wstring fallback = L"file:///" + dir;
            for (auto& ch : fallback) {
                if (ch == L'\\') ch = L'/';
            }
            *LocationURL = SysAllocString(fallback.c_str());
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE get_Busy(VARIANT_BOOL* pBool) override {
        if (!pBool) return E_POINTER;
        *pBool = VARIANT_FALSE;
        return S_OK;
    }

    // IWebBrowserApp
    HRESULT STDMETHODCALLTYPE Quit() override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE ClientToWindow(int*, int*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE PutProperty(BSTR, VARIANT) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetProperty(BSTR, VARIANT* pvtValue) override {
        if (pvtValue) VariantInit(pvtValue);
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE get_Name(BSTR* Name) override {
        if (!Name) return E_POINTER;
        *Name = SysAllocString(L"Blink");
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_HWND(SHANDLE_PTR* pHWND) override {
        if (!pHWND) return E_POINTER;
        HWND hw = nullptr;
        {
            std::lock_guard<std::mutex> lk(state_->mu);
            hw = state_->hwnd;
        }
        if (!hw) hw = fallback_hwnd_;
        *pHWND = reinterpret_cast<SHANDLE_PTR>(hw);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_FullName(BSTR* FullName) override {
        if (!FullName) return E_POINTER;
        wchar_t exe[MAX_PATH * 2]{};
        GetModuleFileNameW(nullptr, exe, static_cast<DWORD>(std::size(exe)));
        *FullName = SysAllocString(exe);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_Path(BSTR* Path) override {
        if (!Path) return E_POINTER;
        std::lock_guard<std::mutex> lk(state_->mu);
        *Path = SysAllocString(state_->current_dir.c_str());
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_Visible(VARIANT_BOOL* pBool) override {
        if (!pBool) return E_POINTER;
        *pBool = VARIANT_TRUE;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE put_Visible(VARIANT_BOOL) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE get_StatusBar(VARIANT_BOOL* pBool) override {
        if (pBool) *pBool = VARIANT_FALSE;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE put_StatusBar(VARIANT_BOOL) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE get_StatusText(BSTR* StatusText) override {
        if (StatusText) *StatusText = SysAllocString(L"");
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE put_StatusText(BSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE get_ToolBar(int* Value) override {
        if (Value) *Value = 0;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE put_ToolBar(int) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE get_MenuBar(VARIANT_BOOL* Value) override {
        if (Value) *Value = VARIANT_FALSE;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE put_MenuBar(VARIANT_BOOL) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE get_FullScreen(VARIANT_BOOL* pbFullScreen) override {
        if (pbFullScreen) *pbFullScreen = VARIANT_FALSE;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE put_FullScreen(VARIANT_BOOL) override { return S_OK; }

private:
    std::atomic<ULONG> refs_{1};
    std::shared_ptr<SharedBridgeState> state_;
    HWND fallback_hwnd_ = nullptr;
    BlinkShellBrowser* browser_ = nullptr;
    BlinkShellView* view_ = nullptr;
    BlinkDocumentServiceProvider* doc_ = nullptr;
};

struct RegisteredCookieSlot {
    LONG cookie = 0;
    LONG pending_cookie = 0;
    bool registered = false;
    BlinkShellView* view = nullptr;
    BlinkShellBrowser* browser = nullptr;
    BlinkDocumentServiceProvider* doc = nullptr;
    BlinkWebBrowserApp* web_app = nullptr;

    void ReleaseObjects() {
        if (web_app) { web_app->Release(); web_app = nullptr; }
        if (doc) { doc->Release(); doc = nullptr; }
        if (browser) { browser->Release(); browser = nullptr; }
        if (view) { view->Release(); view = nullptr; }
    }
};

} // namespace

struct ShellSelectBridge::Impl {
    std::shared_ptr<SharedBridgeState> state = std::make_shared<SharedBridgeState>();

    // In-process testing fallback objects (always accessible on caller thread)
    BlinkShellView* test_view = nullptr;
    BlinkShellBrowser* test_browser = nullptr;
    BlinkDocumentServiceProvider* test_doc = nullptr;
    BlinkWebBrowserApp* test_web_app = nullptr;

    // Background STA thread coordination
    mutable std::mutex req_mu;
    mutable std::condition_variable req_cv;
    uint64_t requested_seq = 0;
    uint64_t completed_seq = 0;
    std::wstring requested_dir;
    bool requested_force = false;
    bool worker_started = false;
    bool worker_ready = false;
    bool stopping = false;
    HWND sta_msg_hwnd = nullptr;
    std::atomic<bool> any_registered{false};
    std::thread sta_thread;

    void EnsureTestObjects() {
        if (test_web_app) return;
        test_view = new BlinkShellView(state, nullptr);
        test_browser = new BlinkShellBrowser(state, test_view);
        test_doc = new BlinkDocumentServiceProvider(test_browser, test_view);
        test_web_app = new BlinkWebBrowserApp(state, nullptr, test_browser, test_view, test_doc);
    }

    void StartWorkerIfNeeded() {
        std::unique_lock<std::mutex> lk(req_mu);
        if (worker_started) return;
        stopping = false;
        worker_ready = false;
        worker_started = true;
        sta_thread = std::thread([this]() { RunStaPump(); });
        req_cv.wait(lk, [this]() { return worker_ready || stopping; });
    }

    void RunStaPump() {
        const HRESULT hr_com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        HWND msg_hwnd = CreateWindowExW(
            0, L"STATIC", L"BlinkShellSelectSTA", 0,
            0, 0, 0, 0, HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr);

        {
            std::lock_guard<std::mutex> lk(req_mu);
            sta_msg_hwnd = msg_hwnd;
            worker_ready = true;
        }
        req_cv.notify_all();

        ComPtr<IShellWindows> shell_windows;
        bool shell_windows_probed = false;
        std::vector<RegisteredCookieSlot> active_slots;
        std::wstring applied_norm_low;

        auto revoke_all_slots = [&]() {
            for (auto& sl : active_slots) {
                if (shell_windows) {
                    if (sl.registered) {
                        shell_windows->Revoke(sl.cookie);
                    }
                    if (sl.pending_cookie != 0 && sl.pending_cookie != sl.cookie) {
                        shell_windows->Revoke(sl.pending_cookie);
                    }
                }
                sl.pending_cookie = 0;
                sl.registered = false;
                sl.ReleaseObjects();
            }
            active_slots.clear();
            any_registered.store(false, std::memory_order_release);
        };

        auto process_latest_request = [&]() {
            for (;;) {
                uint64_t seq = 0;
                std::wstring raw_dir;
                bool force_rereg = false;
                {
                    std::lock_guard<std::mutex> lk(req_mu);
                    if (stopping || completed_seq == requested_seq) break;
                    seq = requested_seq;
                    raw_dir = requested_dir;
                    force_rereg = requested_force;
                    requested_force = false;
                }

                const std::wstring norm = core::ExpandLocalShortPath(raw_dir);
                const std::wstring norm_low = core::ToLowerFast(norm);

                if (norm.empty()) {
                    {
                        std::lock_guard<std::mutex> lk(state->mu);
                        state->current_dir.clear();
                        state->accumulated_select.clear();
                        state->ClearAliasPidlsLocked();
                    }
                    if (test_view) test_view->SetBoundPidl(nullptr);
                    revoke_all_slots();
                    applied_norm_low.clear();
                } else if (force_rereg || norm_low != applied_norm_low || active_slots.empty()) {
                    auto pidls = CollectDirectoryAliasPidls(norm);
                    HWND owner_hwnd = nullptr;
                    {
                        std::lock_guard<std::mutex> lk(state->mu);
                        state->current_dir = norm;
                        state->accumulated_select.clear();
                        state->ClearAliasPidlsLocked();
                        for (const auto* p : pidls) {
                            state->alias_pidls.push_back(ILCloneFull(p));
                        }
                        owner_hwnd = state->hwnd;
                    }
                    if (test_view) {
                        test_view->SetBoundPidl(pidls.empty() ? nullptr : pidls[0]);
                    }

                    revoke_all_slots();
                    applied_norm_low = norm_low;

                    if (!pidls.empty()) {
                        if (!shell_windows && !shell_windows_probed) {
                            shell_windows_probed = true;
                            CoCreateInstance(
                                kClsidShellWindows, nullptr,
                                CLSCTX_LOCAL_SERVER | CLSCTX_INPROC_SERVER,
                                __uuidof(IShellWindows),
                                reinterpret_cast<void**>(shell_windows.GetAddressOf()));
                        }

                        const HWND reg_hwnd = owner_hwnd ? owner_hwnd : msg_hwnd;
                        const DWORD reg_tid = owner_hwnd
                            ? GetWindowThreadProcessId(owner_hwnd, nullptr)
                            : GetCurrentThreadId();

                        auto try_register_all = [&]() -> bool {
                            if (!shell_windows || !reg_hwnd) return false;
                            bool any_ok = false;
                            for (size_t pidl_idx = 0; pidl_idx < pidls.size(); ++pidl_idx) {
                                const auto* p = pidls[pidl_idx];
                                VARIANT var_loc{};
                                if (!InitVariantFromPidlBytes(p, &var_loc)) continue;
                                VARIANT var_empty{};
                                VariantInit(&var_empty);

                                RegisteredCookieSlot sl;
                                sl.view = new BlinkShellView(state, p);
                                sl.browser = new BlinkShellBrowser(state, sl.view);
                                sl.doc = new BlinkDocumentServiceProvider(sl.browser, sl.view);
                                sl.web_app = new BlinkWebBrowserApp(state, msg_hwnd, sl.browser, sl.view, sl.doc);

                                LONG pending_cookie = 0;
                                HRESULT hr_pend = E_FAIL;
                                if (pidl_idx == 0) {
                                    hr_pend = shell_windows->RegisterPending(
                                        static_cast<LONG>(reg_tid), &var_loc, &var_empty,
                                        SWC_BROWSER, &pending_cookie);
                                }

                                LONG reg_cookie = 0;
#pragma warning(push)
#pragma warning(disable : 4311 4302)
                                const HRESULT hr_reg = shell_windows->Register(
                                    static_cast<IWebBrowserApp*>(sl.web_app),
                                    static_cast<LONG>(reinterpret_cast<intptr_t>(reg_hwnd)),
                                    SWC_BROWSER,
                                    &reg_cookie);
#pragma warning(pop)
                                if (SUCCEEDED(hr_reg)) {
                                    if (SUCCEEDED(hr_pend) && pending_cookie != 0 && pending_cookie != reg_cookie) {
                                        shell_windows->Revoke(pending_cookie);
                                        pending_cookie = 0;
                                    }
                                    sl.cookie = reg_cookie;
                                    sl.pending_cookie = pending_cookie;
                                    sl.registered = true;
                                    shell_windows->OnNavigate(reg_cookie, &var_loc);
                                    active_slots.push_back(sl);
                                    any_ok = true;
                                } else {
                                    if (SUCCEEDED(hr_pend) && pending_cookie != 0) {
                                        shell_windows->Revoke(pending_cookie);
                                    }
                                    sl.ReleaseObjects();
                                }
                                VariantClear(&var_loc);
                            }
                            return any_ok;
                        };

                        if (shell_windows && !try_register_all()) {
                            // Reconnect once in case explorer.exe restarted since last probe
                            shell_windows.Reset();
                            if (SUCCEEDED(CoCreateInstance(
                                    kClsidShellWindows, nullptr,
                                    CLSCTX_LOCAL_SERVER | CLSCTX_INPROC_SERVER,
                                    __uuidof(IShellWindows),
                                    reinterpret_cast<void**>(shell_windows.GetAddressOf())))) {
                                try_register_all();
                            }
                        }
                        any_registered.store(!active_slots.empty(), std::memory_order_release);
                    }

                    for (auto* p : pidls) {
                        if (p) CoTaskMemFree(p);
                    }
                }

                {
                    std::lock_guard<std::mutex> lk(req_mu);
                    if (completed_seq < seq) completed_seq = seq;
                }
                req_cv.notify_all();
            }
        };

        process_latest_request();

        MSG msg{};
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            if (msg.message == kMsgBridgeQuit) {
                break;
            }
            if (msg.message == kMsgBridgeSync) {
                process_latest_request();
                continue;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }

        revoke_all_slots();
        shell_windows.Reset();
        if (msg_hwnd) {
            DestroyWindow(msg_hwnd);
        }
        {
            std::lock_guard<std::mutex> lk(req_mu);
            sta_msg_hwnd = nullptr;
        }
        if (SUCCEEDED(hr_com)) {
            CoUninitialize();
        }
    }

    void StopWorker() {
        HWND msg_hwnd = nullptr;
        {
            std::lock_guard<std::mutex> lk(req_mu);
            if (!worker_started) return;
            stopping = true;
            msg_hwnd = sta_msg_hwnd;
        }
        req_cv.notify_all();
        if (msg_hwnd) {
            PostMessageW(msg_hwnd, kMsgBridgeQuit, 0, 0);
        }
        if (sta_thread.joinable()) {
            sta_thread.join();
        }
        {
            std::lock_guard<std::mutex> lk(req_mu);
            worker_started = false;
            worker_ready = false;
            sta_msg_hwnd = nullptr;
        }
    }

    ~Impl() {
        {
            std::lock_guard<std::mutex> lk(state->mu);
            state->alive = false;
            state->on_select = nullptr;
        }
        StopWorker();
        if (test_web_app) { test_web_app->Release(); test_web_app = nullptr; }
        if (test_doc) { test_doc->Release(); test_doc = nullptr; }
        if (test_browser) { test_browser->Release(); test_browser = nullptr; }
        if (test_view) { test_view->Release(); test_view = nullptr; }
    }
};

ShellSelectBridge::ShellSelectBridge() : impl_(std::make_unique<Impl>()) {}
ShellSelectBridge::~ShellSelectBridge() = default;

void ShellSelectBridge::Initialize(HWND hwnd, SelectItemsCallback on_select) {
    {
        std::lock_guard<std::mutex> lk(impl_->state->mu);
        impl_->state->alive = true;
        impl_->state->hwnd = hwnd;
        impl_->state->on_select = std::move(on_select);
    }
    impl_->EnsureTestObjects();
    impl_->StartWorkerIfNeeded();
}

void ShellSelectBridge::UpdateCurrentFolder(const std::wstring& local_dir_path, bool force_reregister) {
    impl_->EnsureTestObjects();
    impl_->StartWorkerIfNeeded();
    HWND msg_hwnd = nullptr;
    {
        std::lock_guard<std::mutex> lk(impl_->req_mu);
        impl_->requested_dir = local_dir_path;
        if (force_reregister) impl_->requested_force = true;
        ++impl_->requested_seq;
        msg_hwnd = impl_->sta_msg_hwnd;
    }
    if (msg_hwnd) {
        PostMessageW(msg_hwnd, kMsgBridgeSync, 0, 0);
    }
}

bool ShellSelectBridge::WaitUntilSynced(DWORD timeout_ms) const {
    if (!impl_) return false;
    std::unique_lock<std::mutex> lk(impl_->req_mu);
    if (!impl_->worker_started) return true;
    const uint64_t target = impl_->requested_seq;
    return impl_->req_cv.wait_for(lk, std::chrono::milliseconds(timeout_ms), [this, target]() {
        return impl_->completed_seq >= target || impl_->stopping;
    });
}

void ShellSelectBridge::Shutdown() {
    {
        std::lock_guard<std::mutex> lk(impl_->state->mu);
        impl_->state->alive = false;
        impl_->state->on_select = nullptr;
        impl_->state->current_dir.clear();
        impl_->state->accumulated_select.clear();
        impl_->state->ClearAliasPidlsLocked();
    }
    impl_->StopWorker();
}

bool ShellSelectBridge::IsRegisteredInShellWindows() const noexcept {
    return impl_ && impl_->any_registered.load(std::memory_order_acquire);
}

IDispatch* ShellSelectBridge::GetBrowserDispatchForTesting() const noexcept {
    if (!impl_ || !impl_->test_web_app) return nullptr;
    return static_cast<IWebBrowserApp*>(impl_->test_web_app);
}

} // namespace blink::ops

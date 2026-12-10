#include "Blink/FileOps/ShellSelectBridge.h"
#include "Blink/Core/FileBrowser.h"

#include <exdisp.h>
#include <oleauto.h>
#include <servprov.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <shobjidl.h>
#include <wrl/client.h>

#include <atomic>
#include <cstring>
#include <mutex>
#include <string>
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

struct SharedBridgeState {
    std::mutex mu;
    bool alive = true;
    HWND hwnd = nullptr;
    std::wstring current_dir;
    PIDLIST_ABSOLUTE folder_pidl = nullptr;
    ShellSelectBridge::SelectItemsCallback on_select;
    std::vector<std::wstring> accumulated_select;

    ~SharedBridgeState() {
        if (folder_pidl) {
            CoTaskMemFree(folder_pidl);
            folder_pidl = nullptr;
        }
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

std::wstring ResolveChildPidlToFullPath(PCIDLIST_ABSOLUTE folder_pidl,
                                        const std::wstring& folder_dir,
                                        PCUITEMID_CHILD child_pidl) {
    if (!child_pidl) return {};
    if (folder_pidl) {
        if (PIDLIST_ABSOLUTE full = ILCombine(folder_pidl, child_pidl)) {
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
        if (SUCCEEDED(SHBindToObject(nullptr, folder_pidl, nullptr, IID_PPV_ARGS(&sf))) && sf) {
            STRRET sr{};
            if (SUCCEEDED(sf->GetDisplayNameOf(child_pidl, SHGDN_INFOLDER | SHGDN_FORPARSING, &sr))) {
                PWSTR name_w = nullptr;
                if (SUCCEEDED(StrRetToStrW(&sr, child_pidl, &name_w)) && name_w) {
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

class BlinkShellView final : public IShellView, public IFolderView, public IPersistFolder2 {
public:
    explicit BlinkShellView(std::shared_ptr<SharedBridgeState> state)
        : state_(std::move(state)) {}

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
            if ((uFlags & kSvsiDeselectOthers) != 0 || pidlItem == nullptr) {
                state_->accumulated_select.clear();
            }
            if (pidlItem != nullptr && (uFlags & kSvsiSelectMask) != 0) {
                std::wstring resolved = ResolveChildPidlToFullPath(state_->folder_pidl, state_->current_dir, pidlItem);
                if (!resolved.empty()) {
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
        PIDLIST_ABSOLUTE cloned = nullptr;
        {
            std::lock_guard<std::mutex> lk(state_->mu);
            if (state_->folder_pidl) cloned = ILCloneFull(state_->folder_pidl);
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
            if ((dwFlags & kSvsiDeselectOthers) != 0 || cidl == 0) {
                state_->accumulated_select.clear();
            }
            if (cidl > 0 && apidl != nullptr && ((dwFlags & kSvsiSelectMask) != 0 || dwFlags == 0)) {
                for (UINT i = 0; i < cidl; ++i) {
                    if (!apidl[i]) continue;
                    std::wstring resolved = ResolveChildPidlToFullPath(state_->folder_pidl, state_->current_dir, apidl[i]);
                    if (!resolved.empty()) {
                        state_->accumulated_select.push_back(std::move(resolved));
                    }
                }
                if (!state_->accumulated_select.empty()) {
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
        std::lock_guard<std::mutex> lk(state_->mu);
        if (!state_->folder_pidl) return S_FALSE;
        *ppidl = ILCloneFull(state_->folder_pidl);
        return *ppidl ? S_OK : E_OUTOFMEMORY;
    }

private:
    std::atomic<ULONG> refs_{1};
    std::shared_ptr<SharedBridgeState> state_;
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

class BlinkWebBrowserApp final : public IWebBrowserApp, public IServiceProvider {
public:
    BlinkWebBrowserApp(std::shared_ptr<SharedBridgeState> state,
                       BlinkShellBrowser* browser,
                       BlinkShellView* view)
        : state_(std::move(state)), browser_(browser), view_(view) {
        if (browser_) browser_->AddRef();
        if (view_) view_->AddRef();
    }

    ~BlinkWebBrowserApp() {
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
        if (browser_) {
            const HRESULT hr = browser_->QueryService(guidService, riid, ppvObject);
            if (SUCCEEDED(hr)) return hr;
        }
        return E_NOINTERFACE;
    }

    // IDispatch
    HRESULT STDMETHODCALLTYPE GetTypeInfoCount(UINT* pctinfo) override {
        if (!pctinfo) return E_POINTER;
        *pctinfo = 0;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetTypeInfo(UINT, LCID, ITypeInfo** ppTInfo) override {
        if (ppTInfo) *ppTInfo = nullptr;
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE GetIDsOfNames(REFIID, LPOLESTR*, UINT, LCID, DISPID*) override {
        return DISP_E_UNKNOWNNAME;
    }
    HRESULT STDMETHODCALLTYPE Invoke(DISPID, REFIID, LCID, WORD, DISPPARAMS*, VARIANT*, EXCEPINFO*, UINT*) override {
        return DISP_E_MEMBERNOTFOUND;
    }

    // IWebBrowser
    HRESULT STDMETHODCALLTYPE GoBack() override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GoForward() override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GoHome() override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GoSearch() override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Navigate(BSTR, VARIANT*, VARIANT*, VARIANT*, VARIANT*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Refresh() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE Refresh2(VARIANT*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE Stop() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE get_Application(IDispatch** ppDisp) override {
        if (!ppDisp) return E_POINTER;
        *ppDisp = static_cast<IWebBrowserApp*>(this);
        AddRef();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_Parent(IDispatch** ppDisp) override {
        if (ppDisp) *ppDisp = nullptr;
        return S_FALSE;
    }
    HRESULT STDMETHODCALLTYPE get_Container(IDispatch** ppDisp) override {
        if (ppDisp) *ppDisp = nullptr;
        return S_FALSE;
    }
    HRESULT STDMETHODCALLTYPE get_Document(IDispatch** ppDisp) override {
        if (ppDisp) *ppDisp = nullptr;
        return E_NOTIMPL;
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
    HRESULT STDMETHODCALLTYPE Quit() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE ClientToWindow(int*, int*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PutProperty(BSTR, VARIANT) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE GetProperty(BSTR, VARIANT* pvtValue) override {
        if (pvtValue) VariantInit(pvtValue);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_Name(BSTR* Name) override {
        if (!Name) return E_POINTER;
        *Name = SysAllocString(L"Blink");
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_HWND(SHANDLE_PTR* pHWND) override {
        if (!pHWND) return E_POINTER;
        std::lock_guard<std::mutex> lk(state_->mu);
        *pHWND = reinterpret_cast<SHANDLE_PTR>(state_->hwnd);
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
    BlinkShellBrowser* browser_ = nullptr;
    BlinkShellView* view_ = nullptr;
};

} // namespace

struct ShellSelectBridge::Impl {
    std::shared_ptr<SharedBridgeState> state = std::make_shared<SharedBridgeState>();
    BlinkShellView* view = nullptr;
    BlinkShellBrowser* browser = nullptr;
    BlinkWebBrowserApp* web_app = nullptr;
    ComPtr<IShellWindows> shell_windows;
    LONG cookie = 0;
    bool registered = false;
    bool shell_windows_probed = false;

    void EnsureComObjects() {
        if (web_app) return;
        view = new BlinkShellView(state);
        browser = new BlinkShellBrowser(state, view);
        web_app = new BlinkWebBrowserApp(state, browser, view);
    }

    void RevokeOnly() {
        if (registered && shell_windows) {
            shell_windows->Revoke(cookie);
        }
        registered = false;
        cookie = 0;
    }

    ~Impl() {
        {
            std::lock_guard<std::mutex> lk(state->mu);
            state->alive = false;
            state->on_select = nullptr;
        }
        RevokeOnly();
        shell_windows.Reset();
        if (web_app) { web_app->Release(); web_app = nullptr; }
        if (browser) { browser->Release(); browser = nullptr; }
        if (view) { view->Release(); view = nullptr; }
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
    impl_->EnsureComObjects();
}

void ShellSelectBridge::UpdateCurrentFolder(const std::wstring& local_dir_path) {
    impl_->EnsureComObjects();
    const std::wstring norm = core::NormalizeDirectoryPath(local_dir_path);

    if (norm.empty()) {
        {
            std::lock_guard<std::mutex> lk(impl_->state->mu);
            impl_->state->current_dir.clear();
            impl_->state->accumulated_select.clear();
            if (impl_->state->folder_pidl) {
                CoTaskMemFree(impl_->state->folder_pidl);
                impl_->state->folder_pidl = nullptr;
            }
        }
        impl_->RevokeOnly();
        return;
    }

    // Avoid synchronous PIDL parsing on slow disconnected UNC/FUSE paths
    PIDLIST_ABSOLUTE new_pidl = nullptr;
    if (core::IsPotentiallySlowOrVirtualPath(norm)) {
        // Parse strictly syntactically via simple file-system bind context so slow mounts never block UI!
        IBindCtx* pbc = nullptr;
        if (SUCCEEDED(CreateBindCtx(0, &pbc)) && pbc) {
            BIND_OPTS bo{sizeof(bo)};
            bo.grfMode = STGM_CREATE;
            pbc->SetBindOptions(&bo);
            WIN32_FIND_DATAW fd{};
            fd.dwFileAttributes = FILE_ATTRIBUTE_DIRECTORY;
            SHParseDisplayName(norm.c_str(), pbc, &new_pidl, 0, nullptr);
            pbc->Release();
        }
    }
    if (!new_pidl) {
        new_pidl = ILCreateFromPathW(norm.c_str());
    }

    HWND target_hwnd = nullptr;
    {
        std::lock_guard<std::mutex> lk(impl_->state->mu);
        if (core::ToLowerFast(impl_->state->current_dir) == core::ToLowerFast(norm) &&
            impl_->state->folder_pidl != nullptr && impl_->registered) {
            if (new_pidl) CoTaskMemFree(new_pidl);
            return;
        }
        impl_->state->current_dir = norm;
        impl_->state->accumulated_select.clear();
        if (impl_->state->folder_pidl) {
            CoTaskMemFree(impl_->state->folder_pidl);
        }
        impl_->state->folder_pidl = new_pidl;
        target_hwnd = impl_->state->hwnd;
    }

    if (!new_pidl || !target_hwnd) return;

    if (!impl_->shell_windows && !impl_->shell_windows_probed) {
        impl_->shell_windows_probed = true;
        CoCreateInstance(kClsidShellWindows, nullptr, CLSCTX_LOCAL_SERVER | CLSCTX_INPROC_SERVER,
                         __uuidof(IShellWindows), reinterpret_cast<void**>(impl_->shell_windows.GetAddressOf()));
    }
    if (!impl_->shell_windows) return;

    if (!impl_->registered) {
        LONG c = 0;
        const HRESULT hr = impl_->shell_windows->Register(
            static_cast<IWebBrowserApp*>(impl_->web_app),
            static_cast<LONG>(reinterpret_cast< intptr_t >(target_hwnd)),
            SWC_EXPLORER,
            &c);
        if (SUCCEEDED(hr)) {
            impl_->cookie = c;
            impl_->registered = true;
        }
    }

    if (impl_->registered) {
        VARIANT var_loc{};
        if (InitVariantFromPidlBytes(new_pidl, &var_loc)) {
            const HRESULT nav_hr = impl_->shell_windows->OnNavigate(impl_->cookie, &var_loc);
            if (FAILED(nav_hr)) {
                // Explorer shell may have restarted; reconnect cleanly once
                impl_->registered = false;
                impl_->cookie = 0;
                impl_->shell_windows.Reset();
                if (SUCCEEDED(CoCreateInstance(kClsidShellWindows, nullptr, CLSCTX_LOCAL_SERVER | CLSCTX_INPROC_SERVER,
                                               __uuidof(IShellWindows),
                                               reinterpret_cast<void**>(impl_->shell_windows.GetAddressOf()))) &&
                    impl_->shell_windows) {
                    LONG c2 = 0;
                    if (SUCCEEDED(impl_->shell_windows->Register(
                            static_cast<IWebBrowserApp*>(impl_->web_app),
                            static_cast<LONG>(reinterpret_cast<intptr_t>(target_hwnd)),
                            SWC_EXPLORER, &c2))) {
                        impl_->cookie = c2;
                        impl_->registered = true;
                        impl_->shell_windows->OnNavigate(impl_->cookie, &var_loc);
                    }
                }
            }
            VariantClear(&var_loc);
        }
    }
}

void ShellSelectBridge::Shutdown() {
    {
        std::lock_guard<std::mutex> lk(impl_->state->mu);
        impl_->state->alive = false;
        impl_->state->on_select = nullptr;
        impl_->state->current_dir.clear();
        impl_->state->accumulated_select.clear();
        if (impl_->state->folder_pidl) {
            CoTaskMemFree(impl_->state->folder_pidl);
            impl_->state->folder_pidl = nullptr;
        }
    }
    impl_->RevokeOnly();
    impl_->shell_windows.Reset();
}

bool ShellSelectBridge::IsRegisteredInShellWindows() const noexcept {
    return impl_ && impl_->registered;
}

IDispatch* ShellSelectBridge::GetBrowserDispatchForTesting() const noexcept {
    if (!impl_ || !impl_->web_app) return nullptr;
    return static_cast<IWebBrowserApp*>(impl_->web_app);
}

} // namespace blink::ops

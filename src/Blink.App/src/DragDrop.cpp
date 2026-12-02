#include "DragDrop.h"

#include <atomic>
#include <cstring>
#include <shellapi.h>
#include <shlobj.h>

namespace blink::app {

namespace {

HGLOBAL BuildHdropGlobal(const std::vector<std::wstring>& paths) {
    if (paths.empty()) return nullptr;
    size_t chars = 1; // final double-null terminator
    for (const auto& p : paths) {
        chars += p.size() + 1;
    }
    const size_t bytes = sizeof(DROPFILES) + chars * sizeof(wchar_t);
    HGLOBAL hg = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, bytes);
    if (!hg) return nullptr;

    auto* raw = static_cast<uint8_t*>(GlobalLock(hg));
    if (!raw) {
        GlobalFree(hg);
        return nullptr;
    }
    auto* df = reinterpret_cast<DROPFILES*>(raw);
    df->pFiles = sizeof(DROPFILES);
    df->fWide = TRUE;

    wchar_t* dst = reinterpret_cast<wchar_t*>(raw + sizeof(DROPFILES));
    for (const auto& p : paths) {
        std::memcpy(dst, p.c_str(), (p.size() + 1) * sizeof(wchar_t));
        dst += p.size() + 1;
    }
    *dst = L'\0';
    GlobalUnlock(hg);
    return hg;
}

std::vector<std::wstring> ExtractPathsFromDataObject(IDataObject* obj) {
    std::vector<std::wstring> out;
    if (!obj) return out;

    FORMATETC fmt{};
    fmt.cfFormat = CF_HDROP;
    fmt.dwAspect = DVASPECT_CONTENT;
    fmt.lindex = -1;
    fmt.tymed = TYMED_HGLOBAL;

    STGMEDIUM stg{};
    if (FAILED(obj->GetData(&fmt, &stg))) return out;
    if (stg.tymed == TYMED_HGLOBAL && stg.hGlobal) {
        HDROP hdrop = static_cast<HDROP>(stg.hGlobal);
        const UINT count = DragQueryFileW(hdrop, 0xFFFFFFFFu, nullptr, 0);
        out.reserve(count);
        for (UINT i = 0; i < count; ++i) {
            const UINT len = DragQueryFileW(hdrop, i, nullptr, 0);
            if (len == 0) continue;
            std::wstring p(len, L'\0');
            if (DragQueryFileW(hdrop, i, p.data(), len + 1) > 0) {
                out.push_back(std::move(p));
            }
        }
    }
    ReleaseStgMedium(&stg);
    return out;
}

class FileDropSource final : public IDropSource {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IDropSource) {
            *ppv = static_cast<IDropSource*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG n = --refs_;
        if (n == 0) delete this;
        return n;
    }

    HRESULT STDMETHODCALLTYPE QueryContinueDrag(BOOL esc_pressed, DWORD key_state) override {
        if (esc_pressed) return DRAGDROP_S_CANCEL;
        if ((key_state & MK_LBUTTON) == 0) return DRAGDROP_S_DROP;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GiveFeedback(DWORD) override {
        return DRAGDROP_S_USEDEFAULTCURSORS;
    }

private:
    std::atomic<ULONG> refs_{1};
};

class SingleFormatEnum final : public IEnumFORMATETC {
public:
    explicit SingleFormatEnum(FORMATETC fmt, ULONG pos = 0) : fmt_(fmt), pos_(pos) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IEnumFORMATETC) {
            *ppv = static_cast<IEnumFORMATETC*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG n = --refs_;
        if (n == 0) delete this;
        return n;
    }

    HRESULT STDMETHODCALLTYPE Next(ULONG celt, FORMATETC* rgelt, ULONG* fetched) override {
        if (!rgelt) return E_POINTER;
        ULONG done = 0;
        if (pos_ == 0 && celt > 0) {
            rgelt[0] = fmt_;
            pos_ = 1;
            done = 1;
        }
        if (fetched) *fetched = done;
        return (done == celt) ? S_OK : S_FALSE;
    }
    HRESULT STDMETHODCALLTYPE Skip(ULONG celt) override {
        pos_ = (pos_ + celt > 1) ? 1 : (pos_ + celt);
        return (pos_ <= 1) ? S_OK : S_FALSE;
    }
    HRESULT STDMETHODCALLTYPE Reset() override {
        pos_ = 0;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Clone(IEnumFORMATETC** ppenum) override {
        if (!ppenum) return E_POINTER;
        *ppenum = new SingleFormatEnum(fmt_, pos_);
        return S_OK;
    }

private:
    std::atomic<ULONG> refs_{1};
    FORMATETC fmt_{};
    ULONG pos_ = 0;
};

class FileDataObject final : public IDataObject {
public:
    explicit FileDataObject(std::vector<std::wstring> paths) : paths_(std::move(paths)) {
        fmt_.cfFormat = CF_HDROP;
        fmt_.dwAspect = DVASPECT_CONTENT;
        fmt_.lindex = -1;
        fmt_.tymed = TYMED_HGLOBAL;
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IDataObject) {
            *ppv = static_cast<IDataObject*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG n = --refs_;
        if (n == 0) delete this;
        return n;
    }

    HRESULT STDMETHODCALLTYPE GetData(FORMATETC* fmt, STGMEDIUM* med) override {
        if (!fmt || !med) return E_POINTER;
        if (QueryGetData(fmt) != S_OK) return DV_E_FORMATETC;
        HGLOBAL hg = BuildHdropGlobal(paths_);
        if (!hg) return E_OUTOFMEMORY;
        med->tymed = TYMED_HGLOBAL;
        med->hGlobal = hg;
        med->pUnkForRelease = nullptr;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetDataHere(FORMATETC*, STGMEDIUM*) override { return E_NOTIMPL; }

    HRESULT STDMETHODCALLTYPE QueryGetData(FORMATETC* fmt) override {
        if (!fmt) return E_POINTER;
        if (fmt->cfFormat == CF_HDROP && (fmt->tymed & TYMED_HGLOBAL) &&
            fmt->dwAspect == DVASPECT_CONTENT) {
            return S_OK;
        }
        return DV_E_FORMATETC;
    }

    HRESULT STDMETHODCALLTYPE GetCanonicalFormatEtc(FORMATETC*, FORMATETC* out) override {
        if (out) out->ptd = nullptr;
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE SetData(FORMATETC*, STGMEDIUM*, BOOL) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE EnumFormatEtc(DWORD dir, IEnumFORMATETC** ppenum) override {
        if (!ppenum) return E_POINTER;
        if (dir == DATADIR_GET) {
            *ppenum = new SingleFormatEnum(fmt_);
            return S_OK;
        }
        *ppenum = nullptr;
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE DAdvise(FORMATETC*, DWORD, IAdviseSink*, DWORD*) override {
        return OLE_E_ADVISENOTSUPPORTED;
    }
    HRESULT STDMETHODCALLTYPE DUnadvise(DWORD) override { return OLE_E_ADVISENOTSUPPORTED; }
    HRESULT STDMETHODCALLTYPE EnumDAdvise(IEnumSTATDATA**) override { return OLE_E_ADVISENOTSUPPORTED; }

private:
    std::atomic<ULONG> refs_{1};
    std::vector<std::wstring> paths_;
    FORMATETC fmt_{};
};

class BlinkDropTargetImpl final : public IDropTarget {
public:
    explicit BlinkDropTargetImpl(DropTargetCallbacks cb) : cb_(std::move(cb)) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IDropTarget) {
            *ppv = static_cast<IDropTarget*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG n = --refs_;
        if (n == 0) delete this;
        return n;
    }

    HRESULT STDMETHODCALLTYPE DragEnter(IDataObject* obj, DWORD key_state, POINTL pt, DWORD* effect) override {
        cached_paths_ = ExtractPathsFromDataObject(obj);
        return DragOver(key_state, pt, effect);
    }

    HRESULT STDMETHODCALLTYPE DragOver(DWORD key_state, POINTL pt, DWORD* effect) override {
        if (!effect) return E_POINTER;
        if (cached_paths_.empty() || !cb_.on_over) {
            *effect = DROPEFFECT_NONE;
            return S_OK;
        }
        POINT spt{pt.x, pt.y};
        *effect = cb_.on_over(spt, key_state, *effect, cached_paths_);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE DragLeave() override {
        cached_paths_.clear();
        if (cb_.on_leave) cb_.on_leave();
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Drop(IDataObject* obj, DWORD key_state, POINTL pt, DWORD* effect) override {
        if (!effect) return E_POINTER;
        auto paths = ExtractPathsFromDataObject(obj);
        if (paths.empty()) paths = cached_paths_;
        cached_paths_.clear();
        if (paths.empty() || !cb_.on_drop) {
            *effect = DROPEFFECT_NONE;
            if (cb_.on_leave) cb_.on_leave();
            return S_OK;
        }
        POINT spt{pt.x, pt.y};
        *effect = cb_.on_drop(spt, key_state, *effect, paths);
        return S_OK;
    }

private:
    std::atomic<ULONG> refs_{1};
    DropTargetCallbacks cb_;
    std::vector<std::wstring> cached_paths_;
};

constexpr const wchar_t* kFolderOpenSubkey = L"Software\\Classes\\Folder\\shell\\open\\command";
constexpr const wchar_t* kFolderOpenParent = L"Software\\Classes\\Folder\\shell\\open";

std::wstring CurrentExePath() {
    wchar_t buf[MAX_PATH * 4]{};
    const DWORD n = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
    return (n > 0) ? std::wstring(buf, n) : std::wstring();
}

} // namespace

DWORD StartFileDragDrop(const std::vector<std::wstring>& paths) {
    if (paths.empty()) return DROPEFFECT_NONE;
    auto* data_obj = new FileDataObject(paths);
    auto* drop_src = new FileDropSource();
    DWORD effect = DROPEFFECT_NONE;
    DoDragDrop(data_obj, drop_src, DROPEFFECT_COPY | DROPEFFECT_MOVE, &effect);
    drop_src->Release();
    data_obj->Release();
    return effect;
}

IDropTarget* CreateBlinkDropTarget(DropTargetCallbacks callbacks) {
    return new BlinkDropTargetImpl(std::move(callbacks));
}

bool IsBlinkDefaultFileManager() {
    HKEY hk = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kFolderOpenSubkey, 0, KEY_READ, &hk) != ERROR_SUCCESS) {
        return false;
    }
    wchar_t val[MAX_PATH * 4]{};
    DWORD bytes = sizeof(val);
    DWORD type = 0;
    const LONG rc = RegQueryValueExW(hk, nullptr, nullptr, &type, reinterpret_cast<BYTE*>(val), &bytes);
    RegCloseKey(hk);
    if (rc != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ)) return false;
    std::wstring cmd(val);
    return cmd.find(L"Blink.exe") != std::wstring::npos || cmd.find(L"blink.exe") != std::wstring::npos;
}

bool SetBlinkDefaultFileManager(bool enable, std::wstring* status_msg) {
    if (!enable) {
        const LSTATUS rc = RegDeleteTreeW(HKEY_CURRENT_USER, kFolderOpenParent);
        if (rc == ERROR_SUCCESS || rc == ERROR_FILE_NOT_FOUND) {
            SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
            if (status_msg) *status_msg = L"已还原系统默认文件资源管理器";
            return true;
        }
        if (status_msg) *status_msg = L"还原默认文件管理器失败";
        return false;
    }

    const std::wstring exe = CurrentExePath();
    if (exe.empty()) {
        if (status_msg) *status_msg = L"无法获取 Blink.exe 路径";
        return false;
    }

    HKEY hk = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kFolderOpenSubkey, 0, nullptr, 0,
                        KEY_WRITE, nullptr, &hk, nullptr) != ERROR_SUCCESS) {
        if (status_msg) *status_msg = L"写入 HKCU 注册表失败";
        return false;
    }

    const std::wstring cmd = L"\"" + exe + L"\" \"%1\"";
    const DWORD cmd_bytes = static_cast<DWORD>((cmd.size() + 1) * sizeof(wchar_t));
    const LSTATUS r1 = RegSetValueExW(hk, nullptr, 0, REG_SZ,
                                      reinterpret_cast<const BYTE*>(cmd.c_str()), cmd_bytes);
    // Clear DelegateExecute so Windows Shell invokes our command instead of Explorer's COM verb
    const wchar_t empty_str[] = L"";
    const LSTATUS r2 = RegSetValueExW(hk, L"DelegateExecute", 0, REG_SZ,
                                      reinterpret_cast<const BYTE*>(empty_str), sizeof(empty_str));
    RegCloseKey(hk);

    if (r1 == ERROR_SUCCESS && r2 == ERROR_SUCCESS) {
        SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
        if (status_msg) *status_msg = L"已设为默认文件管理器（双击桌面文件夹将由 Blink 打开）";
        return true;
    }
    if (status_msg) *status_msg = L"写入注册表键值失败";
    return false;
}

} // namespace blink::app

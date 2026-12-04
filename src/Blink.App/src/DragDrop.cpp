#include "DragDrop.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>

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

UINT GetBlinkRemoteDragFormat() {
    static const UINT cf = RegisterClipboardFormatW(L"BlinkInternalRemoteDragV1");
    return cf;
}

UINT GetFileDescriptorFormat() {
    static const UINT cf = RegisterClipboardFormatW(CFSTR_FILEDESCRIPTORW);
    return cf;
}

UINT GetFileContentsFormat() {
    static const UINT cf = RegisterClipboardFormatW(CFSTR_FILECONTENTS);
    return cf;
}

UINT GetPreferredDropEffectFormat() {
    static const UINT cf = RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT);
    return cf;
}

UINT GetPerformedDropEffectFormat() {
    static const UINT cf = RegisterClipboardFormatW(CFSTR_PERFORMEDDROPEFFECT);
    return cf;
}

UINT GetLogicalPerformedDropEffectFormat() {
    static const UINT cf = RegisterClipboardFormatW(CFSTR_LOGICALPERFORMEDDROPEFFECT);
    return cf;
}

std::wstring SanitizeExplorerRelPath(std::wstring s) {
    for (auto& ch : s) {
        if (ch == L'/') ch = L'\\';
    }
    while (!s.empty() && s.front() == L'\\') s.erase(s.begin());
    while (!s.empty() && s.back() == L'\\') s.pop_back();
    return s;
}

std::vector<std::wstring> ExtractPathsFromDataObject(IDataObject* obj) {
    std::vector<std::wstring> out;
    if (!obj) return out;

    // Fast path: recognize internal Blink remote drag without triggering CFSTR_FILECONTENTS
    FORMATETC rfmt{};
    rfmt.cfFormat = static_cast<CLIPFORMAT>(GetBlinkRemoteDragFormat());
    rfmt.dwAspect = DVASPECT_CONTENT;
    rfmt.lindex = -1;
    rfmt.tymed = TYMED_HGLOBAL;
    if (obj->QueryGetData(&rfmt) == S_OK) {
        out.push_back(kInternalRemoteDragSentinel);
        return out;
    }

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

class MultiFormatEnum final : public IEnumFORMATETC {
public:
    explicit MultiFormatEnum(std::vector<FORMATETC> fmts, ULONG pos = 0)
        : fmts_(std::move(fmts)), pos_(pos) {}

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
        while (done < celt && pos_ < fmts_.size()) {
            rgelt[done++] = fmts_[pos_++];
        }
        if (fetched) *fetched = done;
        return (done == celt) ? S_OK : S_FALSE;
    }
    HRESULT STDMETHODCALLTYPE Skip(ULONG celt) override {
        pos_ = std::min<ULONG>(static_cast<ULONG>(fmts_.size()), pos_ + celt);
        return (pos_ < fmts_.size()) ? S_OK : S_FALSE;
    }
    HRESULT STDMETHODCALLTYPE Reset() override { pos_ = 0; return S_OK; }
    HRESULT STDMETHODCALLTYPE Clone(IEnumFORMATETC** ppenum) override {
        if (!ppenum) return E_POINTER;
        *ppenum = new MultiFormatEnum(fmts_, pos_);
        return S_OK;
    }

private:
    std::atomic<ULONG> refs_{1};
    std::vector<FORMATETC> fmts_;
    ULONG pos_ = 0;
};

class RemoteFileDataObject final : public IDataObject {
public:
    RemoteFileDataObject(std::vector<RemoteDragItem> items,
                         RemoteExpandItemsFn expand_fn,
                         RemoteFetchToTempFn fetch_fn,
                         DWORD preferred_effect = DROPEFFECT_COPY)
        : root_items_(std::move(items)),
          expand_fn_(std::move(expand_fn)),
          fetch_fn_(std::move(fetch_fn)),
          preferred_effect_(preferred_effect) {
        cf_internal_ = static_cast<CLIPFORMAT>(GetBlinkRemoteDragFormat());
        cf_desc_ = static_cast<CLIPFORMAT>(GetFileDescriptorFormat());
        cf_contents_ = static_cast<CLIPFORMAT>(GetFileContentsFormat());
        cf_pref_eff_ = static_cast<CLIPFORMAT>(GetPreferredDropEffectFormat());
        cf_perf_eff_ = static_cast<CLIPFORMAT>(GetPerformedDropEffectFormat());
        cf_logical_perf_eff_ = static_cast<CLIPFORMAT>(GetLogicalPerformedDropEffectFormat());
    }

    bool ExternalConsumed() const noexcept { return external_consumed_; }
    bool AnyExternalFetchFailed() const noexcept { return any_fetch_failed_; }
    DWORD PerformedDropEffect() const noexcept { return performed_effect_; }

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

    HRESULT STDMETHODCALLTYPE QueryGetData(FORMATETC* fmt) override {
        if (!fmt) return E_POINTER;
        if (fmt->dwAspect != DVASPECT_CONTENT) return DV_E_DVASPECT;
        if (fmt->cfFormat == cf_internal_ && (fmt->tymed & TYMED_HGLOBAL)) return S_OK;
        if (fmt->cfFormat == cf_desc_ && (fmt->tymed & TYMED_HGLOBAL)) return S_OK;
        if (fmt->cfFormat == cf_pref_eff_ && (fmt->tymed & TYMED_HGLOBAL)) return S_OK;
        if (fmt->cfFormat == cf_contents_ && (fmt->tymed & TYMED_ISTREAM)) {
            if (fmt->lindex == -1) return S_OK;
            EnsureExpanded();
            if (fmt->lindex >= 0 && static_cast<size_t>(fmt->lindex) < expanded_items_.size()) {
                return S_OK;
            }
            return DV_E_LINDEX;
        }
        return DV_E_FORMATETC;
    }

    HRESULT STDMETHODCALLTYPE GetData(FORMATETC* fmt, STGMEDIUM* med) override {
        if (!fmt || !med) return E_POINTER;
        const HRESULT qhr = QueryGetData(fmt);
        if (FAILED(qhr)) return qhr;

        if (fmt->cfFormat == cf_internal_) {
            HGLOBAL hg = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, sizeof(DWORD));
            if (!hg) return E_OUTOFMEMORY;
            if (auto* p = static_cast<DWORD*>(GlobalLock(hg))) {
                *p = static_cast<DWORD>(root_items_.size());
                GlobalUnlock(hg);
            }
            med->tymed = TYMED_HGLOBAL;
            med->hGlobal = hg;
            med->pUnkForRelease = nullptr;
            return S_OK;
        }

        if (fmt->cfFormat == cf_pref_eff_) {
            HGLOBAL hg = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, sizeof(DWORD));
            if (!hg) return E_OUTOFMEMORY;
            if (auto* p = static_cast<DWORD*>(GlobalLock(hg))) {
                *p = preferred_effect_;
                GlobalUnlock(hg);
            }
            med->tymed = TYMED_HGLOBAL;
            med->hGlobal = hg;
            med->pUnkForRelease = nullptr;
            return S_OK;
        }

        if (fmt->cfFormat == cf_desc_) {
            EnsureExpanded();
            external_consumed_ = true;
            const size_t n = expanded_items_.size();
            const size_t bytes = sizeof(UINT) + n * sizeof(FILEDESCRIPTORW);
            HGLOBAL hg = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, bytes);
            if (!hg) return E_OUTOFMEMORY;
            auto* fgd = static_cast<FILEGROUPDESCRIPTORW*>(GlobalLock(hg));
            if (!fgd) {
                GlobalFree(hg);
                return E_OUTOFMEMORY;
            }
            fgd->cItems = static_cast<UINT>(n);
            for (size_t i = 0; i < n; ++i) {
                const auto& it = expanded_items_[i];
                auto& fd = fgd->fgd[i];
                fd.dwFlags = FD_ATTRIBUTES | FD_PROGRESSUI;
                fd.dwFileAttributes = it.is_directory ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
                if (!it.is_directory) {
                    fd.dwFlags |= FD_FILESIZE;
                    fd.nFileSizeHigh = static_cast<DWORD>(it.size_bytes >> 32);
                    fd.nFileSizeLow = static_cast<DWORD>(it.size_bytes & 0xFFFFFFFFu);
                }
                wcsncpy_s(fd.cFileName, it.name.c_str(), _TRUNCATE);
            }
            GlobalUnlock(hg);
            med->tymed = TYMED_HGLOBAL;
            med->hGlobal = hg;
            med->pUnkForRelease = nullptr;
            return S_OK;
        }

        if (fmt->cfFormat == cf_contents_) {
            EnsureExpanded();
            external_consumed_ = true;
            const LONG idx = (fmt->lindex < 0) ? 0 : fmt->lindex;
            if (idx < 0 || static_cast<size_t>(idx) >= expanded_items_.size()) return DV_E_LINDEX;
            const auto& it = expanded_items_[static_cast<size_t>(idx)];
            if (it.is_directory) return DV_E_LINDEX;

            wchar_t temp_buf[MAX_PATH * 2]{};
            GetTempPathW(static_cast<DWORD>(std::size(temp_buf)), temp_buf);
            const std::wstring dir = std::wstring(temp_buf) + L"BlinkDragOut";
            CreateDirectoryW(dir.c_str(), nullptr);
            static std::atomic<uint64_t> seq{0};
            const uint64_t id = ++seq;
            const std::wstring temp_file = dir + L"\\d_" + std::to_wstring(GetTickCount64()) +
                                           L"_" + std::to_wstring(id) + L"_" + std::to_wstring(idx) + L".tmp";
            if (!fetch_fn_ || !fetch_fn_(it, temp_file)) {
                DeleteFileW(temp_file.c_str());
                any_fetch_failed_ = true;
                return E_FAIL;
            }
            IStream* stm = nullptr;
            const HRESULT shr = SHCreateStreamOnFileEx(
                temp_file.c_str(),
                STGM_READ | STGM_SHARE_DENY_WRITE | STGM_DELETEONRELEASE,
                FILE_ATTRIBUTE_TEMPORARY,
                FALSE,
                nullptr,
                &stm);
            if (FAILED(shr) || !stm) {
                DeleteFileW(temp_file.c_str());
                any_fetch_failed_ = true;
                return FAILED(shr) ? shr : E_FAIL;
            }
            med->tymed = TYMED_ISTREAM;
            med->pstm = stm;
            med->pUnkForRelease = nullptr;
            return S_OK;
        }
        return DV_E_FORMATETC;
    }

    HRESULT STDMETHODCALLTYPE GetDataHere(FORMATETC*, STGMEDIUM*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetCanonicalFormatEtc(FORMATETC*, FORMATETC* out) override {
        if (out) out->ptd = nullptr;
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE SetData(FORMATETC* fmt, STGMEDIUM* med, BOOL release_med) override {
        if (!fmt || !med) return E_POINTER;
        if ((fmt->cfFormat == cf_perf_eff_ || fmt->cfFormat == cf_logical_perf_eff_) &&
            med->tymed == TYMED_HGLOBAL && med->hGlobal) {
            if (const auto* p = static_cast<const DWORD*>(GlobalLock(med->hGlobal))) {
                performed_effect_ = *p;
                GlobalUnlock(med->hGlobal);
            }
            if (release_med) ReleaseStgMedium(med);
            return S_OK;
        }
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE EnumFormatEtc(DWORD dir, IEnumFORMATETC** ppenum) override {
        if (!ppenum) return E_POINTER;
        if (dir == DATADIR_GET) {
            std::vector<FORMATETC> fmts;
            fmts.push_back({cf_desc_, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL});
            fmts.push_back({cf_contents_, nullptr, DVASPECT_CONTENT, -1, TYMED_ISTREAM});
            fmts.push_back({cf_pref_eff_, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL});
            fmts.push_back({cf_internal_, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL});
            *ppenum = new MultiFormatEnum(std::move(fmts));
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
    void EnsureExpanded() {
        if (expanded_) return;
        expanded_ = true;
        bool has_dir = false;
        for (const auto& it : root_items_) {
            if (it.is_directory) {
                has_dir = true;
                break;
            }
        }
        std::vector<RemoteDragItem> raw = (has_dir && expand_fn_) ? expand_fn_(root_items_) : root_items_;
        expanded_items_.clear();
        expanded_items_.reserve(raw.size());
        for (auto& it : raw) {
            it.name = SanitizeExplorerRelPath(std::move(it.name));
            if (!it.name.empty()) {
                expanded_items_.push_back(std::move(it));
            }
        }
    }

    std::atomic<ULONG> refs_{1};
    std::vector<RemoteDragItem> root_items_;
    std::vector<RemoteDragItem> expanded_items_;
    bool expanded_ = false;
    bool external_consumed_ = false;
    bool any_fetch_failed_ = false;
    RemoteExpandItemsFn expand_fn_;
    RemoteFetchToTempFn fetch_fn_;
    DWORD preferred_effect_ = DROPEFFECT_COPY;
    DWORD performed_effect_ = DROPEFFECT_NONE;
    CLIPFORMAT cf_internal_ = 0;
    CLIPFORMAT cf_desc_ = 0;
    CLIPFORMAT cf_contents_ = 0;
    CLIPFORMAT cf_pref_eff_ = 0;
    CLIPFORMAT cf_perf_eff_ = 0;
    CLIPFORMAT cf_logical_perf_eff_ = 0;
};

RemoteFileDataObject* g_clipboard_remote_obj = nullptr;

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

constexpr const wchar_t* kFolderShellKey   = L"Software\\Classes\\Folder\\shell";
constexpr const wchar_t* kFolderOpenParent = L"Software\\Classes\\Folder\\shell\\open";
constexpr const wchar_t* kFolderOpenSubkey = L"Software\\Classes\\Folder\\shell\\open\\command";
constexpr const wchar_t* kRunSubkey        = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr const wchar_t* kRunValueName     = L"BlinkVolatileDefaultFM";

std::wstring CurrentExePath() {
    wchar_t buf[MAX_PATH * 4]{};
    const DWORD n = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
    return (n > 0) ? std::wstring(buf, n) : std::wstring();
}

bool WriteVolatileFolderOpenKey(const std::wstring& exe) {
    // Delete any pre-existing non-volatile "open" key first so we guarantee a pure
    // REG_OPTION_VOLATILE (RAM-only) subtree that evaporates automatically on reboot!
    RegDeleteTreeW(HKEY_CURRENT_USER, kFolderOpenParent);

    HKEY h_shell = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kFolderShellKey, 0, nullptr,
                        REG_OPTION_NON_VOLATILE, KEY_CREATE_SUB_KEY, nullptr, &h_shell, nullptr) != ERROR_SUCCESS) {
        return false;
    }

    HKEY h_open = nullptr;
    const LSTATUS r_open = RegCreateKeyExW(h_shell, L"open", 0, nullptr,
                                           REG_OPTION_VOLATILE, KEY_CREATE_SUB_KEY | KEY_WRITE,
                                           nullptr, &h_open, nullptr);
    RegCloseKey(h_shell);
    if (r_open != ERROR_SUCCESS) return false;

    HKEY h_cmd = nullptr;
    const LSTATUS r_cmd = RegCreateKeyExW(h_open, L"command", 0, nullptr,
                                          REG_OPTION_VOLATILE, KEY_WRITE,
                                          nullptr, &h_cmd, nullptr);
    RegCloseKey(h_open);
    if (r_cmd != ERROR_SUCCESS) return false;

    const std::wstring cmd = L"\"" + exe + L"\" \"%1\"";
    const DWORD cmd_bytes = static_cast<DWORD>((cmd.size() + 1) * sizeof(wchar_t));
    const LSTATUS r1 = RegSetValueExW(h_cmd, nullptr, 0, REG_SZ,
                                      reinterpret_cast<const BYTE*>(cmd.c_str()), cmd_bytes);
    const wchar_t empty_str[] = L"";
    const LSTATUS r2 = RegSetValueExW(h_cmd, L"DelegateExecute", 0, REG_SZ,
                                      reinterpret_cast<const BYTE*>(empty_str), sizeof(empty_str));
    RegCloseKey(h_cmd);
    return (r1 == ERROR_SUCCESS && r2 == ERROR_SUCCESS);
}

void UpdateAutostartRunValue(bool enable, const std::wstring& exe) {
    HKEY h_run = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRunSubkey, 0, nullptr,
                        REG_OPTION_NON_VOLATILE, KEY_SET_VALUE, nullptr, &h_run, nullptr) != ERROR_SUCCESS) {
        return;
    }
    if (enable && !exe.empty()) {
        const std::wstring val = L"\"" + exe + L"\" --register-volatile";
        const DWORD bytes = static_cast<DWORD>((val.size() + 1) * sizeof(wchar_t));
        RegSetValueExW(h_run, kRunValueName, 0, REG_SZ,
                       reinterpret_cast<const BYTE*>(val.c_str()), bytes);
    } else {
        RegDeleteValueW(h_run, kRunValueName);
    }
    RegCloseKey(h_run);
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

RemoteDragResult StartRemoteFileDragDrop(const std::vector<RemoteDragItem>& items,
                                         RemoteExpandItemsFn expand_fn,
                                         RemoteFetchToTempFn fetch_fn) {
    RemoteDragResult res;
    if (items.empty()) return res;
    auto* data_obj = new RemoteFileDataObject(items, std::move(expand_fn), std::move(fetch_fn), DROPEFFECT_COPY);
    auto* drop_src = new FileDropSource();
    DWORD effect = DROPEFFECT_NONE;
    DoDragDrop(data_obj, drop_src, DROPEFFECT_COPY | DROPEFFECT_MOVE, &effect);
    res.effect = (data_obj->PerformedDropEffect() != DROPEFFECT_NONE) ? data_obj->PerformedDropEffect() : effect;
    res.external_consumed = data_obj->ExternalConsumed();
    res.any_external_fetch_failed = data_obj->AnyExternalFetchFailed();
    drop_src->Release();
    data_obj->Release();
    return res;
}

bool SetRemoteClipboardFiles(const std::vector<RemoteDragItem>& items,
                             RemoteExpandItemsFn expand_fn,
                             RemoteFetchToTempFn fetch_fn,
                             bool is_cut) {
    if (items.empty()) return false;
    auto* data_obj = new RemoteFileDataObject(
        items, std::move(expand_fn), std::move(fetch_fn),
        is_cut ? DROPEFFECT_MOVE : DROPEFFECT_COPY);
    const HRESULT hr = OleSetClipboard(data_obj);
    if (SUCCEEDED(hr)) {
        if (g_clipboard_remote_obj) {
            g_clipboard_remote_obj->Release();
        }
        g_clipboard_remote_obj = data_obj; // retains our reference for OleIsCurrentClipboard checks
        return true;
    }
    data_obj->Release();
    return false;
}

void ClearRemoteClipboardIfOwned() {
    if (!g_clipboard_remote_obj) return;
    if (OleIsCurrentClipboard(g_clipboard_remote_obj) == S_OK) {
        OleSetClipboard(nullptr);
    }
    g_clipboard_remote_obj->Release();
    g_clipboard_remote_obj = nullptr;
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

bool SetBlinkDefaultFileManager(bool enable, bool manage_autostart, std::wstring* status_msg) {
    if (!enable) {
        const LSTATUS rc = RegDeleteTreeW(HKEY_CURRENT_USER, kFolderOpenParent);
        if (manage_autostart) UpdateAutostartRunValue(false, {});
        if (rc == ERROR_SUCCESS || rc == ERROR_FILE_NOT_FOUND) {
            SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
            if (status_msg) *status_msg = L"已还原系统默认文件资源管理器（并移除开机静默注册）";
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

    if (WriteVolatileFolderOpenKey(exe)) {
        if (manage_autostart) UpdateAutostartRunValue(true, exe);
        SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
        if (status_msg) *status_msg = L"已启用内存级默认接管（删软件重启后自动还原原生）";
        return true;
    }
    if (status_msg) *status_msg = L"写入易失性注册表键失败";
    return false;
}

bool RegisterVolatileAssocSilently() {
    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
    const std::wstring exe = CurrentExePath();
    if (exe.empty()) return false;
    if (WriteVolatileFolderOpenKey(exe)) {
        SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
        return true;
    }
    return false;
}

bool IsBlinkAutoStartEnabled() {
    HKEY h_run = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunSubkey, 0, KEY_READ, &h_run) != ERROR_SUCCESS) {
        return false;
    }
    wchar_t val[MAX_PATH * 4]{};
    DWORD bytes = sizeof(val);
    DWORD type = 0;
    const LONG rc = RegQueryValueExW(h_run, L"BlinkV2AutoStart", nullptr, &type,
                                     reinterpret_cast<BYTE*>(val), &bytes);
    RegCloseKey(h_run);
    if (rc != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ)) return false;
    return val[0] != L'\0';
}

bool SetBlinkAutoStart(bool enable, std::wstring* status_msg) {
    HKEY h_run = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRunSubkey, 0, nullptr,
                        REG_OPTION_NON_VOLATILE, KEY_SET_VALUE, nullptr, &h_run, nullptr) != ERROR_SUCCESS) {
        if (status_msg) *status_msg = L"写入开机自启注册表失败";
        return false;
    }
    bool ok = false;
    if (enable) {
        wchar_t exe_buf[MAX_PATH]{};
        GetModuleFileNameW(nullptr, exe_buf, MAX_PATH);
        const std::wstring val = L"\"" + std::wstring(exe_buf) + L"\" --minimized";
        const DWORD bytes = static_cast<DWORD>((val.size() + 1) * sizeof(wchar_t));
        ok = (RegSetValueExW(h_run, L"BlinkV2AutoStart", 0, REG_SZ,
                             reinterpret_cast<const BYTE*>(val.c_str()), bytes) == ERROR_SUCCESS);
        if (status_msg) *status_msg = ok ? L"已开启开机自启（静默驻留系统托盘）" : L"开启开机自启失败";
    } else {
        const LSTATUS rc = RegDeleteValueW(h_run, L"BlinkV2AutoStart");
        ok = (rc == ERROR_SUCCESS || rc == ERROR_FILE_NOT_FOUND);
        if (status_msg) *status_msg = ok ? L"已关闭开机自启" : L"关闭开机自启失败";
    }
    RegCloseKey(h_run);
    return ok;
}

} // namespace blink::app

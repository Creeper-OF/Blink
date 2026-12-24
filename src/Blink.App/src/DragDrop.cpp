#include "DragDrop.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <cwctype>
#include <mutex>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <unordered_set>

#ifndef FD_UNICODE
#define FD_UNICODE 0x80000000
#endif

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

std::wstring ToLowerAsciiWide(std::wstring s) {
    for (auto& ch : s) {
        ch = static_cast<wchar_t>(std::towlower(ch));
    }
    return s;
}

bool IsIllegalWinFilenameChar(wchar_t ch) {
    if (ch < 32) return true;
    switch (ch) {
        case L':':
        case L'*':
        case L'?':
        case L'"':
        case L'<':
        case L'>':
        case L'|':
            return true;
        default:
            return false;
    }
}

// Sanitizes a remote relative path into a safe Windows relative path (preserving subdirectory
// backslashes while stripping illegal Win32 characters, leading/trailing dots/spaces, and `..` segments).
std::wstring SanitizeExplorerRelPath(std::wstring s) {
    for (auto& ch : s) {
        if (ch == L'/') ch = L'\\';
    }
    std::vector<std::wstring> parts;
    size_t pos = 0;
    while (pos < s.size()) {
        while (pos < s.size() && s[pos] == L'\\') ++pos;
        if (pos >= s.size()) break;
        const size_t next = s.find(L'\\', pos);
        std::wstring seg = (next == std::wstring::npos) ? s.substr(pos) : s.substr(pos, next - pos);
        pos = (next == std::wstring::npos) ? s.size() : (next + 1);

        if (seg == L"." || seg == L"..") continue;
        for (auto& ch : seg) {
            if (IsIllegalWinFilenameChar(ch)) ch = L'_';
        }
        while (!seg.empty() && (seg.back() == L' ' || seg.back() == L'.')) {
            seg.pop_back();
        }
        if (!seg.empty()) {
            parts.push_back(std::move(seg));
        }
    }
    std::wstring out;
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) out.push_back(L'\\');
        out += parts[i];
    }
    return out;
}

std::wstring DefaultRemoteStagingRoot() {
    wchar_t temp_buf[MAX_PATH * 2]{};
    const DWORD n = GetTempPathW(static_cast<DWORD>(std::size(temp_buf)), temp_buf);
    std::wstring base = (n > 0) ? std::wstring(temp_buf, n) : L"C:\\Temp\\";
    if (!base.empty() && base.back() != L'\\') base.push_back(L'\\');
    return base + L"BlinkDragOut";
}

void EnsureParentDirectoriesExist(const std::wstring& full_file_path) {
    const size_t last_sep = full_file_path.find_last_of(L'\\');
    if (last_sep == std::wstring::npos) return;
    size_t pos = 0;
    if (full_file_path.size() >= 3 && full_file_path[1] == L':' && full_file_path[2] == L'\\') {
        pos = 3;
    }
    while (pos < last_sep) {
        const size_t next = full_file_path.find(L'\\', pos);
        const size_t end = (next == std::wstring::npos || next > last_sep) ? last_sep : next;
        const std::wstring sub = full_file_path.substr(0, end);
        if (!sub.empty()) {
            CreateDirectoryW(sub.c_str(), nullptr);
        }
        pos = end + 1;
    }
}

bool DeleteDirectoryTreeBestEffort(const std::wstring& dir_path) {
    if (dir_path.empty()) return false;
    const std::wstring pattern = dir_path + L"\\*";
    WIN32_FIND_DATAW fd{};
    HANDLE hf = FindFirstFileW(pattern.c_str(), &fd);
    if (hf != INVALID_HANDLE_VALUE) {
        do {
            if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
            const std::wstring child = dir_path + L"\\" + fd.cFileName;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
                    DeleteDirectoryTreeBestEffort(child);
                } else {
                    RemoveDirectoryW(child.c_str());
                }
            } else {
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_READONLY) {
                    SetFileAttributesW(child.c_str(), FILE_ATTRIBUTE_NORMAL);
                }
                DeleteFileW(child.c_str());
            }
        } while (FindNextFileW(hf, &fd));
        FindClose(hf);
    }
    return RemoveDirectoryW(dir_path.c_str()) != FALSE;
}

uint64_t FileTimeToUint64(const FILETIME& ft) {
    return (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | static_cast<uint64_t>(ft.dwLowDateTime);
}

bool CanExposeDirectHdropForItems(const std::vector<RemoteDragItem>& items) {
    if (items.empty() || items.size() > kMaxRemoteHdropFileCount) return false;
    uint64_t total_bytes = 0;
    for (const auto& it : items) {
        if (it.is_directory) return false;
        if (it.size_bytes > kMaxRemoteHdropTotalBytes) return false;
        if (total_bytes > kMaxRemoteHdropTotalBytes - it.size_bytes) return false;
        total_bytes += it.size_bytes;
    }
    return true;
}

bool ReadFileIntoHGlobal(const std::wstring& path, uint64_t max_bytes, HGLOBAL& out_hg) {
    out_hg = nullptr;
    HANDLE hf = CreateFileW(path.c_str(), GENERIC_READ,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf == INVALID_HANDLE_VALUE) return false;

    LARGE_INTEGER li{};
    if (!GetFileSizeEx(hf, &li) || li.QuadPart < 0 ||
        static_cast<uint64_t>(li.QuadPart) > max_bytes) {
        CloseHandle(hf);
        return false;
    }

    const size_t byte_len = static_cast<size_t>(li.QuadPart);
    // Avoid 0-byte GlobalAlloc(GMEM_MOVEABLE, 0) where GlobalLock returns nullptr on Win32;
    // 0-byte files are handled cleanly via CreateStreamOnHGlobal / TYMED_ISTREAM when possible,
    // or a 0-initialized block if caller strictly requested TYMED_HGLOBAL only.
    if (byte_len == 0) {
        CloseHandle(hf);
        return false;
    }

    HGLOBAL hg = GlobalAlloc(GMEM_MOVEABLE, byte_len);
    if (!hg) {
        CloseHandle(hf);
        return false;
    }
    auto* dst = static_cast<uint8_t*>(GlobalLock(hg));
    if (!dst) {
        GlobalFree(hg);
        CloseHandle(hf);
        return false;
    }

    size_t offset = 0;
    bool ok = true;
    while (offset < byte_len) {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(byte_len - offset, 16u * 1024u * 1024u));
        DWORD got = 0;
        if (!ReadFile(hf, dst + offset, chunk, &got, nullptr) || got == 0) {
            ok = false;
            break;
        }
        offset += got;
    }
    GlobalUnlock(hg);
    CloseHandle(hf);

    if (!ok || offset != byte_len) {
        GlobalFree(hg);
        return false;
    }
    out_hg = hg;
    return true;
}

std::vector<std::wstring> ExtractPathsFromDataObject(IDataObject* obj) {
    std::vector<std::wstring> out;
    if (!obj) return out;

    // Fast path: recognize internal Blink remote drag FIRST without triggering CF_HDROP or CFSTR_FILECONTENTS!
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

// {6F8E8B32-119D-4C0A-8F6D-B1A49D72E014} private QueryInterface marker for unit-test effect inspection
static const GUID kIidBlinkFileDataObject =
    {0x6f8e8b32, 0x119d, 0x4c0a, {0x8f, 0x6d, 0xb1, 0xa4, 0x9d, 0x72, 0xe0, 0x14}};

class FileDataObject final : public IDataObject {
public:
    explicit FileDataObject(std::vector<std::wstring> paths, bool prefer_move = false)
        : paths_(std::move(paths)),
          prefer_move_(prefer_move),
          cf_pref_eff_(static_cast<CLIPFORMAT>(GetPreferredDropEffectFormat())),
          cf_perf_eff_(static_cast<CLIPFORMAT>(GetPerformedDropEffectFormat())),
          cf_logical_perf_eff_(static_cast<CLIPFORMAT>(GetLogicalPerformedDropEffectFormat())) {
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
        if (riid == kIidBlinkFileDataObject) {
            *ppv = this;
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
        *med = {};
        const HRESULT qhr = QueryGetData(fmt);
        if (FAILED(qhr)) return qhr;
        if (prefer_move_ && fmt->cfFormat == cf_pref_eff_) {
            HGLOBAL he = GlobalAlloc(GMEM_MOVEABLE, sizeof(DWORD));
            if (!he) return E_OUTOFMEMORY;
            if (auto* p = static_cast<DWORD*>(GlobalLock(he))) {
                *p = DROPEFFECT_MOVE;
                GlobalUnlock(he);
            }
            med->tymed = TYMED_HGLOBAL;
            med->hGlobal = he;
            med->pUnkForRelease = nullptr;
            return S_OK;
        }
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
        if (fmt->dwAspect != DVASPECT_CONTENT) return DV_E_DVASPECT;
        if (fmt->lindex != -1 && fmt->lindex != 0) return DV_E_LINDEX;
        if (fmt->cfFormat == CF_HDROP) {
            return (fmt->tymed & TYMED_HGLOBAL) ? S_OK : DV_E_TYMED;
        }
        if (prefer_move_ && fmt->cfFormat == cf_pref_eff_) {
            return (fmt->tymed & TYMED_HGLOBAL) ? S_OK : DV_E_TYMED;
        }
        return DV_E_FORMATETC;
    }

    HRESULT STDMETHODCALLTYPE GetCanonicalFormatEtc(FORMATETC*, FORMATETC* out) override {
        if (!out) return E_POINTER;
        out->ptd = nullptr;
        return DATA_S_SAMEFORMATETC;
    }
    HRESULT STDMETHODCALLTYPE SetData(FORMATETC* fmt, STGMEDIUM* med, BOOL release_med) override {
        if (!fmt || !med) return E_POINTER;
        if ((fmt->cfFormat == cf_perf_eff_ || fmt->cfFormat == cf_logical_perf_eff_) &&
            med->tymed == TYMED_HGLOBAL && med->hGlobal) {
            if (const auto* p = static_cast<const DWORD*>(GlobalLock(med->hGlobal))) {
                std::lock_guard<std::mutex> lk(mu_);
                if (fmt->cfFormat == cf_perf_eff_) {
                    has_performed_effect_ = true;
                    performed_effect_ = *p;
                } else {
                    has_logical_effect_ = true;
                    logical_effect_ = *p;
                }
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
            if (prefer_move_) {
                std::vector<FORMATETC> fmts;
                fmts.push_back(fmt_);
                fmts.push_back({cf_pref_eff_, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL});
                *ppenum = new MultiFormatEnum(std::move(fmts));
            } else {
                *ppenum = new SingleFormatEnum(fmt_);
            }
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

    void ReadCapturedEffects(bool& has_perf, DWORD& perf, bool& has_log, DWORD& log) const {
        std::lock_guard<std::mutex> lk(mu_);
        has_perf = has_performed_effect_;
        perf = performed_effect_;
        has_log = has_logical_effect_;
        log = logical_effect_;
    }

private:
    std::atomic<ULONG> refs_{1};
    std::vector<std::wstring> paths_;
    bool prefer_move_ = false;
    CLIPFORMAT cf_pref_eff_ = 0;
    CLIPFORMAT cf_perf_eff_ = 0;
    CLIPFORMAT cf_logical_perf_eff_ = 0;
    FORMATETC fmt_{};
    mutable std::mutex mu_;
    bool has_performed_effect_ = false;
    bool has_logical_effect_ = false;
    DWORD performed_effect_ = DROPEFFECT_NONE;
    DWORD logical_effect_ = DROPEFFECT_NONE;
};



class RemoteFileDataObject final : public IDataObject {
public:
    RemoteFileDataObject(std::vector<RemoteDragItem> items,
                         RemoteExpandItemsFn expand_fn,
                         RemoteFetchToTempFn fetch_fn,
                         DWORD preferred_effect = DROPEFFECT_COPY,
                         std::wstring custom_staging_root = {})
        : root_items_(std::move(items)),
          expand_fn_(std::move(expand_fn)),
          fetch_fn_(std::move(fetch_fn)),
          preferred_effect_(preferred_effect),
          custom_staging_root_(std::move(custom_staging_root)),
          can_expose_hdrop_(CanExposeDirectHdropForItems(root_items_)) {
        cf_internal_ = static_cast<CLIPFORMAT>(GetBlinkRemoteDragFormat());
        cf_desc_ = static_cast<CLIPFORMAT>(GetFileDescriptorFormat());
        cf_contents_ = static_cast<CLIPFORMAT>(GetFileContentsFormat());
        cf_pref_eff_ = static_cast<CLIPFORMAT>(GetPreferredDropEffectFormat());
        cf_perf_eff_ = static_cast<CLIPFORMAT>(GetPerformedDropEffectFormat());
        cf_logical_perf_eff_ = static_cast<CLIPFORMAT>(GetLogicalPerformedDropEffectFormat());
    }

    bool ExternalConsumed() const noexcept {
        std::lock_guard<std::mutex> lk(mu_);
        return external_consumed_;
    }
    bool AnyExternalFetchFailed() const noexcept {
        std::lock_guard<std::mutex> lk(mu_);
        return any_fetch_failed_;
    }
    DWORD PerformedDropEffect() const noexcept {
        std::lock_guard<std::mutex> lk(mu_);
        return performed_effect_;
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

    HRESULT STDMETHODCALLTYPE QueryGetData(FORMATETC* fmt) override {
        if (!fmt) return E_POINTER;
        if (fmt->dwAspect != DVASPECT_CONTENT) return DV_E_DVASPECT;

        if (fmt->cfFormat == cf_internal_) {
            return (fmt->tymed & TYMED_HGLOBAL) ? S_OK : DV_E_TYMED;
        }
        if (fmt->cfFormat == CF_HDROP && can_expose_hdrop_) {
            if (fmt->lindex != -1 && fmt->lindex != 0) return DV_E_LINDEX;
            return (fmt->tymed & TYMED_HGLOBAL) ? S_OK : DV_E_TYMED;
        }
        if (fmt->cfFormat == cf_desc_ || fmt->cfFormat == cf_pref_eff_) {
            if (fmt->lindex != -1 && fmt->lindex != 0) return DV_E_LINDEX;
            return (fmt->tymed & TYMED_HGLOBAL) ? S_OK : DV_E_TYMED;
        }
        if (fmt->cfFormat == cf_contents_) {
            if ((fmt->tymed & (TYMED_ISTREAM | TYMED_HGLOBAL)) == 0) return DV_E_TYMED;
            if (fmt->lindex == -1) return S_OK;
            std::lock_guard<std::mutex> lk(mu_);
            EnsureExpandedLocked();
            if (fmt->lindex < 0 || static_cast<size_t>(fmt->lindex) >= expanded_items_.size()) {
                return DV_E_LINDEX;
            }
            const auto& it = expanded_items_[static_cast<size_t>(fmt->lindex)];
            if (it.is_directory) return DV_E_LINDEX;
            if (!(fmt->tymed & TYMED_ISTREAM) && it.size_bytes > kMaxRemoteHglobalFileBytes) {
                return DV_E_TYMED;
            }
            return S_OK;
        }
        return DV_E_FORMATETC;
    }

    HRESULT STDMETHODCALLTYPE GetData(FORMATETC* fmt, STGMEDIUM* med) override {
        if (!fmt || !med) return E_POINTER;
        *med = {};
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

        if (fmt->cfFormat == CF_HDROP && can_expose_hdrop_) {
            std::vector<std::wstring> local_paths;
            {
                std::lock_guard<std::mutex> lk(mu_);
                EnsureExpandedLocked();
                external_consumed_ = true;
                local_paths.reserve(expanded_items_.size());
                for (size_t i = 0; i < expanded_items_.size(); ++i) {
                    if (expanded_items_[i].is_directory) continue;
                    std::wstring staged;
                    if (EnsureItemStagedLocked(i, staged) && !staged.empty()) {
                        local_paths.push_back(std::move(staged));
                    }
                }
            }
            if (local_paths.empty()) return E_FAIL;
            HGLOBAL hg = BuildHdropGlobal(local_paths);
            if (!hg) return E_OUTOFMEMORY;
            med->tymed = TYMED_HGLOBAL;
            med->hGlobal = hg;
            med->pUnkForRelease = nullptr;
            return S_OK;
        }

        if (fmt->cfFormat == cf_desc_) {
            std::lock_guard<std::mutex> lk(mu_);
            EnsureExpandedLocked();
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
                fd.dwFlags = FD_UNICODE | FD_ATTRIBUTES | FD_PROGRESSUI;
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
            std::wstring staged_file;
            {
                std::lock_guard<std::mutex> lk(mu_);
                EnsureExpandedLocked();
                external_consumed_ = true;
                const LONG idx = (fmt->lindex < 0) ? 0 : fmt->lindex;
                if (idx < 0 || static_cast<size_t>(idx) >= expanded_items_.size()) return DV_E_LINDEX;
                if (expanded_items_[static_cast<size_t>(idx)].is_directory) return DV_E_LINDEX;
                if (!EnsureItemStagedLocked(static_cast<size_t>(idx), staged_file) || staged_file.empty()) {
                    return E_FAIL;
                }
            }

            // Prefer atomic in-memory TYMED_HGLOBAL when accepted by the drop target and <= 64 MB:
            // eliminates cross-apartment IStream COM RPC marshaling issues when Chromium marshals
            // IDataObject to background MTA ThreadPool workers (GetVirtualFilesAsTempFiles) and
            // avoids Chromium 0-byte virtual file drops on TYMED_ISTREAM-only data objects!
            if (fmt->tymed & TYMED_HGLOBAL) {
                HGLOBAL hg = nullptr;
                if (ReadFileIntoHGlobal(staged_file, kMaxRemoteHglobalFileBytes, hg) && hg) {
                    med->tymed = TYMED_HGLOBAL;
                    med->hGlobal = hg;
                    med->pUnkForRelease = nullptr;
                    return S_OK;
                }
                // Handle empty (0-byte) file when caller strictly asked ONLY for TYMED_HGLOBAL
                if (!(fmt->tymed & TYMED_ISTREAM)) {
                    HANDLE hf = CreateFileW(staged_file.c_str(), GENERIC_READ,
                                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
                    LARGE_INTEGER li{};
                    const bool is_empty = (hf != INVALID_HANDLE_VALUE && GetFileSizeEx(hf, &li) && li.QuadPart == 0);
                    if (hf != INVALID_HANDLE_VALUE) CloseHandle(hf);
                    if (is_empty) {
                        HGLOBAL zero_hg = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, 0);
                        if (!zero_hg) return E_OUTOFMEMORY;
                        med->tymed = TYMED_HGLOBAL;
                        med->hGlobal = zero_hg;
                        med->pUnkForRelease = nullptr;
                        return S_OK;
                    }
                    return DV_E_TYMED;
                }
            }

            if (fmt->tymed & TYMED_ISTREAM) {
                IStream* stm = nullptr;
                const HRESULT shr = SHCreateStreamOnFileEx(
                    staged_file.c_str(),
                    STGM_READ | STGM_SHARE_DENY_WRITE,
                    FILE_ATTRIBUTE_NORMAL,
                    FALSE,
                    nullptr,
                    &stm);
                if (FAILED(shr) || !stm) {
                    return FAILED(shr) ? shr : E_FAIL;
                }
                med->tymed = TYMED_ISTREAM;
                med->pstm = stm;
                med->pUnkForRelease = nullptr;
                return S_OK;
            }
            return DV_E_TYMED;
        }
        return DV_E_FORMATETC;
    }

    HRESULT STDMETHODCALLTYPE GetDataHere(FORMATETC*, STGMEDIUM*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetCanonicalFormatEtc(FORMATETC*, FORMATETC* out) override {
        if (!out) return E_POINTER;
        out->ptd = nullptr;
        return DATA_S_SAMEFORMATETC;
    }
    HRESULT STDMETHODCALLTYPE SetData(FORMATETC* fmt, STGMEDIUM* med, BOOL release_med) override {
        if (!fmt || !med) return E_POINTER;
        if ((fmt->cfFormat == cf_perf_eff_ || fmt->cfFormat == cf_logical_perf_eff_) &&
            med->tymed == TYMED_HGLOBAL && med->hGlobal) {
            if (const auto* p = static_cast<const DWORD*>(GlobalLock(med->hGlobal))) {
                std::lock_guard<std::mutex> lk(mu_);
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
            fmts.reserve(5);
            fmts.push_back({cf_internal_, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL});
            if (can_expose_hdrop_) {
                fmts.push_back({static_cast<CLIPFORMAT>(CF_HDROP), nullptr, DVASPECT_CONTENT, -1, static_cast<DWORD>(TYMED_HGLOBAL)});
            }
            fmts.push_back({cf_desc_, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL});
            fmts.push_back({cf_contents_, nullptr, DVASPECT_CONTENT, -1, static_cast<DWORD>(TYMED_HGLOBAL | TYMED_ISTREAM)});
            fmts.push_back({cf_pref_eff_, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL});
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
    void EnsureExpandedLocked() {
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

        std::unordered_set<std::wstring> used_rel_lower;
        for (auto& it : raw) {
            std::wstring rel = SanitizeExplorerRelPath(std::move(it.name));
            if (rel.empty()) continue;

            if (!it.is_directory) {
                std::wstring candidate = rel;
                std::wstring low = ToLowerAsciiWide(candidate);
                if (used_rel_lower.find(low) != used_rel_lower.end()) {
                    const size_t sep = rel.find_last_of(L'\\');
                    const std::wstring dir_prefix = (sep == std::wstring::npos) ? L"" : rel.substr(0, sep + 1);
                    const std::wstring leaf = (sep == std::wstring::npos) ? rel : rel.substr(sep + 1);
                    const size_t dot = leaf.find_last_of(L'.');
                    const std::wstring stem = (dot != std::wstring::npos && dot > 0) ? leaf.substr(0, dot) : leaf;
                    const std::wstring ext = (dot != std::wstring::npos && dot > 0) ? leaf.substr(dot) : L"";
                    for (int n = 2; n < 10000; ++n) {
                        candidate = dir_prefix + stem + L" (" + std::to_wstring(n) + L")" + ext;
                        low = ToLowerAsciiWide(candidate);
                        if (used_rel_lower.find(low) == used_rel_lower.end()) break;
                    }
                }
                used_rel_lower.insert(std::move(low));
                rel = std::move(candidate);
            }

            it.name = std::move(rel);
            expanded_items_.push_back(std::move(it));
        }

        staged_paths_.assign(expanded_items_.size(), {});
        stage_attempted_.assign(expanded_items_.size(), 0);
        stage_ok_.assign(expanded_items_.size(), 0);
    }

    bool EnsureStagingSessionDirLocked() {
        if (!staging_dir_.empty()) return true;
        const std::wstring root = custom_staging_root_.empty() ? DefaultRemoteStagingRoot() : custom_staging_root_;
        CreateDirectoryW(root.c_str(), nullptr);

        // Best-effort sweep of expired (>2h) staging folders before creating a new session folder
        PruneStaleRemoteDragStagingDirs(kRemoteStagingRetentionMs, root);

        static std::atomic<uint64_t> seq{0};
        const uint64_t id = ++seq;
        const std::wstring session = root + L"\\s_" +
                                     std::to_wstring(GetCurrentProcessId()) + L"_" +
                                     std::to_wstring(GetTickCount64()) + L"_" +
                                     std::to_wstring(id);
        if (!CreateDirectoryW(session.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) {
            return false;
        }
        staging_dir_ = session;
        return true;
    }

    bool EnsureItemStagedLocked(size_t idx, std::wstring& out_path) {
        out_path.clear();
        if (idx >= expanded_items_.size() || expanded_items_[idx].is_directory) return false;

        if (stage_attempted_[idx]) {
            if (stage_ok_[idx] && !staged_paths_[idx].empty() &&
                GetFileAttributesW(staged_paths_[idx].c_str()) != INVALID_FILE_ATTRIBUTES) {
                out_path = staged_paths_[idx];
                return true;
            }
            if (!stage_ok_[idx]) {
                return false;
            }
        }

        stage_attempted_[idx] = 1;
        if (!fetch_fn_ || !EnsureStagingSessionDirLocked()) {
            any_fetch_failed_ = true;
            stage_ok_[idx] = 0;
            return false;
        }

        const std::wstring final_path = staging_dir_ + L"\\" + expanded_items_[idx].name;
        EnsureParentDirectoriesExist(final_path);

        const std::wstring part_path = final_path + L".blinkpart";
        DeleteFileW(part_path.c_str());

        if (!fetch_fn_(expanded_items_[idx], part_path)) {
            DeleteFileW(part_path.c_str());
            any_fetch_failed_ = true;
            stage_ok_[idx] = 0;
            return false;
        }

        if (!MoveFileExW(part_path.c_str(), final_path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            DeleteFileW(part_path.c_str());
            any_fetch_failed_ = true;
            stage_ok_[idx] = 0;
            return false;
        }

        staged_paths_[idx] = final_path;
        stage_ok_[idx] = 1;
        out_path = final_path;
        return true;
    }

    std::atomic<ULONG> refs_{1};
    mutable std::mutex mu_;
    std::vector<RemoteDragItem> root_items_;
    std::vector<RemoteDragItem> expanded_items_;
    std::vector<std::wstring> staged_paths_;
    std::vector<uint8_t> stage_attempted_;
    std::vector<uint8_t> stage_ok_;
    std::wstring custom_staging_root_;
    std::wstring staging_dir_;
    bool expanded_ = false;
    bool external_consumed_ = false;
    bool any_fetch_failed_ = false;
    RemoteExpandItemsFn expand_fn_;
    RemoteFetchToTempFn fetch_fn_;
    DWORD preferred_effect_ = DROPEFFECT_COPY;
    DWORD performed_effect_ = DROPEFFECT_NONE;
    bool can_expose_hdrop_ = false;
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

constexpr const wchar_t* kFolderShellKey        = L"Software\\Classes\\Folder\\shell";
constexpr const wchar_t* kFolderOpenParent      = L"Software\\Classes\\Folder\\shell\\open";
constexpr const wchar_t* kFolderOpenSubkey      = L"Software\\Classes\\Folder\\shell\\open\\command";
constexpr const wchar_t* kRunSubkey             = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr const wchar_t* kStartupApprovedSubkey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run";
constexpr const wchar_t* kRunValueName          = L"BlinkVolatileDefaultFM";
constexpr const wchar_t* kAutoStartValueName    = L"BlinkV2AutoStart";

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

std::wstring ReadRegistryStringValue(HKEY root, const std::wstring& subkey, const wchar_t* value_name) {
    HKEY hk = nullptr;
    if (RegOpenKeyExW(root, subkey.c_str(), 0, KEY_READ, &hk) != ERROR_SUCCESS) {
        return {};
    }
    DWORD type = 0;
    DWORD bytes = 0;
    LONG rc = RegQueryValueExW(hk, value_name, nullptr, &type, nullptr, &bytes);
    if (rc != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ) || bytes < sizeof(wchar_t)) {
        RegCloseKey(hk);
        return {};
    }
    std::wstring buf(bytes / sizeof(wchar_t) + 1, L'\0');
    rc = RegQueryValueExW(hk, value_name, nullptr, &type, reinterpret_cast<BYTE*>(buf.data()), &bytes);
    RegCloseKey(hk);
    if (rc != ERROR_SUCCESS) return {};
    const size_t nul = buf.find(L'\0');
    if (nul != std::wstring::npos) buf.resize(nul);
    return buf;
}

bool IsStartupApprovedForValueAt(const std::wstring& approved_subkey, const wchar_t* value_name) {
    if (approved_subkey.empty()) return true;
    HKEY hk = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, approved_subkey.c_str(), 0, KEY_READ, &hk) != ERROR_SUCCESS) {
        return true; // Key absent -> approved by default
    }
    DWORD type = 0;
    uint8_t blob[64]{};
    DWORD bytes = sizeof(blob);
    const LONG rc = RegQueryValueExW(hk, value_name, nullptr, &type, blob, &bytes);
    RegCloseKey(hk);
    if (rc != ERROR_SUCCESS) return true; // Value absent -> approved
    if (type != REG_BINARY) return true;
    return IsStartupApprovedBinaryBlobEnabled(blob, bytes);
}

void EnsureStartupApprovedEnabledAt(const std::wstring& approved_subkey, const wchar_t* value_name) {
    if (approved_subkey.empty()) return;
    HKEY hk = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, approved_subkey.c_str(), 0, KEY_READ | KEY_SET_VALUE, &hk) != ERROR_SUCCESS) {
        return; // No StartupApproved key -> nothing blocking startup
    }
    DWORD type = 0;
    uint8_t blob[64]{};
    DWORD bytes = sizeof(blob);
    const LONG rc = RegQueryValueExW(hk, value_name, nullptr, &type, blob, &bytes);
    if (rc == ERROR_SUCCESS && type == REG_BINARY && !IsStartupApprovedBinaryBlobEnabled(blob, bytes)) {
        // Windows 10/11 standard 12-byte enabled StartupApproved record (0x02 followed by 11 zero bytes)
        static constexpr uint8_t kEnabledRecord[12] = {0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
        if (RegSetValueExW(hk, value_name, 0, REG_BINARY, kEnabledRecord, sizeof(kEnabledRecord)) != ERROR_SUCCESS) {
            RegDeleteValueW(hk, value_name);
        }
    }
    RegCloseKey(hk);
}

void DeleteStartupApprovedValueAt(const std::wstring& approved_subkey, const wchar_t* value_name) {
    if (approved_subkey.empty()) return;
    HKEY hk = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, approved_subkey.c_str(), 0, KEY_SET_VALUE, &hk) == ERROR_SUCCESS) {
        RegDeleteValueW(hk, value_name);
        RegCloseKey(hk);
    }
}

bool DoesLocalExeFileExist(const std::wstring& raw_path) {
    if (raw_path.empty()) return false;
    std::wstring p = raw_path;
    if (p.size() >= MAX_PATH && !p.starts_with(L"\\\\?\\")) {
        p = p.starts_with(L"\\\\") ? (L"\\\\?\\UNC\\" + p.substr(2)) : (L"\\\\?\\" + p);
    }
    const DWORD attr = GetFileAttributesW(p.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

void UpdateVolatileDefaultFmRunValueAt(bool enable,
                                       const std::wstring& exe,
                                       const std::wstring& run_subkey,
                                       const std::wstring& approved_subkey) {
    HKEY h_run = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, run_subkey.c_str(), 0, nullptr,
                        REG_OPTION_NON_VOLATILE, KEY_SET_VALUE, nullptr, &h_run, nullptr) != ERROR_SUCCESS) {
        return;
    }
    if (enable && !exe.empty()) {
        const std::wstring val = L"\"" + exe + L"\" --register-volatile";
        const DWORD bytes = static_cast<DWORD>((val.size() + 1) * sizeof(wchar_t));
        RegSetValueExW(h_run, kRunValueName, 0, REG_SZ,
                       reinterpret_cast<const BYTE*>(val.c_str()), bytes);
        EnsureStartupApprovedEnabledAt(approved_subkey, kRunValueName);
    } else {
        RegDeleteValueW(h_run, kRunValueName);
        DeleteStartupApprovedValueAt(approved_subkey, kRunValueName);
    }
    RegCloseKey(h_run);
}

} // namespace

FileDragOutcome StartFileDragDropEx(const std::vector<std::wstring>& paths, bool prefer_move) {
    FileDragOutcome out;
    if (paths.empty()) return out;
    auto* data_obj = new FileDataObject(paths, prefer_move);
    auto* drop_src = new FileDropSource();
    DWORD effect = DROPEFFECT_NONE;
    out.hr = DoDragDrop(data_obj, drop_src, DROPEFFECT_COPY | DROPEFFECT_MOVE, &effect);
    out.drop_effect = effect;
    data_obj->ReadCapturedEffects(out.has_performed_effect, out.performed_effect,
                                  out.has_logical_effect, out.logical_effect);
    drop_src->Release();
    data_obj->Release();
    return out;
}

DWORD StartFileDragDrop(const std::vector<std::wstring>& paths) {
    const auto out = StartFileDragDropEx(paths, false);
    if (out.has_performed_effect && out.performed_effect != DROPEFFECT_NONE) {
        return out.performed_effect;
    }
    return out.drop_effect;
}

IDataObject* CreateLocalFileDataObject(const std::vector<std::wstring>& paths, bool prefer_move) {
    return new FileDataObject(paths, prefer_move);
}

bool QueryLocalFileDataObjectEffects(IDataObject* obj,
                                     bool& out_has_performed,
                                     DWORD& out_performed_effect,
                                     bool& out_has_logical,
                                     DWORD& out_logical_effect) {
    out_has_performed = false;
    out_performed_effect = DROPEFFECT_NONE;
    out_has_logical = false;
    out_logical_effect = DROPEFFECT_NONE;
    if (!obj) return false;
    FileDataObject* fdo = nullptr;
    if (FAILED(obj->QueryInterface(kIidBlinkFileDataObject, reinterpret_cast<void**>(&fdo))) || !fdo) {
        return false;
    }
    fdo->ReadCapturedEffects(out_has_performed, out_performed_effect,
                             out_has_logical, out_logical_effect);
    fdo->Release();
    return true;
}

IDataObject* CreateRemoteFileDataObject(const std::vector<RemoteDragItem>& items,
                                        RemoteExpandItemsFn expand_fn,
                                        RemoteFetchToTempFn fetch_fn,
                                        DWORD preferred_effect,
                                        const std::wstring& custom_staging_root) {
    return new RemoteFileDataObject(items, std::move(expand_fn), std::move(fetch_fn),
                                    preferred_effect, custom_staging_root);
}

size_t PruneStaleRemoteDragStagingDirs(uint64_t max_age_ms,
                                       const std::wstring& custom_staging_root) {
    const std::wstring root = custom_staging_root.empty() ? DefaultRemoteStagingRoot() : custom_staging_root;
    if (root.empty() || GetFileAttributesW(root.c_str()) == INVALID_FILE_ATTRIBUTES) {
        return 0;
    }

    FILETIME now_ft{};
    GetSystemTimeAsFileTime(&now_ft);
    const uint64_t now_100ns = FileTimeToUint64(now_ft);
    const uint64_t age_100ns = max_age_ms * 10000ULL;

    size_t removed = 0;
    const std::wstring pattern = root + L"\\*";
    WIN32_FIND_DATAW fd{};
    HANDLE hf = FindFirstFileW(pattern.c_str(), &fd);
    if (hf == INVALID_HANDLE_VALUE) return 0;

    do {
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        const std::wstring child = root + L"\\" + fd.cFileName;
        const uint64_t created_100ns = FileTimeToUint64(fd.ftCreationTime);
        const bool expired = (max_age_ms == 0) ||
                             (now_100ns >= created_100ns && (now_100ns - created_100ns) >= age_100ns);
        if (!expired) continue;

        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (wcsncmp(fd.cFileName, L"s_", 2) == 0) {
                if (DeleteDirectoryTreeBestEffort(child)) ++removed;
            }
        } else if (wcsncmp(fd.cFileName, L"d_", 2) == 0) {
            if (DeleteFileW(child.c_str())) ++removed;
        }
    } while (FindNextFileW(hf, &fd));

    FindClose(hf);
    return removed;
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

std::wstring ExtractExecutableFromRunCommand(const std::wstring& cmd_line) {
    std::wstring s = cmd_line;
    while (!s.empty() && (s.front() == L' ' || s.front() == L'\t')) s.erase(s.begin());
    if (s.empty()) return {};
    if (s.front() == L'"') {
        const size_t q2 = s.find(L'"', 1);
        if (q2 != std::wstring::npos && q2 > 1) {
            return s.substr(1, q2 - 1);
        }
        return s.substr(1);
    }
    const std::wstring low = ToLowerAsciiWide(s);
    const size_t exe_pos = low.find(L".exe");
    if (exe_pos != std::wstring::npos) {
        const size_t end = exe_pos + 4;
        if (end == s.size() || s[end] == L' ' || s[end] == L'\t') {
            return s.substr(0, end);
        }
    }
    const size_t sp = s.find_first_of(L" \t");
    return (sp == std::wstring::npos) ? s : s.substr(0, sp);
}

bool IsStartupApprovedBinaryBlobEnabled(const uint8_t* data, size_t len) noexcept {
    if (!data || len == 0) return true;
    // Windows 10 / 11 Explorer StartupApproved\Run format:
    // Byte 0 even (0x02, 0x06, 0x00) => Enabled; Byte 0 odd (0x01, 0x03, 0x05, 0x07) => Disabled in Task Manager / Settings.
    return (data[0] & 0x01u) == 0;
}

bool IsBlinkDefaultFileManager() {
    const std::wstring cmd = ReadRegistryStringValue(HKEY_CURRENT_USER, kFolderOpenSubkey, nullptr);
    if (cmd.empty()) return false;
    const std::wstring exe = ExtractExecutableFromRunCommand(cmd);
    const std::wstring low = ToLowerAsciiWide(exe.empty() ? cmd : exe);
    if (low.find(L"blink") == std::wstring::npos) return false;
    return exe.empty() || DoesLocalExeFileExist(exe);
}

bool HasVolatileDefaultFmRunEntry() {
    const std::wstring cmd = ReadRegistryStringValue(HKEY_CURRENT_USER, kRunSubkey, kRunValueName);
    return !cmd.empty() && IsStartupApprovedForValueAt(kStartupApprovedSubkey, kRunValueName);
}

bool SetBlinkDefaultFileManagerForExe(bool enable, const std::wstring& target_exe_path,
                                      bool manage_autostart, std::wstring* status_msg) {
    if (!enable) {
        const LSTATUS rc = RegDeleteTreeW(HKEY_CURRENT_USER, kFolderOpenParent);
        if (manage_autostart) {
            UpdateVolatileDefaultFmRunValueAt(false, {}, kRunSubkey, kStartupApprovedSubkey);
        }
        if (rc == ERROR_SUCCESS || rc == ERROR_FILE_NOT_FOUND) {
            SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
            if (status_msg) *status_msg = L"已还原系统默认文件资源管理器";
            return true;
        }
        if (status_msg) *status_msg = L"还原默认文件管理器失败";
        return false;
    }

    const std::wstring exe = target_exe_path.empty() ? CurrentExePath() : target_exe_path;
    if (exe.empty()) {
        if (status_msg) *status_msg = L"无法获取 Blink.exe 路径";
        return false;
    }

    if (WriteVolatileFolderOpenKey(exe)) {
        if (manage_autostart) {
            // Single-entry consolidation: if full tray Auto-Start (BlinkV2AutoStart) is already enabled,
            // Blink --minimized restores the volatile folder key at logon, so keep Run free of duplicate Blink entries!
            const bool tray_autostart_on = IsBlinkAutoStartEnabledAt(kRunSubkey, kStartupApprovedSubkey, false);
            UpdateVolatileDefaultFmRunValueAt(!tray_autostart_on, exe, kRunSubkey, kStartupApprovedSubkey);
        }
        SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
        if (status_msg) *status_msg = L"已启用内存级默认接管（删软件重启后自动还原原生）";
        return true;
    }
    if (status_msg) *status_msg = L"写入易失性注册表键失败";
    return false;
}

bool SetBlinkDefaultFileManager(bool enable, bool manage_autostart, std::wstring* status_msg) {
    return SetBlinkDefaultFileManagerForExe(enable, CurrentExePath(), manage_autostart, status_msg);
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

bool IsBlinkAutoStartEnabledAt(const std::wstring& run_subkey,
                               const std::wstring& approved_subkey,
                               bool require_existing_target) {
    const std::wstring cmd = ReadRegistryStringValue(HKEY_CURRENT_USER, run_subkey, kAutoStartValueName);
    if (cmd.empty()) return false;
    if (!IsStartupApprovedForValueAt(approved_subkey, kAutoStartValueName)) {
        return false; // Disabled via Windows Task Manager / Startup Settings
    }
    if (require_existing_target) {
        const std::wstring exe = ExtractExecutableFromRunCommand(cmd);
        if (exe.empty() || !DoesLocalExeFileExist(exe)) {
            return false;
        }
    }
    return true;
}

bool SetBlinkAutoStartForExeAt(bool enable,
                               const std::wstring& target_exe_path,
                               bool restore_volatile_run_if_disabled,
                               const std::wstring& run_subkey,
                               const std::wstring& approved_subkey,
                               std::wstring* status_msg) {
    HKEY h_run = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, run_subkey.c_str(), 0, nullptr,
                        REG_OPTION_NON_VOLATILE, KEY_SET_VALUE, nullptr, &h_run, nullptr) != ERROR_SUCCESS) {
        if (status_msg) *status_msg = L"写入开机自启注册表失败";
        return false;
    }

    const std::wstring exe = target_exe_path.empty() ? CurrentExePath() : target_exe_path;
    bool ok = false;
    if (enable) {
        if (exe.empty()) {
            RegCloseKey(h_run);
            if (status_msg) *status_msg = L"无法获取当前程序路径";
            return false;
        }
        const std::wstring val = L"\"" + exe + L"\" --minimized";
        const DWORD bytes = static_cast<DWORD>((val.size() + 1) * sizeof(wchar_t));
        ok = (RegSetValueExW(h_run, kAutoStartValueName, 0, REG_SZ,
                             reinterpret_cast<const BYTE*>(val.c_str()), bytes) == ERROR_SUCCESS);
        RegCloseKey(h_run);
        if (ok) {
            EnsureStartupApprovedEnabledAt(approved_subkey, kAutoStartValueName);
            // Consolidate duplicate Task Manager startup rows: Blink --minimized handles volatile Default FM at logon!
            UpdateVolatileDefaultFmRunValueAt(false, {}, run_subkey, approved_subkey);
        }
        if (status_msg) *status_msg = ok ? L"已开启开机自启（静默驻留系统托盘）" : L"开启开机自启失败";
    } else {
        const LSTATUS rc = RegDeleteValueW(h_run, kAutoStartValueName);
        RegCloseKey(h_run);
        DeleteStartupApprovedValueAt(approved_subkey, kAutoStartValueName);
        ok = (rc == ERROR_SUCCESS || rc == ERROR_FILE_NOT_FOUND);
        if (ok && restore_volatile_run_if_disabled && !exe.empty()) {
            // User turned off resident tray auto-start while keeping Default File Manager ON:
            // restore the lightweight 3ms `--register-volatile` logon helper so Default FM still survives reboots.
            UpdateVolatileDefaultFmRunValueAt(true, exe, run_subkey, approved_subkey);
        }
        if (status_msg) *status_msg = ok ? L"已关闭开机自启" : L"关闭开机自启失败";
    }
    return ok;
}

void SyncAndHealBlinkStartupRegistrationsAt(bool prefer_default_fm,
                                            const std::wstring& current_exe_path,
                                            const std::wstring& run_subkey,
                                            const std::wstring& approved_subkey,
                                            bool refresh_live_volatile_assoc) {
    const std::wstring exe = current_exe_path.empty() ? CurrentExePath() : current_exe_path;
    if (exe.empty()) return;

    // 1. Auto-heal BlinkV2AutoStart if it exists and is approved in Task Manager, but points to an
    //    old versioned filename (e.g. Blink-2.9.15-....exe) or a relocated directory!
    const std::wstring auto_cmd = ReadRegistryStringValue(HKEY_CURRENT_USER, run_subkey, kAutoStartValueName);
    const bool auto_approved = !auto_cmd.empty() && IsStartupApprovedForValueAt(approved_subkey, kAutoStartValueName);
    if (auto_approved) {
        const std::wstring expected_cmd = L"\"" + exe + L"\" --minimized";
        if (_wcsicmp(auto_cmd.c_str(), expected_cmd.c_str()) != 0) {
            SetBlinkAutoStartForExeAt(true, exe, prefer_default_fm, run_subkey, approved_subkey, nullptr);
        } else {
            // Still remove any legacy duplicate BlinkVolatileDefaultFM row when BlinkV2AutoStart is active
            if (!ReadRegistryStringValue(HKEY_CURRENT_USER, run_subkey, kRunValueName).empty()) {
                UpdateVolatileDefaultFmRunValueAt(false, {}, run_subkey, approved_subkey);
            }
        }
    }

    // 2. Restore / self-heal volatile Default File Manager association (essential when booting via `--minimized`
    //    without a separate `--register-volatile` Run entry, or after switching to a newer versioned Blink-*.exe!)
    if (prefer_default_fm) {
        if (refresh_live_volatile_assoc) {
            const std::wstring cur_open_cmd = ReadRegistryStringValue(HKEY_CURRENT_USER, kFolderOpenSubkey, nullptr);
            const std::wstring expected_open_cmd = L"\"" + exe + L"\" \"%1\"";
            if (_wcsicmp(cur_open_cmd.c_str(), expected_open_cmd.c_str()) != 0) {
                if (WriteVolatileFolderOpenKey(exe)) {
                    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
                }
            }
        }
        if (!auto_approved) {
            const std::wstring vol_cmd = ReadRegistryStringValue(HKEY_CURRENT_USER, run_subkey, kRunValueName);
            const bool vol_disabled_by_user = !vol_cmd.empty() && !IsStartupApprovedForValueAt(approved_subkey, kRunValueName);
            if (!vol_disabled_by_user) {
                const std::wstring expected_vol_cmd = L"\"" + exe + L"\" --register-volatile";
                if (_wcsicmp(vol_cmd.c_str(), expected_vol_cmd.c_str()) != 0) {
                    UpdateVolatileDefaultFmRunValueAt(true, exe, run_subkey, approved_subkey);
                }
            }
        }
    }
}

bool IsBlinkAutoStartEnabled() {
    return IsBlinkAutoStartEnabledAt(kRunSubkey, kStartupApprovedSubkey, true);
}

bool SetBlinkAutoStart(bool enable, std::wstring* status_msg, bool restore_volatile_run_if_disabled) {
    return SetBlinkAutoStartForExeAt(enable, CurrentExePath(), restore_volatile_run_if_disabled,
                                     kRunSubkey, kStartupApprovedSubkey, status_msg);
}

bool SetBlinkAutoStartForExe(bool enable, const std::wstring& target_exe_path,
                             bool restore_volatile_run_if_disabled, std::wstring* status_msg) {
    return SetBlinkAutoStartForExeAt(enable, target_exe_path, restore_volatile_run_if_disabled,
                                     kRunSubkey, kStartupApprovedSubkey, status_msg);
}

void SyncAndHealBlinkStartupRegistrations(bool prefer_default_fm) {
    SyncAndHealBlinkStartupRegistrationsAt(prefer_default_fm, CurrentExePath(),
                                           kRunSubkey, kStartupApprovedSubkey, true);
}

} // namespace blink::app

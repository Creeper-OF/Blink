#include "Blink/UI/IconPainter.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mfapi.h>
#include <mutex>
#include <shobjidl.h>
#include <thread>
#include <unordered_map>
#include <vector>

namespace blink::ui {

namespace detail {
bool LoadDiskThumb(const std::wstring& key, uint32_t& out_w, uint32_t& out_h, std::vector<uint8_t>& out_bgra);
void SaveDiskThumb(const std::wstring& key, uint32_t w, uint32_t h, const std::vector<uint8_t>& bgra);
} // namespace detail

namespace {

enum class ThumbState : uint8_t {
    Pending = 0,
    Ready,
    Failed
};

struct ThumbEntry {
    ThumbState state = ThumbState::Pending;
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<uint8_t> bgra;
    ComPtr<ID2D1Bitmap1> bmp;
    uint64_t lru_tick = 0;
};

struct ThumbJob {
    std::wstring key;
    std::wstring path;
    core::FileCategory category = core::FileCategory::Generic;
    bool cloud_offline = false;
    bool is_folder_cover = false;
};

std::wstring FindNewestMediaInFolder(const std::wstring& folder_path, core::FileCategory& out_cat) {
    if (folder_path.empty()) return {};
    const std::wstring pat = folder_path.ends_with(L"\\") ? (folder_path + L"*") : (folder_path + L"\\*");
    WIN32_FIND_DATAW fd{};
    HANDLE hf = FindFirstFileExW(pat.c_str(), FindExInfoBasic, &fd,
                                 FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (hf == INVALID_HANDLE_VALUE) return {};

    std::wstring best_path;
    uint64_t best_ft = 0;
    core::FileCategory best_cat = core::FileCategory::Generic;
    int scanned = 0;

    do {
        if (++scanned > 64) break;
        if (fd.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) continue;
        if (fd.dwFileAttributes & (0x00001000u | 0x00400000u)) continue;

        const std::wstring name(fd.cFileName);
        const size_t dot = name.find_last_of(L'.');
        if (dot == std::wstring::npos || dot + 1 >= name.size()) continue;
        const std::wstring ext = core::ToLowerFast(name.substr(dot + 1));
        const auto cat = core::ClassifyExtension(ext, false);
        if (cat != core::FileCategory::Image && cat != core::FileCategory::Video) continue;

        const uint64_t ft = (static_cast<uint64_t>(fd.ftLastWriteTime.dwHighDateTime) << 32) |
                            fd.ftLastWriteTime.dwLowDateTime;
        if (best_path.empty() || ft > best_ft) {
            best_ft = ft;
            best_cat = cat;
            best_path = folder_path.ends_with(L"\\") ? (folder_path + name) : (folder_path + L"\\" + name);
        }
    } while (FindNextFileW(hf, &fd));

    FindClose(hf);
    out_cat = best_cat;
    return best_path;
}

struct RemoteThumbJob {
    std::wstring key;
    RemoteThumbJobFn fn;
};

struct ThumbCacheState {
    std::mutex mtx;
    std::condition_variable cv;
    std::condition_variable remote_cv;
    std::unordered_map<std::wstring, ThumbEntry> entries;
    std::deque<ThumbJob> queue;
    std::deque<RemoteThumbJob> remote_queue;
    std::thread worker;
    std::thread remote_worker;
    bool running = false;
    bool stop = false;
    HWND notify_hwnd = nullptr;
    UINT notify_msg = 0;
    ID2D1DeviceContext* last_dc = nullptr;
    uint64_t tick_counter = 0;
};

ThumbCacheState& State() {
    static ThumbCacheState s;
    return s;
}

std::wstring ToLowerKey(const std::wstring& s) {
    std::wstring out = s;
    for (wchar_t& ch : out) {
        if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch - L'A' + L'a');
    }
    return out;
}

bool ExtractBitmapToBgra(HBITMAP hbmp, uint32_t& out_w, uint32_t& out_h, std::vector<uint8_t>& out_bgra) {
    BITMAP bm{};
    if (!GetObjectW(hbmp, sizeof(bm), &bm) || bm.bmWidth <= 0 || bm.bmHeight <= 0) return false;
    const uint32_t w = static_cast<uint32_t>(bm.bmWidth);
    const uint32_t h = static_cast<uint32_t>(bm.bmHeight);

    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = static_cast<LONG>(w);
    bi.bmiHeader.biHeight = -static_cast<LONG>(h); // top-down
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    out_bgra.resize(static_cast<size_t>(w) * h * 4);
    HDC hdc = GetDC(nullptr);
    const int lines = GetDIBits(hdc, hbmp, 0, h, out_bgra.data(), &bi, DIB_RGB_COLORS);
    ReleaseDC(nullptr, hdc);
    if (lines == 0) {
        out_bgra.clear();
        return false;
    }

    // Video thumbnail handlers (Media Foundation / Explorer thumbcache) frequently return
    // 32-bit RGB DIBs with alpha=0 on every pixel. Detect and normalize to premultiplied BGRA.
    bool any_alpha = false;
    bool needs_premul = false;
    for (size_t i = 0; i < out_bgra.size(); i += 4) {
        const uint8_t a = out_bgra[i + 3];
        if (a != 0) {
            any_alpha = true;
            if (out_bgra[i] > a || out_bgra[i + 1] > a || out_bgra[i + 2] > a) {
                needs_premul = true;
            }
        }
    }
    if (!any_alpha) {
        for (size_t i = 3; i < out_bgra.size(); i += 4) {
            out_bgra[i] = 255;
        }
    } else if (needs_premul) {
        for (size_t i = 0; i < out_bgra.size(); i += 4) {
            const uint32_t a = out_bgra[i + 3];
            out_bgra[i] = static_cast<uint8_t>((out_bgra[i] * a + 127) / 255);
            out_bgra[i + 1] = static_cast<uint8_t>((out_bgra[i + 1] * a + 127) / 255);
            out_bgra[i + 2] = static_cast<uint8_t>((out_bgra[i + 2] * a + 127) / 255);
        }
    }

    out_w = w;
    out_h = h;
    return true;
}

bool FetchShellThumbnail(const std::wstring& path, bool cloud_offline,
                         uint32_t& out_w, uint32_t& out_h, std::vector<uint8_t>& out_bgra) {
    ComPtr<IShellItemImageFactory> factory;
    if (FAILED(SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&factory))) || !factory) {
        return false;
    }
    const SIIGBF flags = cloud_offline
        ? static_cast<SIIGBF>(SIIGBF_THUMBNAILONLY | SIIGBF_INCACHEONLY)
        : static_cast<SIIGBF>(SIIGBF_THUMBNAILONLY | SIIGBF_BIGGERSIZEOK);

    HBITMAP hbmp = nullptr;
    const SIZE req_sz = cloud_offline ? SIZE{256, 256} : SIZE{320, 320};
    const HRESULT hr = factory->GetImage(req_sz, flags, &hbmp);
    if (FAILED(hr) || !hbmp) return false;

    const bool ok = ExtractBitmapToBgra(hbmp, out_w, out_h, out_bgra);
    DeleteObject(hbmp);
    return ok;
}

void WorkerLoop() {
    const HRESULT co_hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    auto& s = State();
    uint64_t last_notify = 0;

    for (;;) {
        ThumbJob job;
        {
            std::unique_lock<std::mutex> lk(s.mtx);
            s.cv.wait(lk, [&] { return s.stop || !s.queue.empty(); });
            if (s.stop) break;
            // LIFO: prioritize the most recently rendered (currently visible) thumbnails
            job = std::move(s.queue.back());
            s.queue.pop_back();
        }

        uint32_t w = 0, h = 0;
        std::vector<uint8_t> bgra;
        bool ok = false;
        if (job.is_folder_cover) {
            core::FileCategory cover_cat = core::FileCategory::Generic;
            const std::wstring media = FindNewestMediaInFolder(job.path, cover_cat);
            if (!media.empty()) {
                ok = FetchShellThumbnail(media, false, w, h, bgra);
                if (!ok && cover_cat == core::FileCategory::Image) {
                    ok = ExtractImageThumbnailFromFile(media, w, h, bgra);
                }
            }
        } else {
            ok = FetchShellThumbnail(job.path, job.cloud_offline, w, h, bgra);
            if (!ok && job.category == core::FileCategory::Image && !job.cloud_offline) {
                ok = ExtractImageThumbnailFromFile(job.path, w, h, bgra);
            }
        }

        HWND notify_hwnd = nullptr;
        UINT notify_msg = 0;
        bool should_notify = false;
        {
            std::lock_guard<std::mutex> lk(s.mtx);
            auto it = s.entries.find(job.key);
            if (it != s.entries.end()) {
                if (ok && w > 0 && h > 0) {
                    it->second.width = w;
                    it->second.height = h;
                    it->second.bgra = std::move(bgra);
                    it->second.state = ThumbState::Ready;
                    const uint64_t now = GetTickCount64();
                    if (s.queue.empty() || now - last_notify >= 36) {
                        last_notify = now;
                        should_notify = true;
                        notify_hwnd = s.notify_hwnd;
                        notify_msg = s.notify_msg;
                    }
                } else {
                    it->second.state = ThumbState::Failed;
                }
            }
        }
        if (should_notify && notify_hwnd && notify_msg) {
            PostMessageW(notify_hwnd, notify_msg, 0, 0);
        }
    }

    if (SUCCEEDED(co_hr)) CoUninitialize();
}

void DrawVideoPlayBadge(ID2D1DeviceContext* dc, const D2D1_RECT_F& dst) {
    const float w = dst.right - dst.left;
    const float h = dst.bottom - dst.top;
    if (w < 32.0f || h < 24.0f) return;

    const float r = 8.5f;
    const float cx = dst.right - r - 4.0f;
    const float cy = dst.bottom - r - 4.0f;

    ComPtr<ID2D1SolidColorBrush> br_bg, br_fg;
    dc->CreateSolidColorBrush(D2D1::ColorF(0.05f, 0.06f, 0.09f, 0.72f), &br_bg);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.94f), &br_fg);
    if (!br_bg || !br_fg) return;

    dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), br_bg.Get());

    ComPtr<ID2D1Factory> fac;
    dc->GetFactory(&fac);
    ComPtr<ID2D1PathGeometry> tri;
    if (fac && SUCCEEDED(fac->CreatePathGeometry(&tri))) {
        ComPtr<ID2D1GeometrySink> sink;
        if (SUCCEEDED(tri->Open(&sink))) {
            sink->BeginFigure(D2D1::Point2F(cx - 2.6f, cy - 3.8f), D2D1_FIGURE_BEGIN_FILLED);
            sink->AddLine(D2D1::Point2F(cx + 4.0f, cy));
            sink->AddLine(D2D1::Point2F(cx - 2.6f, cy + 3.8f));
            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
            sink->Close();
            dc->FillGeometry(tri.Get(), br_fg.Get());
        }
    }
}

void EvictIfNeededLocked(ThumbCacheState& s) {
    constexpr size_t kMaxEntries = 256;
    if (s.entries.size() <= kMaxEntries) return;

    std::vector<std::pair<uint64_t, std::wstring>> lru;
    lru.reserve(s.entries.size());
    for (const auto& [k, v] : s.entries) {
        if (v.state != ThumbState::Pending) {
            lru.emplace_back(v.lru_tick, k);
        }
    }
    if (lru.size() <= kMaxEntries / 2) return;
    std::sort(lru.begin(), lru.end());
    const size_t to_remove = lru.size() / 4;
    for (size_t i = 0; i < to_remove; ++i) {
        s.entries.erase(lru[i].second);
    }
}

void RemoteWorkerLoop() {
    const HRESULT co_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const HRESULT mf_hr = MFStartup(MF_VERSION, MFSTARTUP_LITE);
    auto& s = State();
    uint64_t last_notify = 0;

    for (;;) {
        RemoteThumbJob job;
        {
            std::unique_lock<std::mutex> lk(s.mtx);
            s.remote_cv.wait(lk, [&] { return s.stop || !s.remote_queue.empty(); });
            if (s.stop) break;
            job = std::move(s.remote_queue.back());
            s.remote_queue.pop_back();
        }

        uint32_t w = 0, h = 0;
        std::vector<uint8_t> bgra;
        bool ok = detail::LoadDiskThumb(job.key, w, h, bgra);
        if (!ok && job.fn) {
            ok = job.fn(w, h, bgra);
            if (ok && w > 0 && h > 0) {
                detail::SaveDiskThumb(job.key, w, h, bgra);
            }
        }

        HWND notify_hwnd = nullptr;
        UINT notify_msg = 0;
        bool should_notify = false;
        {
            std::lock_guard<std::mutex> lk(s.mtx);
            auto it = s.entries.find(job.key);
            if (it != s.entries.end()) {
                if (ok && w > 0 && h > 0) {
                    it->second.width = w;
                    it->second.height = h;
                    it->second.bgra = std::move(bgra);
                    it->second.state = ThumbState::Ready;
                    const uint64_t now = GetTickCount64();
                    if (s.remote_queue.empty() || now - last_notify >= 40) {
                        last_notify = now;
                        should_notify = true;
                        notify_hwnd = s.notify_hwnd;
                        notify_msg = s.notify_msg;
                    }
                } else {
                    it->second.state = ThumbState::Failed;
                }
            }
        }
        if (should_notify && notify_hwnd && notify_msg) {
            PostMessageW(notify_hwnd, notify_msg, 0, 0);
        }
    }

    if (SUCCEEDED(mf_hr)) MFShutdown();
    if (SUCCEEDED(co_hr)) CoUninitialize();
}

} // namespace

void InitThumbnailCache(HWND notify_hwnd, UINT notify_msg) {
    auto& s = State();
    std::lock_guard<std::mutex> lk(s.mtx);
    s.notify_hwnd = notify_hwnd;
    s.notify_msg = notify_msg;
    if (!s.running) {
        s.stop = false;
        s.running = true;
        s.worker = std::thread(WorkerLoop);
        s.remote_worker = std::thread(RemoteWorkerLoop);
    }
}

void ShutdownThumbnailCache() {
    auto& s = State();
    std::thread to_join;
    std::thread remote_to_join;
    {
        std::lock_guard<std::mutex> lk(s.mtx);
        s.stop = true;
        s.notify_hwnd = nullptr;
        s.queue.clear();
        s.remote_queue.clear();
        if (s.running) {
            to_join = std::move(s.worker);
            remote_to_join = std::move(s.remote_worker);
            s.running = false;
        }
    }
    s.cv.notify_all();
    s.remote_cv.notify_all();
    if (to_join.joinable()) to_join.join();
    if (remote_to_join.joinable()) remote_to_join.join();
    {
        std::lock_guard<std::mutex> lk(s.mtx);
        s.entries.clear();
        s.last_dc = nullptr;
    }
}

void ClearThumbnailCache() {
    auto& s = State();
    std::lock_guard<std::mutex> lk(s.mtx);
    s.queue.clear();
    s.remote_queue.clear();
    s.entries.clear();
    s.last_dc = nullptr;
}

bool TryDrawMediaThumbnail(
    ID2D1DeviceContext* dc,
    const RectF& bounds,
    const std::wstring& full_path,
    core::FileCategory category,
    bool is_cloud_offline,
    bool is_remote,
    float corner_radius) {
    if (!dc || is_remote || full_path.empty()) return false;
    if (category != core::FileCategory::Video && category != core::FileCategory::Image) return false;
    const float avail_w = bounds.Width();
    const float avail_h = bounds.Height();
    if (avail_w <= 4.0f || avail_h <= 4.0f) return false;

    const std::wstring key = ToLowerKey(full_path);
    ComPtr<ID2D1Bitmap1> bmp;

    {
        auto& s = State();
        std::lock_guard<std::mutex> lk(s.mtx);
        if (s.last_dc != dc) {
            for (auto& [_, e] : s.entries) e.bmp.Reset();
            s.last_dc = dc;
        }

        auto it = s.entries.find(key);
        if (it == s.entries.end()) {
            ThumbEntry entry;
            entry.state = ThumbState::Pending;
            entry.lru_tick = ++s.tick_counter;
            s.entries.emplace(key, std::move(entry));

            constexpr size_t kMaxPending = 96;
            if (s.queue.size() >= kMaxPending) {
                const std::wstring dropped = s.queue.front().key;
                s.queue.pop_front();
                auto dit = s.entries.find(dropped);
                if (dit != s.entries.end() && dit->second.state == ThumbState::Pending) {
                    s.entries.erase(dit);
                }
            }
            s.queue.push_back({key, full_path, category, is_cloud_offline});
            s.cv.notify_one();
            return false;
        }

        ThumbEntry& entry = it->second;
        entry.lru_tick = ++s.tick_counter;
        if (entry.state != ThumbState::Ready) return false;

        if (!entry.bmp) {
            if (entry.bgra.empty() || entry.width == 0 || entry.height == 0) {
                entry.state = ThumbState::Failed;
                return false;
            }
            D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
                D2D1_BITMAP_OPTIONS_NONE,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
            const HRESULT hr = dc->CreateBitmap(
                D2D1::SizeU(entry.width, entry.height),
                entry.bgra.data(),
                entry.width * 4,
                &props,
                &entry.bmp);
            entry.bgra.clear();
            entry.bgra.shrink_to_fit();
            if (FAILED(hr) || !entry.bmp) {
                entry.state = ThumbState::Failed;
                return false;
            }
        }
        bmp = entry.bmp;
        EvictIfNeededLocked(s);
    }

    if (!bmp) return false;
    const D2D1_SIZE_F bsz = bmp->GetSize();
    if (bsz.width <= 0.0f || bsz.height <= 0.0f) return false;

    const float scale = std::min(avail_w / bsz.width, avail_h / bsz.height);
    const float draw_w = bsz.width * scale;
    const float draw_h = bsz.height * scale;
    const float cx = (bounds.left + bounds.right) * 0.5f;
    const float cy = (bounds.top + bounds.bottom) * 0.5f;
    const D2D1_RECT_F dst{
        cx - draw_w * 0.5f,
        cy - draw_h * 0.5f,
        cx + draw_w * 0.5f,
        cy + draw_h * 0.5f
    };

    const float rad = std::min(corner_radius, std::min(draw_w, draw_h) * 0.25f);
    if (avail_w >= 32.0f && avail_h >= 32.0f) {
        ComPtr<ID2D1SolidColorBrush> br_backdrop;
        if (SUCCEEDED(dc->CreateSolidColorBrush(D2D1::ColorF(0.50f, 0.54f, 0.62f, 0.12f), &br_backdrop)) && br_backdrop) {
            dc->FillRoundedRectangle(D2D1::RoundedRect(dst, rad, rad), br_backdrop.Get());
        }
    }
    D2D1_BITMAP_BRUSH_PROPERTIES1 bprops = D2D1::BitmapBrushProperties1(
        D2D1_EXTEND_MODE_CLAMP,
        D2D1_EXTEND_MODE_CLAMP,
        D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
    ComPtr<ID2D1BitmapBrush1> bbrush;
    if (SUCCEEDED(dc->CreateBitmapBrush(bmp.Get(), &bprops, nullptr, &bbrush)) && bbrush) {
        bbrush->SetTransform(
            D2D1::Matrix3x2F::Scale(scale, scale) *
            D2D1::Matrix3x2F::Translation(dst.left, dst.top));
        dc->FillRoundedRectangle(D2D1::RoundedRect(dst, rad, rad), bbrush.Get());
    } else {
        dc->DrawBitmap(bmp.Get(), dst, 1.0f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
    }

    ComPtr<ID2D1SolidColorBrush> br_border;
    if (SUCCEEDED(dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.18f), &br_border)) && br_border) {
        dc->DrawRoundedRectangle(D2D1::RoundedRect(dst, rad, rad), br_border.Get(), 1.0f);
    }

    if (category == core::FileCategory::Video) {
        DrawVideoPlayBadge(dc, dst);
    }
    return true;
}

bool TryDrawRemoteThumbnail(
    ID2D1DeviceContext* dc,
    const RectF& bounds,
    const std::wstring& cache_key,
    core::FileCategory category,
    float corner_radius,
    RemoteThumbJobFn fetch_fn) {
    if (!dc || cache_key.empty() || !fetch_fn) return false;
    if (category != core::FileCategory::Video && category != core::FileCategory::Image) return false;
    const float avail_w = bounds.Width();
    const float avail_h = bounds.Height();
    if (avail_w <= 4.0f || avail_h <= 4.0f) return false;

    const std::wstring key = L"rem:" + ToLowerKey(cache_key);
    ComPtr<ID2D1Bitmap1> bmp;

    {
        auto& s = State();
        std::lock_guard<std::mutex> lk(s.mtx);
        if (s.last_dc != dc) {
            for (auto& [_, e] : s.entries) e.bmp.Reset();
            s.last_dc = dc;
        }

        auto it = s.entries.find(key);
        if (it == s.entries.end()) {
            ThumbEntry entry;
            entry.state = ThumbState::Pending;
            entry.lru_tick = ++s.tick_counter;
            s.entries.emplace(key, std::move(entry));

            constexpr size_t kMaxPending = 48;
            if (s.remote_queue.size() >= kMaxPending) {
                const std::wstring dropped = s.remote_queue.front().key;
                s.remote_queue.pop_front();
                auto dit = s.entries.find(dropped);
                if (dit != s.entries.end() && dit->second.state == ThumbState::Pending) {
                    s.entries.erase(dit);
                }
            }
            s.remote_queue.push_back({key, std::move(fetch_fn)});
            s.remote_cv.notify_one();
            return false;
        }

        ThumbEntry& entry = it->second;
        entry.lru_tick = ++s.tick_counter;
        if (entry.state != ThumbState::Ready) return false;

        if (!entry.bmp) {
            if (entry.bgra.empty() || entry.width == 0 || entry.height == 0) {
                entry.state = ThumbState::Failed;
                return false;
            }
            D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
                D2D1_BITMAP_OPTIONS_NONE,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
            const HRESULT hr = dc->CreateBitmap(
                D2D1::SizeU(entry.width, entry.height),
                entry.bgra.data(),
                entry.width * 4,
                &props,
                &entry.bmp);
            entry.bgra.clear();
            entry.bgra.shrink_to_fit();
            if (FAILED(hr) || !entry.bmp) {
                entry.state = ThumbState::Failed;
                return false;
            }
        }
        bmp = entry.bmp;
        EvictIfNeededLocked(s);
    }

    if (!bmp) return false;
    const D2D1_SIZE_F bsz = bmp->GetSize();
    if (bsz.width <= 0.0f || bsz.height <= 0.0f) return false;

    const float scale = std::min(avail_w / bsz.width, avail_h / bsz.height);
    const float draw_w = bsz.width * scale;
    const float draw_h = bsz.height * scale;
    const float cx = (bounds.left + bounds.right) * 0.5f;
    const float cy = (bounds.top + bounds.bottom) * 0.5f;
    const D2D1_RECT_F dst{
        cx - draw_w * 0.5f,
        cy - draw_h * 0.5f,
        cx + draw_w * 0.5f,
        cy + draw_h * 0.5f
    };

    const float rad = std::min(corner_radius, std::min(draw_w, draw_h) * 0.25f);
    if (avail_w >= 32.0f && avail_h >= 32.0f) {
        ComPtr<ID2D1SolidColorBrush> br_backdrop;
        if (SUCCEEDED(dc->CreateSolidColorBrush(D2D1::ColorF(0.50f, 0.54f, 0.62f, 0.12f), &br_backdrop)) && br_backdrop) {
            dc->FillRoundedRectangle(D2D1::RoundedRect(dst, rad, rad), br_backdrop.Get());
        }
    }
    D2D1_BITMAP_BRUSH_PROPERTIES1 bprops = D2D1::BitmapBrushProperties1(
        D2D1_EXTEND_MODE_CLAMP,
        D2D1_EXTEND_MODE_CLAMP,
        D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
    ComPtr<ID2D1BitmapBrush1> bbrush;
    if (SUCCEEDED(dc->CreateBitmapBrush(bmp.Get(), &bprops, nullptr, &bbrush)) && bbrush) {
        bbrush->SetTransform(
            D2D1::Matrix3x2F::Scale(scale, scale) *
            D2D1::Matrix3x2F::Translation(dst.left, dst.top));
        dc->FillRoundedRectangle(D2D1::RoundedRect(dst, rad, rad), bbrush.Get());
    } else {
        dc->DrawBitmap(bmp.Get(), dst, 1.0f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
    }

    ComPtr<ID2D1SolidColorBrush> br_border;
    if (SUCCEEDED(dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.18f), &br_border)) && br_border) {
        dc->DrawRoundedRectangle(D2D1::RoundedRect(dst, rad, rad), br_border.Get(), 1.0f);
    }

    if (category == core::FileCategory::Video) {
        DrawVideoPlayBadge(dc, dst);
    }
    return true;
}

float GetCachedMediaAspectRatio(const std::wstring& full_path) {
    if (full_path.empty()) return 1.33f;
    auto& s = State();
    const std::wstring key = ToLowerKey(full_path);
    std::lock_guard<std::mutex> lk(s.mtx);
    auto it = s.entries.find(key);
    if (it != s.entries.end() && it->second.state == ThumbState::Ready &&
        it->second.width > 0 && it->second.height > 0) {
        const float r = static_cast<float>(it->second.width) / static_cast<float>(it->second.height);
        return std::clamp(r, 0.45f, 2.40f);
    }
    return 1.33f;
}

bool TryGetFolderCoverBitmap(ID2D1DeviceContext* dc, const std::wstring& folder_path,
                             ComPtr<ID2D1Bitmap1>& out_bmp) {
    out_bmp.Reset();
    if (!dc || folder_path.empty()) return false;

    auto& s = State();
    const std::wstring key = L"FOLDER_COVER|" + ToLowerKey(folder_path);

    std::lock_guard<std::mutex> lk(s.mtx);
    if (!s.running) return false;
    if (s.last_dc != dc) {
        for (auto& [k, e] : s.entries) e.bmp.Reset();
        s.last_dc = dc;
    }

    auto it = s.entries.find(key);
    if (it == s.entries.end()) {
        ThumbEntry pending;
        pending.state = ThumbState::Pending;
        pending.lru_tick = ++s.tick_counter;
        s.entries.emplace(key, std::move(pending));
        if (s.queue.size() > 96) s.queue.pop_front();
        ThumbJob job;
        job.key = key;
        job.path = folder_path;
        job.is_folder_cover = true;
        s.queue.push_back(std::move(job));
        s.cv.notify_one();
        return false;
    }

    auto& entry = it->second;
    entry.lru_tick = ++s.tick_counter;
    if (entry.state != ThumbState::Ready) return false;

    if (!entry.bmp) {
        if (entry.bgra.empty() || entry.width == 0 || entry.height == 0) {
            entry.state = ThumbState::Failed;
            return false;
        }
        D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_NONE,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        const HRESULT hr = dc->CreateBitmap(
            D2D1::SizeU(entry.width, entry.height),
            entry.bgra.data(),
            entry.width * 4,
            &props,
            &entry.bmp);
        entry.bgra.clear();
        entry.bgra.shrink_to_fit();
        if (FAILED(hr) || !entry.bmp) {
            entry.state = ThumbState::Failed;
            return false;
        }
    }
    out_bmp = entry.bmp;
    EvictIfNeededLocked(s);
    return out_bmp != nullptr;
}

} // namespace blink::ui

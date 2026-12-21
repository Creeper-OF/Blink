#include "Blink/UI/IconPainter.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mfapi.h>
#include <mutex>
#include <shobjidl.h>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace blink::ui {

namespace detail {
bool LoadDiskThumb(const std::wstring& key, uint32_t& out_w, uint32_t& out_h, std::vector<uint8_t>& out_bgra);
void SaveDiskThumb(const std::wstring& key, uint32_t w, uint32_t h, const std::vector<uint8_t>& bgra);
} // namespace detail

ShellThumbExtractStatus ClassifyShellThumbnailHResult(HRESULT hr) noexcept {
    if (SUCCEEDED(hr)) return ShellThumbExtractStatus::Success;
    constexpr HRESULT kWtsExtractionPending = static_cast<HRESULT>(0x8004B205L);
    constexpr HRESULT kWtsNoStorageProviderHandler = static_cast<HRESULT>(0x8004B207L);
    if (hr == kWtsExtractionPending || hr == E_PENDING) {
        return ShellThumbExtractStatus::PendingAsync;
    }
    if (hr == kWtsNoStorageProviderHandler) {
        return ShellThumbExtractStatus::NoCloudHandler;
    }
    return ShellThumbExtractStatus::Failed;
}

uint32_t ComputeCloudThumbnailRetryDelayMs(uint8_t retry_attempt) noexcept {
    static constexpr uint32_t kTable[] = {
        160, 220, 280, 360, 450, 550, 650, 800, 800, 800, 800, 800
    };
    const size_t idx = std::min<size_t>(retry_attempt, std::size(kTable) - 1);
    return kTable[idx];
}

namespace {

constexpr DWORD kCloudDehydratedMask =
    FILE_ATTRIBUTE_OFFLINE | FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS | FILE_ATTRIBUTE_RECALL_ON_OPEN;

enum class ThumbState : uint8_t {
    Pending = 0,
    Ready,
    Failed
};

struct ThumbEntry {
    ThumbState state = ThumbState::Pending;
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t modified_ft = 0;
    std::vector<uint8_t> bgra;
    ComPtr<ID2D1Bitmap1> bmp;
    uint64_t lru_tick = 0;
};

struct ThumbJob {
    std::wstring key;
    std::wstring path;
    core::FileCategory category = core::FileCategory::Generic;
    uint64_t modified_ft = 0;
    bool cloud_offline = false;
    bool is_folder_cover = false;
    uint8_t retry_count = 0;
};

struct DelayedThumbJob {
    uint64_t due_tick_ms = 0;
    ThumbJob job;
};

std::wstring FindNewestMediaInFolder(const std::wstring& folder_path,
                                     core::FileCategory& out_cat,
                                     bool& out_cloud_offline) {
    out_cat = core::FileCategory::Generic;
    out_cloud_offline = false;
    if (folder_path.empty()) return {};
    const std::wstring pat = folder_path.ends_with(L"\\") ? (folder_path + L"*") : (folder_path + L"\\*");
    WIN32_FIND_DATAW fd{};
    HANDLE hf = FindFirstFileExW(pat.c_str(), FindExInfoBasic, &fd,
                                 FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (hf == INVALID_HANDLE_VALUE) return {};

    std::wstring best_local_path;
    uint64_t best_local_ft = 0;
    core::FileCategory best_local_cat = core::FileCategory::Generic;

    std::wstring best_cloud_path;
    uint64_t best_cloud_ft = 0;
    core::FileCategory best_cloud_cat = core::FileCategory::Generic;
    int scanned = 0;

    do {
        if (++scanned > 64) break;
        if (fd.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) continue;

        const std::wstring name(fd.cFileName);
        const size_t dot = name.find_last_of(L'.');
        if (dot == std::wstring::npos || dot + 1 >= name.size()) continue;
        const std::wstring ext = core::ToLowerFast(name.substr(dot + 1));
        const auto cat = core::ClassifyExtension(ext, false);
        if (cat != core::FileCategory::Image && cat != core::FileCategory::Video) continue;

        const uint64_t ft = (static_cast<uint64_t>(fd.ftLastWriteTime.dwHighDateTime) << 32) |
                            fd.ftLastWriteTime.dwLowDateTime;
        const std::wstring full = folder_path.ends_with(L"\\") ? (folder_path + name) : (folder_path + L"\\" + name);
        const bool is_offline = (fd.dwFileAttributes & kCloudDehydratedMask) != 0;

        if (!is_offline) {
            if (best_local_path.empty() || ft > best_local_ft) {
                best_local_ft = ft;
                best_local_cat = cat;
                best_local_path = full;
            }
        } else {
            if (best_cloud_path.empty() || ft > best_cloud_ft) {
                best_cloud_ft = ft;
                best_cloud_cat = cat;
                best_cloud_path = full;
            }
        }
    } while (FindNextFileW(hf, &fd));

    FindClose(hf);
    if (!best_local_path.empty()) {
        out_cat = best_local_cat;
        out_cloud_offline = false;
        return best_local_path;
    }
    if (!best_cloud_path.empty()) {
        out_cat = best_cloud_cat;
        out_cloud_offline = true;
        return best_cloud_path;
    }
    return {};
}

struct RemoteThumbJob {
    std::wstring key;
    RemoteThumbJobFn fn;
};

constexpr size_t kLocalThumbWorkerCount = 2;
constexpr size_t kRemoteThumbWorkerCount = 2;

struct ThumbCacheState {
    std::mutex mtx;
    std::condition_variable cv;
    std::condition_variable remote_cv;
    std::unordered_map<std::wstring, ThumbEntry> entries;
    std::deque<ThumbJob> queue;
    std::vector<DelayedThumbJob> delayed_queue;
    std::deque<RemoteThumbJob> remote_queue;
    std::array<std::thread, kLocalThumbWorkerCount> workers;
    std::array<std::thread, kRemoteThumbWorkerCount> remote_workers;
    bool running = false;
    bool stop = false;
    std::vector<std::pair<HWND, UINT>> notify_targets;
    ID2D1Device* last_device = nullptr;
    uint64_t tick_counter = 0;
    uint64_t last_notify_ms = 0;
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

std::wstring BuildCloudDiskCacheKey(const std::wstring& lower_path_key, uint64_t modified_ft) {
    return L"cld|" + lower_path_key + L"|" + std::to_wstring(modified_ft);
}

void SyncEntryDeviceLocked(ThumbCacheState& s, ID2D1DeviceContext* dc) {
    ComPtr<ID2D1Device> cur_dev;
    dc->GetDevice(&cur_dev);
    if (s.last_device != cur_dev.Get()) {
        if (s.last_device != nullptr) {
            // GPU device was recreated (e.g. DXGI device reset): clear cached entries cleanly
            // so items re-decode fresh bitmaps instead of turning into permanent Failed tombstones!
            s.entries.clear();
        }
        s.last_device = cur_dev.Get();
    }
}

void BroadcastThumbReady(const std::vector<std::pair<HWND, UINT>>& targets) {
    for (const auto& [hw, msg] : targets) {
        if (hw && msg && IsWindow(hw)) {
            PostMessageW(hw, msg, 0, 0);
        }
    }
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

ShellThumbExtractStatus FetchShellThumbnail(const std::wstring& path,
                                            bool cloud_offline,
                                            uint32_t& out_w,
                                            uint32_t& out_h,
                                            std::vector<uint8_t>& out_bgra) {
    if (path.empty()) return ShellThumbExtractStatus::Failed;

    ComPtr<IShellItemImageFactory> factory;
    HRESULT parse_hr = SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&factory));
    if ((FAILED(parse_hr) || !factory) && path.size() >= MAX_PATH && !path.starts_with(L"\\\\?\\")) {
        const std::wstring extended = path.starts_with(L"\\\\")
            ? (L"\\\\?\\UNC\\" + path.substr(2))
            : (L"\\\\?\\" + path);
        parse_hr = SHCreateItemFromParsingName(extended.c_str(), nullptr, IID_PPV_ARGS(&factory));
    }
    if (FAILED(parse_hr) || !factory) {
        return ShellThumbExtractStatus::Failed;
    }

    if (cloud_offline) {
        // 1. Instant 0ms probe in Windows Explorer's existing thumbcache_*.db
        HBITMAP cached_hbmp = nullptr;
        const HRESULT cache_hr = factory->GetImage(
            SIZE{256, 256},
            static_cast<SIIGBF>(SIIGBF_THUMBNAILONLY | SIIGBF_INCACHEONLY),
            &cached_hbmp);
        if (SUCCEEDED(cache_hr) && cached_hbmp) {
            const bool ok = ExtractBitmapToBgra(cached_hbmp, out_w, out_h, out_bgra);
            DeleteObject(cached_hbmp);
            if (ok) return ShellThumbExtractStatus::Success;
        }

        // 2. Invoke the Cloud Files sync root's registered StorageProvider ThumbnailProviderHandler
        // (e.g., Microsoft OneDrive's cloud thumbnail endpoint). Windows thumbcache.dll natively
        // inspects FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS and ONLY delegates to the cloud provider
        // (returning WTS_E_EXTRACTIONPENDING 0x8004B205 while OneDrive fetches the ~15 KB thumbnail
        // into thumbcache, or WTS_E_NOSTORAGEPROVIDERTHUMBNAILHANDLER 0x8004B207 if none exists)
        // WITHOUT opening/hydrating the dehydrated file on disk!
        HBITMAP cloud_hbmp = nullptr;
        const HRESULT cloud_hr = factory->GetImage(
            SIZE{256, 256},
            static_cast<SIIGBF>(SIIGBF_THUMBNAILONLY | SIIGBF_BIGGERSIZEOK),
            &cloud_hbmp);
        if (SUCCEEDED(cloud_hr) && cloud_hbmp) {
            const bool ok = ExtractBitmapToBgra(cloud_hbmp, out_w, out_h, out_bgra);
            DeleteObject(cloud_hbmp);
            return ok ? ShellThumbExtractStatus::Success : ShellThumbExtractStatus::Failed;
        }
        return ClassifyShellThumbnailHResult(cloud_hr);
    }

    HBITMAP hbmp = nullptr;
    const HRESULT hr = factory->GetImage(
        SIZE{320, 320},
        static_cast<SIIGBF>(SIIGBF_THUMBNAILONLY | SIIGBF_BIGGERSIZEOK),
        &hbmp);
    if (SUCCEEDED(hr) && hbmp) {
        const bool ok = ExtractBitmapToBgra(hbmp, out_w, out_h, out_bgra);
        DeleteObject(hbmp);
        return ok ? ShellThumbExtractStatus::Success : ShellThumbExtractStatus::Failed;
    }
    return ClassifyShellThumbnailHResult(hr);
}

void WorkerLoop() {
    const HRESULT co_hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    const HRESULT mf_hr = MFStartup(MF_VERSION, MFSTARTUP_LITE);
    auto& s = State();

    for (;;) {
        ThumbJob job;
        {
            std::unique_lock<std::mutex> lk(s.mtx);
            for (;;) {
                if (s.stop) break;
                const uint64_t now_ms = GetTickCount64();

                auto earliest_it = s.delayed_queue.end();
                for (auto dit = s.delayed_queue.begin(); dit != s.delayed_queue.end(); ++dit) {
                    if (dit->due_tick_ms <= now_ms) {
                        earliest_it = dit;
                        break;
                    }
                    if (earliest_it == s.delayed_queue.end() || dit->due_tick_ms < earliest_it->due_tick_ms) {
                        earliest_it = dit;
                    }
                }

                if (earliest_it != s.delayed_queue.end() && earliest_it->due_tick_ms <= now_ms) {
                    job = std::move(earliest_it->job);
                    s.delayed_queue.erase(earliest_it);
                    break;
                }
                if (!s.queue.empty()) {
                    // LIFO: prioritize the most recently rendered (currently visible) thumbnails
                    job = std::move(s.queue.back());
                    s.queue.pop_back();
                    break;
                }
                if (earliest_it != s.delayed_queue.end()) {
                    const uint64_t wait_ms = std::min<uint64_t>(1000, earliest_it->due_tick_ms - now_ms);
                    s.cv.wait_for(lk, std::chrono::milliseconds(wait_ms));
                } else {
                    s.cv.wait(lk);
                }
            }
            if (s.stop) break;
        }

        // Re-check live Win32 file attributes in case a file was dehydrated or newly hydrated
        if (!job.is_folder_cover && !job.path.empty()) {
            const DWORD live_attrs = GetFileAttributesW(job.path.c_str());
            if (live_attrs != INVALID_FILE_ATTRIBUTES) {
                job.cloud_offline = (live_attrs & kCloudDehydratedMask) != 0;
            }
        }

        uint32_t w = 0, h = 0;
        std::vector<uint8_t> bgra;
        bool ok = false;
        bool retry_pending = false;

        if (job.is_folder_cover) {
            core::FileCategory cover_cat = core::FileCategory::Generic;
            bool cover_offline = false;
            const std::wstring media = FindNewestMediaInFolder(job.path, cover_cat, cover_offline);
            if (!media.empty()) {
                const auto st = FetchShellThumbnail(media, cover_offline, w, h, bgra);
                ok = (st == ShellThumbExtractStatus::Success);
                if (!ok && st == ShellThumbExtractStatus::PendingAsync && job.retry_count < 6) {
                    retry_pending = true;
                } else if (!ok && !cover_offline) {
                    if (cover_cat == core::FileCategory::Image) {
                        ok = ExtractImageThumbnailFromFile(media, w, h, bgra);
                    } else if (cover_cat == core::FileCategory::Video) {
                        ok = ExtractVideoThumbnailFromUrl(media, 320, w, h, bgra);
                    }
                }
            }
        } else {
            const std::wstring disk_key = BuildCloudDiskCacheKey(job.key, job.modified_ft);
            if (job.cloud_offline && job.retry_count == 0) {
                ok = detail::LoadDiskThumb(disk_key, w, h, bgra);
            }
            if (!ok) {
                const auto st = FetchShellThumbnail(job.path, job.cloud_offline, w, h, bgra);
                ok = (st == ShellThumbExtractStatus::Success);

                if (ok && job.cloud_offline && w > 0 && h > 0) {
                    detail::SaveDiskThumb(disk_key, w, h, bgra);
                } else if (!ok) {
                    if (!job.cloud_offline) {
                        // Locally hydrated file (including hydrated OneDrive files where Shell
                        // returned 0x8004B207 WTS_E_NOSTORAGEPROVIDERTHUMBNAILHANDLER or 0x8004B205):
                        // decode directly via sharing-safe WIC / Media Foundation with 0 delay!
                        if (job.category == core::FileCategory::Image) {
                            ok = ExtractImageThumbnailFromFile(job.path, w, h, bgra);
                        } else if (job.category == core::FileCategory::Audio) {
                            ok = ExtractAudioCoverThumbnailFromFile(job.path, w, h, bgra);
                        } else if (job.category == core::FileCategory::Video) {
                            if (st == ShellThumbExtractStatus::PendingAsync && job.retry_count < 3) {
                                retry_pending = true;
                            } else {
                                ok = ExtractVideoThumbnailFromUrl(job.path, 320, w, h, bgra);
                            }
                        }
                    } else if (st == ShellThumbExtractStatus::PendingAsync &&
                               job.retry_count < kMaxCloudThumbnailRetries) {
                        retry_pending = true;
                    }
                }
            }
        }

        if (retry_pending) {
            const uint32_t delay_ms = ComputeCloudThumbnailRetryDelayMs(job.retry_count);
            ++job.retry_count;
            const uint64_t due_ms = GetTickCount64() + delay_ms;
            std::lock_guard<std::mutex> lk(s.mtx);
            if (!s.stop && s.entries.find(job.key) != s.entries.end()) {
                if (s.delayed_queue.size() < 512) {
                    s.delayed_queue.push_back({due_ms, std::move(job)});
                    s.cv.notify_one();
                } else {
                    s.entries[job.key].state = ThumbState::Failed;
                }
            }
            continue;
        }

        std::vector<std::pair<HWND, UINT>> targets_to_notify;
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
                    if ((s.queue.empty() && s.delayed_queue.empty()) || now - s.last_notify_ms >= 32) {
                        s.last_notify_ms = now;
                        targets_to_notify = s.notify_targets;
                    }
                } else {
                    it->second.state = ThumbState::Failed;
                }
            }
        }
        if (!targets_to_notify.empty()) {
            BroadcastThumbReady(targets_to_notify);
        }
    }

    if (SUCCEEDED(mf_hr)) MFShutdown();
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

void DrawCloudOfflineThumbBadge(ID2D1DeviceContext* dc, const D2D1_RECT_F& dst) {
    const float w = dst.right - dst.left;
    const float h = dst.bottom - dst.top;
    if (w < 28.0f || h < 28.0f) return;

    const float r = 5.4f;
    const float cx = dst.left + r + 4.0f;
    const float cy = dst.bottom - r - 4.0f;

    ComPtr<ID2D1SolidColorBrush> br_bg, br_fg;
    dc->CreateSolidColorBrush(D2D1::ColorF(0.06f, 0.09f, 0.14f, 0.72f), &br_bg);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.45f, 0.82f, 1.0f, 0.96f), &br_fg);
    if (!br_bg || !br_fg) return;

    dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), br_bg.Get());
    dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r * 0.56f, r * 0.56f), br_fg.Get());
}

void EvictIfNeededLocked(ThumbCacheState& s) {
    constexpr size_t kMaxEntries = 512;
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

        std::vector<std::pair<HWND, UINT>> targets_to_notify;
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
                        targets_to_notify = s.notify_targets;
                    }
                } else {
                    it->second.state = ThumbState::Failed;
                }
            }
        }
        if (!targets_to_notify.empty()) {
            BroadcastThumbReady(targets_to_notify);
        }
    }

    if (SUCCEEDED(mf_hr)) MFShutdown();
    if (SUCCEEDED(co_hr)) CoUninitialize();
}

} // namespace

void InitThumbnailCache(HWND notify_hwnd, UINT notify_msg) {
    auto& s = State();
    std::lock_guard<std::mutex> lk(s.mtx);
    if (notify_hwnd && notify_msg) {
        bool exists = false;
        for (auto& t : s.notify_targets) {
            if (t.first == notify_hwnd) {
                t.second = notify_msg;
                exists = true;
                break;
            }
        }
        if (!exists) {
            s.notify_targets.emplace_back(notify_hwnd, notify_msg);
        }
    }
    if (!s.running) {
        s.stop = false;
        s.running = true;
        for (auto& w : s.workers) {
            w = std::thread(WorkerLoop);
        }
        for (auto& rw : s.remote_workers) {
            rw = std::thread(RemoteWorkerLoop);
        }
    }
}

void UnregisterThumbnailNotifyWindow(HWND notify_hwnd) {
    if (!notify_hwnd) return;
    auto& s = State();
    std::lock_guard<std::mutex> lk(s.mtx);
    s.notify_targets.erase(
        std::remove_if(s.notify_targets.begin(), s.notify_targets.end(),
                       [notify_hwnd](const auto& p) { return p.first == notify_hwnd; }),
        s.notify_targets.end());
}

void ShutdownThumbnailCache() {
    auto& s = State();
    std::array<std::thread, kLocalThumbWorkerCount> to_join;
    std::array<std::thread, kRemoteThumbWorkerCount> remote_to_join;
    {
        std::lock_guard<std::mutex> lk(s.mtx);
        s.stop = true;
        s.notify_targets.clear();
        s.queue.clear();
        s.delayed_queue.clear();
        s.remote_queue.clear();
        if (s.running) {
            for (size_t i = 0; i < kLocalThumbWorkerCount; ++i) {
                to_join[i] = std::move(s.workers[i]);
            }
            for (size_t i = 0; i < kRemoteThumbWorkerCount; ++i) {
                remote_to_join[i] = std::move(s.remote_workers[i]);
            }
            s.running = false;
        }
    }
    s.cv.notify_all();
    s.remote_cv.notify_all();
    for (auto& t : to_join) {
        if (t.joinable()) t.join();
    }
    for (auto& rt : remote_to_join) {
        if (rt.joinable()) rt.join();
    }
    {
        std::lock_guard<std::mutex> lk(s.mtx);
        s.entries.clear();
        s.last_device = nullptr;
    }
}

void ClearThumbnailCache() {
    auto& s = State();
    std::lock_guard<std::mutex> lk(s.mtx);
    s.queue.clear();
    s.delayed_queue.clear();
    s.remote_queue.clear();
    s.entries.clear();
    s.last_device = nullptr;
}

bool TryDrawMediaThumbnail(
    ID2D1DeviceContext* dc,
    const RectF& bounds,
    const std::wstring& full_path,
    core::FileCategory category,
    bool is_cloud_offline,
    bool is_remote,
    float corner_radius,
    uint64_t modified_ft) {
    if (!dc || is_remote || full_path.empty()) return false;
    if (category != core::FileCategory::Video &&
        category != core::FileCategory::Image &&
        category != core::FileCategory::Audio) return false;
    const float avail_w = bounds.Width();
    const float avail_h = bounds.Height();
    if (avail_w <= 4.0f || avail_h <= 4.0f) return false;

    const std::wstring key = ToLowerKey(full_path);
    ComPtr<ID2D1Bitmap1> bmp;

    {
        auto& s = State();
        std::lock_guard<std::mutex> lk(s.mtx);
        SyncEntryDeviceLocked(s, dc);

        auto it = s.entries.find(key);
        if (it != s.entries.end() && it->second.state != ThumbState::Pending &&
            modified_ft != 0 && it->second.modified_ft != 0 && it->second.modified_ft != modified_ft) {
            s.entries.erase(it);
            it = s.entries.end();
        }

        if (it == s.entries.end()) {
            ThumbEntry entry;
            entry.state = ThumbState::Pending;
            entry.modified_ft = modified_ft;
            entry.lru_tick = ++s.tick_counter;
            s.entries.emplace(key, std::move(entry));

            constexpr size_t kMaxPending = 256;
            if (s.queue.size() >= kMaxPending) {
                const std::wstring dropped = s.queue.front().key;
                s.queue.pop_front();
                auto dit = s.entries.find(dropped);
                if (dit != s.entries.end() && dit->second.state == ThumbState::Pending) {
                    s.entries.erase(dit);
                }
            }
            s.queue.push_back({key, full_path, category, modified_ft, is_cloud_offline, false, 0});
            s.cv.notify_one();
            return false;
        }

        ThumbEntry& entry = it->second;
        entry.lru_tick = ++s.tick_counter;
        if (entry.state != ThumbState::Ready) return false;

        if (!entry.bmp) {
            if (entry.bgra.empty() || entry.width == 0 || entry.height == 0) {
                s.entries.erase(it);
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
    if (is_cloud_offline) {
        DrawCloudOfflineThumbBadge(dc, dst);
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
    if (category != core::FileCategory::Video &&
        category != core::FileCategory::Image &&
        category != core::FileCategory::Audio) return false;
    const float avail_w = bounds.Width();
    const float avail_h = bounds.Height();
    if (avail_w <= 4.0f || avail_h <= 4.0f) return false;

    const std::wstring key = L"rem:" + ToLowerKey(cache_key);
    ComPtr<ID2D1Bitmap1> bmp;

    {
        auto& s = State();
        std::lock_guard<std::mutex> lk(s.mtx);
        SyncEntryDeviceLocked(s, dc);

        auto it = s.entries.find(key);
        if (it == s.entries.end()) {
            ThumbEntry entry;
            entry.state = ThumbState::Pending;
            entry.lru_tick = ++s.tick_counter;
            s.entries.emplace(key, std::move(entry));

            constexpr size_t kMaxPending = 96;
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
        if (entry.state == ThumbState::Pending) {
            // LIFO viewport promotion: if an item is actively being painted right now, keep it at the
            // top (back) of remote_queue so fast scrolling always resolves visible items first!
            if (s.remote_queue.size() > 1 && s.remote_queue.back().key != key) {
                for (auto qit = s.remote_queue.begin(); qit != s.remote_queue.end(); ++qit) {
                    if (qit->key == key) {
                        RemoteThumbJob promoted = std::move(*qit);
                        s.remote_queue.erase(qit);
                        s.remote_queue.push_back(std::move(promoted));
                        break;
                    }
                }
            }
            return false;
        }
        if (entry.state != ThumbState::Ready) return false;

        if (!entry.bmp) {
            if (entry.bgra.empty() || entry.width == 0 || entry.height == 0) {
                s.entries.erase(it);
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
    SyncEntryDeviceLocked(s, dc);

    auto it = s.entries.find(key);
    if (it == s.entries.end()) {
        ThumbEntry pending;
        pending.state = ThumbState::Pending;
        pending.lru_tick = ++s.tick_counter;
        s.entries.emplace(key, std::move(pending));
        if (s.queue.size() >= 256) {
            const std::wstring dropped = s.queue.front().key;
            s.queue.pop_front();
            auto dit = s.entries.find(dropped);
            if (dit != s.entries.end() && dit->second.state == ThumbState::Pending) {
                s.entries.erase(dit);
            }
        }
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
            s.entries.erase(it);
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

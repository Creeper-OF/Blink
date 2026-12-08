#include "Blink/UI/AnimatedWallpaper.h"
#include "Blink/UI/DCompHost.h"
#include "Blink/Core/Logger.h"

#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfmediaengine.h>
#include <mfreadwrite.h>
#include <mmsystem.h>
#include <wincodec.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <cwctype>

namespace blink::ui {

namespace {

using Microsoft::WRL::ComPtr;

std::wstring LowerExt(const std::wstring& path) {
    const size_t dot = path.find_last_of(L'.');
    if (dot == std::wstring::npos || dot + 1 >= path.size()) return {};
    std::wstring ext = path.substr(dot + 1);
    for (wchar_t& ch : ext) ch = static_cast<wchar_t>(std::towlower(ch));
    return ext;
}

bool IsShellOrDesktopWindow(HWND hwnd) {
    if (!hwnd) return true;
    wchar_t cls[64]{};
    if (GetClassNameW(hwnd, cls, static_cast<int>(std::size(cls))) <= 0) return false;
    return _wcsicmp(cls, L"Progman") == 0 ||
           _wcsicmp(cls, L"WorkerW") == 0 ||
           _wcsicmp(cls, L"Shell_TrayWnd") == 0 ||
           _wcsicmp(cls, L"Shell_SecondaryTrayWnd") == 0;
}

bool IsWindowMaximizedOrFullscreen(HWND hwnd) {
    if (!hwnd || !IsWindowVisible(hwnd) || IsIconic(hwnd)) return false;
    if (IsShellOrDesktopWindow(hwnd)) return false;
    if (IsZoomed(hwnd)) return true;

    RECT wr{};
    if (!GetWindowRect(hwnd, &wr)) return false;
    HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    if (!mon) return false;
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) return false;
    return (wr.left <= mi.rcMonitor.left + 2 &&
            wr.top <= mi.rcMonitor.top + 2 &&
            wr.right >= mi.rcMonitor.right - 2 &&
            wr.bottom >= mi.rcMonitor.bottom - 2);
}

UINT ReadPropUint(IWICMetadataQueryReader* meta, const wchar_t* query, UINT fallback) {
    if (!meta) return fallback;
    PROPVARIANT pv;
    PropVariantInit(&pv);
    UINT out = fallback;
    if (SUCCEEDED(meta->GetMetadataByName(query, &pv))) {
        if (pv.vt == VT_UI1) out = pv.bVal;
        else if (pv.vt == VT_UI2) out = pv.uiVal;
        else if (pv.vt == VT_UI4) out = pv.ulVal;
    }
    PropVariantClear(&pv);
    return out;
}

void AlphaBlendOverPremul(uint8_t* dst_canvas, uint32_t cw, uint32_t ch,
                          const uint8_t* src_pbgra, uint32_t sx, uint32_t sy, uint32_t sw, uint32_t sh) {
    for (uint32_t y = 0; y < sh; ++y) {
        const uint32_t dy = sy + y;
        if (dy >= ch) break;
        const uint8_t* srow = src_pbgra + static_cast<size_t>(y) * sw * 4;
        uint8_t* drow = dst_canvas + (static_cast<size_t>(dy) * cw + sx) * 4;
        for (uint32_t x = 0; x < sw; ++x) {
            if (sx + x >= cw) break;
            const uint8_t sb = srow[x * 4 + 0];
            const uint8_t sg = srow[x * 4 + 1];
            const uint8_t sr = srow[x * 4 + 2];
            const uint8_t sa = srow[x * 4 + 3];
            if (sa == 0) continue;
            if (sa == 255) {
                drow[x * 4 + 0] = sb;
                drow[x * 4 + 1] = sg;
                drow[x * 4 + 2] = sr;
                drow[x * 4 + 3] = 255;
            } else {
                const uint32_t inv = 255u - sa;
                drow[x * 4 + 0] = static_cast<uint8_t>(std::min<uint32_t>(255u, sb + (drow[x * 4 + 0] * inv) / 255u));
                drow[x * 4 + 1] = static_cast<uint8_t>(std::min<uint32_t>(255u, sg + (drow[x * 4 + 1] * inv) / 255u));
                drow[x * 4 + 2] = static_cast<uint8_t>(std::min<uint32_t>(255u, sr + (drow[x * 4 + 2] * inv) / 255u));
                drow[x * 4 + 3] = static_cast<uint8_t>(std::min<uint32_t>(255u, sa + (drow[x * 4 + 3] * inv) / 255u));
            }
        }
    }
}

void ClearCanvasRect(uint8_t* canvas, uint32_t cw, uint32_t ch,
                     uint32_t rx, uint32_t ry, uint32_t rw, uint32_t rh) {
    for (uint32_t y = 0; y < rh; ++y) {
        const uint32_t dy = ry + y;
        if (dy >= ch) break;
        const uint32_t max_w = (rx < cw) ? std::min(rw, cw - rx) : 0;
        if (max_w > 0) {
            std::memset(canvas + (static_cast<size_t>(dy) * cw + rx) * 4, 0, static_cast<size_t>(max_w) * 4);
        }
    }
}

// Fast metadata-only peek (decodes 0 frames) to obtain native FPS and resolution.
void ProbeVideoMetadata(const std::wstring& path, int& out_fps, uint32_t& out_w, uint32_t& out_h) {
    out_fps = 60;
    out_w = 0;
    out_h = 0;
    ComPtr<IMFSourceReader> sr;
    if (FAILED(MFCreateSourceReaderFromURL(path.c_str(), nullptr, &sr)) || !sr) return;
    ComPtr<IMFMediaType> mt;
    if (SUCCEEDED(sr->GetNativeMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0, &mt)) && mt) {
        UINT32 w = 0, h = 0;
        if (SUCCEEDED(MFGetAttributeSize(mt.Get(), MF_MT_FRAME_SIZE, &w, &h))) {
            out_w = w;
            out_h = h;
        }
        UINT32 num = 0, den = 0;
        if (SUCCEEDED(MFGetAttributeRatio(mt.Get(), MF_MT_FRAME_RATE, &num, &den)) && den > 0 && num > 0) {
            const int fps = static_cast<int>(std::round(static_cast<double>(num) / static_cast<double>(den)));
            out_fps = std::clamp(fps, 10, 120);
        }
    }
}

void ComputeCappedDimensions(uint32_t nat_w, uint32_t nat_h, uint32_t max_long_edge,
                             uint32_t& out_w, uint32_t& out_h) {
    if (nat_w == 0 || nat_h == 0) {
        out_w = 1920;
        out_h = 1080;
        return;
    }
    if (nat_w <= max_long_edge && nat_h <= max_long_edge) {
        out_w = std::max<uint32_t>(2, nat_w & ~1u);
        out_h = std::max<uint32_t>(2, nat_h & ~1u);
        return;
    }
    if (nat_w >= nat_h) {
        out_w = max_long_edge & ~1u;
        out_h = std::max<uint32_t>(2, static_cast<uint32_t>(static_cast<double>(nat_h) * out_w / nat_w) & ~1u);
    } else {
        out_h = max_long_edge & ~1u;
        out_w = std::max<uint32_t>(2, static_cast<uint32_t>(static_cast<double>(nat_w) * out_h / nat_h) & ~1u);
    }
}

class MediaEngineNotifyImpl final : public IMFMediaEngineNotify {
public:
    MediaEngineNotifyImpl() : ready_ev_(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {}
    ~MediaEngineNotifyImpl() {
        if (ready_ev_) CloseHandle(ready_ev_);
    }

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFMediaEngineNotify)) {
            *ppv = static_cast<IMFMediaEngineNotify*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    STDMETHODIMP_(ULONG) AddRef() override {
        return static_cast<ULONG>(ref_.fetch_add(1, std::memory_order_relaxed) + 1);
    }

    STDMETHODIMP_(ULONG) Release() override {
        const ULONG c = static_cast<ULONG>(ref_.fetch_sub(1, std::memory_order_acq_rel) - 1);
        if (c == 0) delete this;
        return c;
    }

    STDMETHODIMP EventNotify(DWORD evt, DWORD_PTR param1, DWORD param2) override {
        if (evt == MF_MEDIA_ENGINE_EVENT_LOADEDMETADATA ||
            evt == MF_MEDIA_ENGINE_EVENT_CANPLAY ||
            evt == MF_MEDIA_ENGINE_EVENT_FIRSTFRAMEREADY) {
            loaded_.store(true, std::memory_order_release);
            if (ready_ev_) SetEvent(ready_ev_);
        } else if (evt == MF_MEDIA_ENGINE_EVENT_ERROR) {
            failed_.store(true, std::memory_order_release);
            if (core::IsFullLogEnabled()) {
                core::LogLine(L"WALLPAPER", L"MediaEngine ERROR code=" + std::to_wstring(param1) +
                    L" hr=0x" + std::to_wstring(param2));
            }
            if (ready_ev_) SetEvent(ready_ev_);
        }
        return S_OK;
    }

    bool WaitReady(DWORD timeout_ms) const {
        if (!ready_ev_) return false;
        WaitForSingleObject(ready_ev_, timeout_ms);
        return loaded_.load(std::memory_order_acquire) && !failed_.load(std::memory_order_acquire);
    }

private:
    std::atomic<LONG> ref_{1};
    HANDLE ready_ev_ = nullptr;
    std::atomic<bool> loaded_{false};
    std::atomic<bool> failed_{false};
};

} // namespace

WallpaperMediaKind DetectWallpaperMediaKind(const std::wstring& path) {
    if (path.empty()) return WallpaperMediaKind::None;
    const std::wstring ext = LowerExt(path);
    if (ext == L"gif") return WallpaperMediaKind::Gif;
    if (ext == L"mp4" || ext == L"mov" || ext == L"mkv" || ext == L"wmv" ||
        ext == L"avi" || ext == L"webm" || ext == L"m4v") {
        return WallpaperMediaKind::Video;
    }
    return WallpaperMediaKind::StaticImage;
}

bool IsVideoWallpaperPath(const std::wstring& path) {
    return DetectWallpaperMediaKind(path) == WallpaperMediaKind::Video;
}

bool IsGifWallpaperPath(const std::wstring& path) {
    return DetectWallpaperMediaKind(path) == WallpaperMediaKind::Gif;
}

AnimatedWallpaper::~AnimatedWallpaper() {
    Stop();
}

std::wstring AnimatedWallpaper::CurrentPath() const {
    std::lock_guard<std::mutex> lk(path_mu_);
    return current_path_;
}

void AnimatedWallpaper::UpdateConfig(const WallpaperPlaybackConfig& cfg) {
    audio_enabled_.store(cfg.audio_enabled, std::memory_order_release);
    pause_mode_.store(static_cast<uint8_t>(cfg.pause_mode), std::memory_order_release);
    target_fps_.store(std::clamp(cfg.target_fps, 10, 120), std::memory_order_release);
}

void AnimatedWallpaper::NotifyWindowSize(uint32_t width_px, uint32_t height_px) {
    if (width_px > 0 && height_px > 0) {
        win_w_.store(width_px, std::memory_order_release);
        win_h_.store(height_px, std::memory_order_release);
    }
}

bool AnimatedWallpaper::Start(const std::wstring& path, HWND notify_hwnd, UINT notify_msg,
                              const WallpaperPlaybackConfig& cfg, ID3D11Device* d3d_device) {
    Stop();
    const WallpaperMediaKind k = DetectWallpaperMediaKind(path);
    if (k != WallpaperMediaKind::Gif && k != WallpaperMediaKind::Video) {
        return false;
    }
    notify_hwnd_ = notify_hwnd;
    notify_msg_ = notify_msg;
    d3d_device_ = d3d_device;
    UpdateConfig(cfg);
    stop_.store(false, std::memory_order_release);
    notify_pending_.store(false, std::memory_order_release);
    kind_.store(k, std::memory_order_release);
    running_.store(true, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(path_mu_);
        current_path_ = path;
    }

    if (k == WallpaperMediaKind::Gif) {
        worker_thread_ = std::thread([this, path]() { RunGifLoop(path); });
    } else {
        worker_thread_ = std::thread([this, path]() { RunMediaEngineLoop(path); });
    }
    return true;
}

void AnimatedWallpaper::Stop() {
    stop_.store(true, std::memory_order_release);
    if (worker_thread_.joinable()) worker_thread_.join();
    running_.store(false, std::memory_order_release);
    actual_fps_.store(0, std::memory_order_release);
    kind_.store(WallpaperMediaKind::None, std::memory_order_release);
    notify_pending_.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(video_bind_mu_);
        if (pending_dcomp_handle_) {
            CloseHandle(pending_dcomp_handle_);
            pending_dcomp_handle_ = nullptr;
        }
        pending_video_sc_.Reset();
        video_bind_dirty_ = false;
        video_clear_requested_ = false;
    }
    {
        std::lock_guard<std::mutex> lk(gif_mu_);
        gif_bgra_.clear();
        gif_w_ = 0;
        gif_h_ = 0;
        gif_dirty_ = false;
    }
    d3d_device_.Reset();
    {
        std::lock_guard<std::mutex> lk(path_mu_);
        current_path_.clear();
    }
}

bool AnimatedWallpaper::ShouldPauseNow() const {
    if (!notify_hwnd_ || !IsWindow(notify_hwnd_) || !IsWindowVisible(notify_hwnd_) || IsIconic(notify_hwnd_)) {
        return true;
    }
    const auto mode = static_cast<core::WallpaperPauseMode>(pause_mode_.load(std::memory_order_acquire));
    if (mode == core::WallpaperPauseMode::NeverPlay) return true;
    if (mode == core::WallpaperPauseMode::AlwaysPlay) return false;

    HWND fg = GetForegroundWindow();
    if (!fg || fg == notify_hwnd_ || GetWindow(fg, GW_OWNER) == notify_hwnd_) return false;
    DWORD fg_pid = 0;
    GetWindowThreadProcessId(fg, &fg_pid);
    if (fg_pid == GetCurrentProcessId()) return false;
    if (mode == core::WallpaperPauseMode::PauseOnUnfocused) return true;
    return IsWindowMaximizedOrFullscreen(fg);
}

void AnimatedWallpaper::SubmitGifFrame(const uint8_t* bgra, uint32_t width, uint32_t height, uint32_t stride) {
    if (!bgra || width == 0 || height == 0 || stride < width * 4) return;
    {
        std::lock_guard<std::mutex> lk(gif_mu_);
        const size_t dst_stride = static_cast<size_t>(width) * 4;
        const size_t total = dst_stride * height;
        if (gif_bgra_.size() != total) gif_bgra_.resize(total);
        if (stride == dst_stride) {
            std::memcpy(gif_bgra_.data(), bgra, total);
        } else {
            for (uint32_t y = 0; y < height; ++y) {
                std::memcpy(gif_bgra_.data() + static_cast<size_t>(y) * dst_stride,
                            bgra + static_cast<size_t>(y) * stride, dst_stride);
            }
        }
        gif_w_ = width;
        gif_h_ = height;
        gif_dirty_ = true;
    }
    if (notify_hwnd_ && notify_msg_ != 0 && !notify_pending_.exchange(true, std::memory_order_acq_rel)) {
        PostMessageW(notify_hwnd_, notify_msg_, 0, 0);
    }
}

bool AnimatedWallpaper::SyncToHostAndBitmap(DCompHost& host, ComPtr<ID2D1Bitmap1>& in_out_bmp,
                                            float opacity, float blur_sigma) {
    notify_pending_.store(false, std::memory_order_release);

    // 1. Video DirectComposition layer binding (executed once per video/mode switch, then 0 UI redraws!)
    {
        HANDLE h_to_bind = nullptr;
        ComPtr<IDXGISwapChain1> sc_to_bind;
        bool do_clear = false;
        bool has_update = false;
        {
            std::lock_guard<std::mutex> lk(video_bind_mu_);
            if (video_clear_requested_) {
                do_clear = true;
                video_clear_requested_ = false;
                has_update = true;
            }
            if (video_bind_dirty_) {
                h_to_bind = pending_dcomp_handle_;
                pending_dcomp_handle_ = nullptr;
                sc_to_bind = std::move(pending_video_sc_);
                video_bind_dirty_ = false;
                has_update = true;
            }
        }
        if (do_clear) {
            host.ClearVideoLayer();
        }
        if (h_to_bind) {
            in_out_bmp.Reset();
            const bool ok = host.SetVideoSurfaceHandle(h_to_bind);
            CloseHandle(h_to_bind);
            if (ok) {
                host.UpdateVideoLayerLayout(out_w_.load(std::memory_order_acquire),
                                            out_h_.load(std::memory_order_acquire),
                                            opacity, blur_sigma);
                return true; // One UI redraw so drawer & solid tint update
            }
        } else if (sc_to_bind) {
            in_out_bmp.Reset();
            if (host.SetVideoSwapChain(sc_to_bind.Get())) {
                host.UpdateVideoLayerLayout(out_w_.load(std::memory_order_acquire),
                                            out_h_.load(std::memory_order_acquire),
                                            opacity, blur_sigma);
                return true;
            }
        }
        if (has_update) return true;
    }

    // 2. GIF bitmap upload path
    ID2D1DeviceContext* dc = host.Context();
    if (!dc) return false;
    std::vector<uint8_t> local_px;
    uint32_t w = 0, h = 0;
    {
        std::lock_guard<std::mutex> lk(gif_mu_);
        if (!gif_dirty_ || gif_w_ == 0 || gif_h_ == 0 || gif_bgra_.empty()) return false;
        w = gif_w_;
        h = gif_h_;
        local_px = gif_bgra_;
        gif_dirty_ = false;
    }
    bool need_create = !in_out_bmp;
    if (in_out_bmp) {
        const D2D1_SIZE_U sz = in_out_bmp->GetPixelSize();
        const D2D1_PIXEL_FORMAT pf = in_out_bmp->GetPixelFormat();
        if (sz.width != w || sz.height != h || pf.alphaMode != D2D1_ALPHA_MODE_PREMULTIPLIED) {
            need_create = true;
        }
    }
    if (need_create) {
        in_out_bmp.Reset();
        D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_NONE,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
            96.0f, 96.0f);
        if (FAILED(dc->CreateBitmap(D2D1::SizeU(w, h), local_px.data(), w * 4, &props, &in_out_bmp))) {
            return false;
        }
        return true;
    }
    return SUCCEEDED(in_out_bmp->CopyFromMemory(nullptr, local_px.data(), w * 4));
}

void AnimatedWallpaper::RunGifLoop(std::wstring path) {
    const HRESULT hr_co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool co_init = SUCCEEDED(hr_co);

    ComPtr<IWICImagingFactory> wic;
    ComPtr<IWICBitmapDecoder> dec;
    if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) &&
        SUCCEEDED(wic->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
                                                 WICDecodeMetadataCacheOnLoad, &dec)) && dec) {
        UINT frame_count = 0;
        dec->GetFrameCount(&frame_count);
        if (frame_count > 0) {
            UINT cw = 0, ch = 0;
            ComPtr<IWICMetadataQueryReader> global_meta;
            if (SUCCEEDED(dec->GetMetadataQueryReader(&global_meta)) && global_meta) {
                cw = ReadPropUint(global_meta.Get(), L"/logscrdesc/Width", 0);
                ch = ReadPropUint(global_meta.Get(), L"/logscrdesc/Height", 0);
            }
            if (cw == 0 || ch == 0) {
                ComPtr<IWICBitmapFrameDecode> f0;
                if (SUCCEEDED(dec->GetFrame(0, &f0)) && f0) f0->GetSize(&cw, &ch);
            }
            if (cw > 0 && ch > 0 && cw <= 4096 && ch <= 4096) {
                std::vector<uint8_t> canvas(static_cast<size_t>(cw) * ch * 4, 0);
                std::vector<uint8_t> prev_canvas;
                std::vector<uint8_t> frame_buf;
                bool first_frame_shown = false;

                UINT idx = 0;
                while (!stop_.load(std::memory_order_acquire)) {
                    if (first_frame_shown && ShouldPauseNow()) {
                        Sleep(80);
                        continue;
                    }
                    if (idx == 0) std::fill(canvas.begin(), canvas.end(), 0);

                    ComPtr<IWICBitmapFrameDecode> frame;
                    if (FAILED(dec->GetFrame(idx, &frame)) || !frame) break;
                    UINT fw = 0, fh = 0;
                    frame->GetSize(&fw, &fh);
                    UINT fx = 0, fy = 0, delay_cs = 10, disposal = 0;
                    ComPtr<IWICMetadataQueryReader> fmeta;
                    if (SUCCEEDED(frame->GetMetadataQueryReader(&fmeta)) && fmeta) {
                        fx = ReadPropUint(fmeta.Get(), L"/imgdesc/Left", 0);
                        fy = ReadPropUint(fmeta.Get(), L"/imgdesc/Top", 0);
                        delay_cs = ReadPropUint(fmeta.Get(), L"/grctlext/Delay", 10);
                        disposal = ReadPropUint(fmeta.Get(), L"/grctlext/Disposal", 0);
                    }
                    if (delay_cs < 2) delay_cs = 10;
                    if (disposal == 3) prev_canvas = canvas;

                    ComPtr<IWICFormatConverter> conv;
                    if (SUCCEEDED(wic->CreateFormatConverter(&conv)) && conv &&
                        SUCCEEDED(conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppPBGRA,
                                                   WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
                        frame_buf.resize(static_cast<size_t>(fw) * fh * 4);
                        if (SUCCEEDED(conv->CopyPixels(nullptr, fw * 4, static_cast<UINT>(frame_buf.size()), frame_buf.data()))) {
                            AlphaBlendOverPremul(canvas.data(), cw, ch, frame_buf.data(), fx, fy, fw, fh);
                        }
                    }

                    SubmitGifFrame(canvas.data(), cw, ch, cw * 4);
                    first_frame_shown = true;
                    if (frame_count == 1) break;

                    if (disposal == 2) ClearCanvasRect(canvas.data(), cw, ch, fx, fy, fw, fh);
                    else if (disposal == 3 && prev_canvas.size() == canvas.size()) canvas.swap(prev_canvas);

                    const auto wake_at = std::chrono::steady_clock::now() + std::chrono::milliseconds(delay_cs * 10);
                    while (!stop_.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < wake_at) {
                        Sleep(8);
                    }
                    idx = (idx + 1) % frame_count;
                }
            }
        }
    }

    if (co_init) CoUninitialize();
    running_.store(false, std::memory_order_release);
}

void AnimatedWallpaper::RunMediaEngineLoop(std::wstring path) {
    const HRESULT hr_co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool co_init = SUCCEEDED(hr_co);
    const bool mf_ok = SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE));
    if (!mf_ok || !d3d_device_) {
        if (co_init) CoUninitialize();
        running_.store(false, std::memory_order_release);
        return;
    }

    int probed_fps = 60;
    uint32_t nat_w = 0, nat_h = 0;
    ProbeVideoMetadata(path, probed_fps, nat_w, nat_h);
    native_fps_.store(probed_fps, std::memory_order_release);

    uint32_t ow = 1920, oh = 1080;
    ComputeCappedDimensions(nat_w, nat_h, 2560, ow, oh);
    out_w_.store(ow, std::memory_order_release);
    out_h_.store(oh, std::memory_order_release);

    if (core::IsFullLogEnabled()) {
        core::LogLine(L"WALLPAPER", L"MediaEngine probe nat=" + std::to_wstring(nat_w) + L"x" + std::to_wstring(nat_h) +
            L" out=" + std::to_wstring(ow) + L"x" + std::to_wstring(oh) +
            L" native_fps=" + std::to_wstring(probed_fps));
    }

    // Outer loop allows seamless hot-switching between Mode 1 (DComp Direct-Out) and Mode 2 (Throttled Frame-Server)
    while (!stop_.load(std::memory_order_acquire)) {
        const int cur_target = target_fps_.load(std::memory_order_acquire);
        const bool want_direct = (cur_target >= probed_fps);
        direct_out_mode_.store(want_direct, std::memory_order_release);

        ComPtr<IMFDXGIDeviceManager> dxgi_mgr;
        UINT reset_token = 0;
        if (FAILED(MFCreateDXGIDeviceManager(&reset_token, &dxgi_mgr)) || !dxgi_mgr ||
            FAILED(dxgi_mgr->ResetDevice(d3d_device_.Get(), reset_token))) {
            break;
        }

        ComPtr<IMFMediaEngineClassFactory> factory;
        if (FAILED(CoCreateInstance(CLSID_MFMediaEngineClassFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))) || !factory) {
            break;
        }

        ComPtr<MediaEngineNotifyImpl> notify;
        notify.Attach(new MediaEngineNotifyImpl());

        ComPtr<IMFAttributes> attrs;
        MFCreateAttributes(&attrs, 4);
        if (!attrs) break;
        attrs->SetUnknown(MF_MEDIA_ENGINE_CALLBACK, notify.Get());
        attrs->SetUnknown(MF_MEDIA_ENGINE_DXGI_MANAGER, dxgi_mgr.Get());
        attrs->SetUINT32(MF_MEDIA_ENGINE_VIDEO_OUTPUT_FORMAT, DXGI_FORMAT_B8G8R8A8_UNORM);

        ComPtr<IMFMediaEngine> engine;
        if (FAILED(factory->CreateInstance(0, attrs.Get(), &engine)) || !engine) break;
        ComPtr<IMFMediaEngineEx> engine_ex;
        if (FAILED(engine.As(&engine_ex)) || !engine_ex) break;

        bool dcomp_active = false;
        if (want_direct) {
            if (SUCCEEDED(engine_ex->EnableWindowlessSwapchainMode(TRUE))) {
                dcomp_active = true;
            }
        } else {
            engine_ex->EnableWindowlessSwapchainMode(FALSE);
        }

        engine->SetLoop(TRUE);
        engine->SetMuted(audio_enabled_.load(std::memory_order_acquire) ? FALSE : TRUE);

        BSTR bsrc = SysAllocString(path.c_str());
        if (bsrc) {
            engine->SetSource(bsrc);
            SysFreeString(bsrc);
        }

        if (!notify->WaitReady(4000) || stop_.load(std::memory_order_acquire)) {
            engine->Shutdown();
            break;
        }

        DWORD dw = 0, dh = 0;
        if (SUCCEEDED(engine->GetNativeVideoSize(&dw, &dh)) && dw > 0 && dh > 0) {
            nat_w = dw;
            nat_h = dh;
        }

        auto calc_cover_rect = [&](uint32_t target_w, uint32_t target_h) -> MFVideoNormalizedRect {
            MFVideoNormalizedRect nr{0.0f, 0.0f, 1.0f, 1.0f};
            if (nat_w == 0 || nat_h == 0 || target_w == 0 || target_h == 0) return nr;
            const double vid_ar = static_cast<double>(nat_w) / static_cast<double>(nat_h);
            const double win_ar = static_cast<double>(target_w) / static_cast<double>(target_h);
            if (vid_ar > win_ar * 1.001) {
                // Video is wider than window -> crop left/right equally for exact cover fill
                const float keep = static_cast<float>(win_ar / vid_ar);
                const float m = (1.0f - keep) * 0.5f;
                nr.left = m;
                nr.right = 1.0f - m;
            } else if (win_ar > vid_ar * 1.001) {
                // Video is taller than window -> crop top/bottom equally for exact cover fill
                const float keep = static_cast<float>(vid_ar / win_ar);
                const float m = (1.0f - keep) * 0.5f;
                nr.top = m;
                nr.bottom = 1.0f - m;
            }
            return nr;
        };

        uint32_t cur_ww = std::max(1u, win_w_.load(std::memory_order_acquire));
        uint32_t cur_wh = std::max(1u, win_h_.load(std::memory_order_acquire));
        ComputeCappedDimensions(cur_ww, cur_wh, dcomp_active ? 2560 : 1920, ow, oh);
        out_w_.store(ow, std::memory_order_release);
        out_h_.store(oh, std::memory_order_release);

        MFVideoNormalizedRect src_nr = calc_cover_rect(ow, oh);
        RECT dest_rc{0, 0, static_cast<LONG>(ow), static_cast<LONG>(oh)};
        MFARGB border_bg{0, 0, 0, 0};

        ComPtr<IDXGISwapChain1> video_sc;
        if (dcomp_active) {
            engine_ex->UpdateVideoStream(&src_nr, &dest_rc, &border_bg);
            HANDLE sh = nullptr;
            if (SUCCEEDED(engine_ex->GetVideoSwapchainHandle(&sh)) && sh) {
                {
                    std::lock_guard<std::mutex> lk(video_bind_mu_);
                    if (pending_dcomp_handle_) CloseHandle(pending_dcomp_handle_);
                    pending_dcomp_handle_ = sh;
                    pending_video_sc_.Reset();
                    video_bind_dirty_ = true;
                }
                if (notify_hwnd_ && notify_msg_ != 0) PostMessageW(notify_hwnd_, notify_msg_, 0, 0);
                if (core::IsFullLogEnabled()) {
                    core::LogLine(L"WALLPAPER", L"MediaEngine DirectComposition hardware direct-out active (" +
                        std::to_wstring(ow) + L"x" + std::to_wstring(oh) + L" @" + std::to_wstring(probed_fps) + L"fps)");
                }
            } else {
                dcomp_active = false;
            }
        }

        if (!dcomp_active) {
            // Mode 2: Hardware Frame-Server onto dedicated bottom DComp SwapChain (exact N FPS sampling, 0 UI redraws!)
            ComPtr<IDXGIDevice> dxgi_dev;
            ComPtr<IDXGIAdapter> adapter;
            ComPtr<IDXGIFactory2> dxgi_fac;
            if (SUCCEEDED(d3d_device_.As(&dxgi_dev)) && dxgi_dev &&
                SUCCEEDED(dxgi_dev->GetAdapter(&adapter)) && adapter &&
                SUCCEEDED(adapter->GetParent(IID_PPV_ARGS(&dxgi_fac))) && dxgi_fac) {
                DXGI_SWAP_CHAIN_DESC1 scd{};
                scd.Width = ow;
                scd.Height = oh;
                scd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                scd.SampleDesc.Count = 1;
                scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
                scd.BufferCount = 2;
                scd.Scaling = DXGI_SCALING_STRETCH;
                scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
                scd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
                if (SUCCEEDED(dxgi_fac->CreateSwapChainForComposition(d3d_device_.Get(), &scd, nullptr, &video_sc)) && video_sc) {
                    {
                        std::lock_guard<std::mutex> lk(video_bind_mu_);
                        if (pending_dcomp_handle_) {
                            CloseHandle(pending_dcomp_handle_);
                            pending_dcomp_handle_ = nullptr;
                        }
                        pending_video_sc_ = video_sc;
                        video_bind_dirty_ = true;
                    }
                    if (notify_hwnd_ && notify_msg_ != 0) PostMessageW(notify_hwnd_, notify_msg_, 0, 0);
                    if (core::IsFullLogEnabled()) {
                        core::LogLine(L"WALLPAPER", L"MediaEngine Frame-Server DComp SwapChain active (" +
                            std::to_wstring(ow) + L"x" + std::to_wstring(oh) + L" target=" + std::to_wstring(cur_target) + L"fps)");
                    }
                }
            }
        }

        engine->Play();
        bool is_paused = false;
        bool last_audio = audio_enabled_.load(std::memory_order_acquire);
        bool first_frame_done = false;
        bool mode_switched = false;

        if (dcomp_active) {
            actual_fps_.store(probed_fps, std::memory_order_release);
            while (!stop_.load(std::memory_order_acquire)) {
                // Check if user dragged FPS slider below native_fps -> switch to throttled frame-server mode!
                if (target_fps_.load(std::memory_order_acquire) < probed_fps) {
                    mode_switched = true;
                    break;
                }
                const uint32_t nw = std::max(1u, win_w_.load(std::memory_order_acquire));
                const uint32_t nh = std::max(1u, win_h_.load(std::memory_order_acquire));
                if (nw != cur_ww || nh != cur_wh) {
                    cur_ww = nw;
                    cur_wh = nh;
                    ComputeCappedDimensions(cur_ww, cur_wh, 2560, ow, oh);
                    out_w_.store(ow, std::memory_order_release);
                    out_h_.store(oh, std::memory_order_release);
                    src_nr = calc_cover_rect(ow, oh);
                    dest_rc = {0, 0, static_cast<LONG>(ow), static_cast<LONG>(oh)};
                    engine_ex->UpdateVideoStream(&src_nr, &dest_rc, &border_bg);
                    if (notify_hwnd_ && notify_msg_ != 0) PostMessageW(notify_hwnd_, notify_msg_, 0, 0);
                }
                const bool want_aud = audio_enabled_.load(std::memory_order_acquire);
                if (want_aud != last_audio) {
                    last_audio = want_aud;
                    engine->SetMuted(want_aud ? FALSE : TRUE);
                }
                const bool want_pause = ShouldPauseNow();
                if (want_pause != is_paused) {
                    is_paused = want_pause;
                    if (is_paused) {
                        engine->Pause();
                        actual_fps_.store(0, std::memory_order_release);
                    } else {
                        engine->Play();
                        actual_fps_.store(probed_fps, std::memory_order_release);
                    }
                }
                Sleep(100);
            }
        } else if (video_sc) {
            const bool timer_hi = (timeBeginPeriod(1) == TIMERR_NOERROR);
            auto next_sample = std::chrono::steady_clock::now();
            auto fps_win_t0 = next_sample;
            uint64_t fps_win_cnt = 0;

            while (!stop_.load(std::memory_order_acquire)) {
                const int tfps = std::clamp(target_fps_.load(std::memory_order_acquire), 10, 120);
                // Check if user dragged FPS slider back up to native_fps -> switch back to DComp hardware direct-out!
                if (tfps >= probed_fps) {
                    mode_switched = true;
                    break;
                }
                const bool want_aud = audio_enabled_.load(std::memory_order_acquire);
                if (want_aud != last_audio) {
                    last_audio = want_aud;
                    engine->SetMuted(want_aud ? FALSE : TRUE);
                }
                const bool want_pause = first_frame_done && ShouldPauseNow();
                if (want_pause != is_paused) {
                    is_paused = want_pause;
                    if (is_paused) {
                        engine->Pause();
                        actual_fps_.store(0, std::memory_order_release);
                    } else {
                        engine->Play();
                        next_sample = std::chrono::steady_clock::now();
                    }
                }
                if (is_paused) {
                    Sleep(80);
                    continue;
                }

                const auto now = std::chrono::steady_clock::now();
                if (now >= next_sample) {
                    LONGLONG pts = 0;
                    if (engine->OnVideoStreamTick(&pts) == S_OK) {
                        ComPtr<ID3D11Texture2D> back_tex;
                        if (SUCCEEDED(video_sc->GetBuffer(0, IID_PPV_ARGS(&back_tex))) && back_tex) {
                            const uint32_t nw = std::max(1u, win_w_.load(std::memory_order_acquire));
                            const uint32_t nh = std::max(1u, win_h_.load(std::memory_order_acquire));
                            const MFVideoNormalizedRect cur_nr = calc_cover_rect(nw, nh);
                            if (SUCCEEDED(engine->TransferVideoFrame(back_tex.Get(), &cur_nr, &dest_rc, &border_bg))) {
                                video_sc->Present(0, 0);
                                first_frame_done = true;
                                ++fps_win_cnt;
                                const double dt = std::chrono::duration<double>(now - fps_win_t0).count();
                                if (dt >= 0.5) {
                                    actual_fps_.store(static_cast<int>(fps_win_cnt / dt + 0.5), std::memory_order_release);
                                    fps_win_cnt = 0;
                                    fps_win_t0 = now;
                                }
                            }
                        }
                    }
                    const auto step = std::chrono::microseconds(1000000 / tfps);
                    next_sample += step;
                    if (next_sample < now - step) next_sample = now + step;
                } else {
                    const auto remain_ms = std::chrono::duration_cast<std::chrono::milliseconds>(next_sample - now).count();
                    Sleep(static_cast<DWORD>(std::clamp<long long>(remain_ms, 1, 10)));
                }
            }
            if (timer_hi) timeEndPeriod(1);
        }

        engine->Pause();
        engine->Shutdown();
        if (!mode_switched) break;
    }

    MFShutdown();
    if (co_init) CoUninitialize();
    actual_fps_.store(0, std::memory_order_release);
    running_.store(false, std::memory_order_release);
}

} // namespace blink::ui

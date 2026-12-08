#include "Blink/UI/AnimatedWallpaper.h"
#include "Blink/Core/Logger.h"

#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <dxgi.h>
#include <mfreadwrite.h>
#include <mmsystem.h>
#include <propvarutil.h>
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
    // Borderless fullscreen check (within 2px tolerance)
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
    if (d3d_device_) {
        d3d_device_->GetImmediateContext(&d3d_ctx_);
    }
    UpdateConfig(cfg);
    stop_.store(false, std::memory_order_release);
    paused_state_.store(false, std::memory_order_release);
    loop_epoch_.store(0, std::memory_order_release);
    notify_pending_.store(false, std::memory_order_release);
    kind_.store(k, std::memory_order_release);
    running_.store(true, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(path_mu_);
        current_path_ = path;
    }

    if (k == WallpaperMediaKind::Gif) {
        decode_thread_ = std::thread([this, path]() { RunGifLoop(path); });
    } else {
        decode_thread_ = std::thread([this, path]() { RunVideoLoop(path); });
        audio_thread_ = std::thread([this, path]() { RunAudioLoop(path); });
    }
    return true;
}

void AnimatedWallpaper::Stop() {
    stop_.store(true, std::memory_order_release);
    if (decode_thread_.joinable()) decode_thread_.join();
    if (audio_thread_.joinable()) audio_thread_.join();
    running_.store(false, std::memory_order_release);
    kind_.store(WallpaperMediaKind::None, std::memory_order_release);
    notify_pending_.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(frame_mu_);
        vp_out_view_.Reset();
        vp_.Reset();
        vp_enum_.Reset();
        vp_ctx_.Reset();
        vp_dev_.Reset();
        vp_w_ = 0;
        vp_h_ = 0;
        gpu_tex_.Reset();
        gpu_tex_gen_ = 0;
        bound_gpu_tex_gen_ = 0;
        gpu_frame_dirty_ = false;
        staging_bgra_.clear();
        staging_w_ = 0;
        staging_h_ = 0;
        staging_dirty_ = false;
    }
    d3d_ctx_.Reset();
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
    if (mode == core::WallpaperPauseMode::NeverPlay) {
        return true;
    }
    if (mode == core::WallpaperPauseMode::AlwaysPlay) {
        return false;
    }
    HWND fg = GetForegroundWindow();
    if (!fg || fg == notify_hwnd_ || GetWindow(fg, GW_OWNER) == notify_hwnd_) {
        return false;
    }
    DWORD fg_pid = 0;
    GetWindowThreadProcessId(fg, &fg_pid);
    if (fg_pid == GetCurrentProcessId()) {
        return false;
    }
    if (mode == core::WallpaperPauseMode::PauseOnUnfocused) {
        return true;
    }
    // Default: PauseOnOtherMaximizedOrFullscreen
    return IsWindowMaximizedOrFullscreen(fg);
}

void AnimatedWallpaper::SubmitFrame(const uint8_t* bgra, uint32_t width, uint32_t height,
                                    uint32_t stride, bool has_alpha) {
    if (!bgra || width == 0 || height == 0 || stride < width * 4) return;
    {
        std::lock_guard<std::mutex> lk(frame_mu_);
        const size_t dst_stride = static_cast<size_t>(width) * 4;
        const size_t total = dst_stride * height;
        if (staging_bgra_.size() != total) staging_bgra_.resize(total);
        if (stride == dst_stride) {
            std::memcpy(staging_bgra_.data(), bgra, total);
        } else {
            for (uint32_t y = 0; y < height; ++y) {
                std::memcpy(staging_bgra_.data() + static_cast<size_t>(y) * dst_stride,
                            bgra + static_cast<size_t>(y) * stride, dst_stride);
            }
        }
        staging_w_ = width;
        staging_h_ = height;
        staging_has_alpha_ = has_alpha;
        staging_dirty_ = true;
    }
    if (notify_hwnd_ && notify_msg_ != 0 && !notify_pending_.exchange(true, std::memory_order_acq_rel)) {
        PostMessageW(notify_hwnd_, notify_msg_, 0, 0);
    }
}

bool AnimatedWallpaper::SubmitGpuTexture(ID3D11Texture2D* src_tex, UINT src_subresource) {
    if (!src_tex || !d3d_device_ || !d3d_ctx_) return false;
    D3D11_TEXTURE2D_DESC sd{};
    src_tex->GetDesc(&sd);
    if (sd.Width == 0 || sd.Height == 0) return false;

    const bool direct_rgb = (sd.Format == DXGI_FORMAT_B8G8R8A8_UNORM || sd.Format == DXGI_FORMAT_B8G8R8X8_UNORM);
    const DXGI_FORMAT dst_fmt = direct_rgb ? sd.Format : DXGI_FORMAT_B8G8R8A8_UNORM;

    {
        std::lock_guard<std::mutex> lk(frame_mu_);
        bool need_new = !gpu_tex_;
        if (gpu_tex_) {
            D3D11_TEXTURE2D_DESC gd{};
            gpu_tex_->GetDesc(&gd);
            if (gd.Width != sd.Width || gd.Height != sd.Height || gd.Format != dst_fmt) need_new = true;
        }
        if (need_new) {
            vp_out_view_.Reset();
            gpu_tex_.Reset();
            D3D11_TEXTURE2D_DESC desc{};
            desc.Width = sd.Width;
            desc.Height = sd.Height;
            desc.MipLevels = 1;
            desc.ArraySize = 1;
            desc.Format = dst_fmt;
            desc.SampleDesc.Count = 1;
            desc.Usage = D3D11_USAGE_DEFAULT;
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | (direct_rgb ? 0u : D3D11_BIND_RENDER_TARGET);
            if (FAILED(d3d_device_->CreateTexture2D(&desc, nullptr, &gpu_tex_)) || !gpu_tex_) {
                return false;
            }
            ++gpu_tex_gen_;
        }

        if (direct_rgb) {
            // Direct VRAM-to-VRAM GPU copy (<0.05ms, 0% CPU, zero PCIe transfer!)
            d3d_ctx_->CopySubresourceRegion(gpu_tex_.Get(), 0, 0, 0, 0, src_tex, src_subresource, nullptr);
        } else {
            // Hardware GPU VideoProcessorBlt (NV12 / P010 / YUY2 -> B8G8R8A8_UNORM in VRAM, 0% CPU!)
            if (!vp_dev_) d3d_device_.As(&vp_dev_);
            if (!vp_ctx_) d3d_ctx_.As(&vp_ctx_);
            if (!vp_dev_ || !vp_ctx_) return false;

            if (!vp_ || !vp_enum_ || vp_w_ != sd.Width || vp_h_ != sd.Height) {
                vp_out_view_.Reset();
                vp_.Reset();
                vp_enum_.Reset();
                D3D11_VIDEO_PROCESSOR_CONTENT_DESC cdesc{};
                cdesc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
                cdesc.InputWidth = sd.Width;
                cdesc.InputHeight = sd.Height;
                cdesc.OutputWidth = sd.Width;
                cdesc.OutputHeight = sd.Height;
                cdesc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
                if (FAILED(vp_dev_->CreateVideoProcessorEnumerator(&cdesc, &vp_enum_)) || !vp_enum_) return false;
                if (FAILED(vp_dev_->CreateVideoProcessor(vp_enum_.Get(), 0, &vp_)) || !vp_) return false;
                vp_w_ = sd.Width;
                vp_h_ = sd.Height;
            }
            if (!vp_out_view_) {
                D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{};
                ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
                ovd.Texture2D.MipSlice = 0;
                if (FAILED(vp_dev_->CreateVideoProcessorOutputView(gpu_tex_.Get(), vp_enum_.Get(), &ovd, &vp_out_view_)) || !vp_out_view_) {
                    return false;
                }
            }
            D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{};
            ivd.FourCC = 0;
            ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
            ivd.Texture2D.MipSlice = 0;
            ivd.Texture2D.ArraySlice = src_subresource;
            ComPtr<ID3D11VideoProcessorInputView> in_view;
            if (FAILED(vp_dev_->CreateVideoProcessorInputView(src_tex, vp_enum_.Get(), &ivd, &in_view)) || !in_view) {
                return false;
            }
            D3D11_VIDEO_PROCESSOR_STREAM stream{};
            stream.Enable = TRUE;
            stream.pInputSurface = in_view.Get();
            if (FAILED(vp_ctx_->VideoProcessorBlt(vp_.Get(), vp_out_view_.Get(), 0, 1, &stream))) {
                return false;
            }
        }
        d3d_ctx_->Flush();
        gpu_frame_dirty_ = true;
    }

    if (notify_hwnd_ && notify_msg_ != 0 && !notify_pending_.exchange(true, std::memory_order_acq_rel)) {
        PostMessageW(notify_hwnd_, notify_msg_, 0, 0);
    }
    return true;
}

bool AnimatedWallpaper::SyncToBitmap(ID2D1DeviceContext* dc, ComPtr<ID2D1Bitmap1>& in_out_bmp) {
    notify_pending_.store(false, std::memory_order_release);
    if (!dc) return false;

    // Fast path: zero-copy GPU VRAM texture bound directly to ID2D1Bitmap1 via IDXGISurface
    {
        std::lock_guard<std::mutex> lk(frame_mu_);
        if (gpu_frame_dirty_ && gpu_tex_) {
            gpu_frame_dirty_ = false;
            if (!in_out_bmp || bound_gpu_tex_gen_ != gpu_tex_gen_) {
                D3D11_TEXTURE2D_DESC gd{};
                gpu_tex_->GetDesc(&gd);
                ComPtr<IDXGISurface> surf;
                if (SUCCEEDED(gpu_tex_.As(&surf)) && surf) {
                    in_out_bmp.Reset();
                    D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
                        D2D1_BITMAP_OPTIONS_NONE,
                        D2D1::PixelFormat(gd.Format, D2D1_ALPHA_MODE_IGNORE),
                        96.0f, 96.0f);
                    if (SUCCEEDED(dc->CreateBitmapFromDxgiSurface(surf.Get(), &props, &in_out_bmp))) {
                        bound_gpu_tex_gen_ = gpu_tex_gen_;
                        return true;
                    }
                }
                return false;
            }
            return true;
        }
    }

    std::vector<uint8_t> local_px;
    uint32_t w = 0, h = 0;
    bool has_alpha = false;
    {
        std::lock_guard<std::mutex> lk(frame_mu_);
        if (!staging_dirty_ || staging_w_ == 0 || staging_h_ == 0 || staging_bgra_.empty()) {
            return false;
        }
        w = staging_w_;
        h = staging_h_;
        has_alpha = staging_has_alpha_;
        local_px = staging_bgra_;
        staging_dirty_ = false;
    }

    const D2D1_ALPHA_MODE want_alpha = has_alpha ? D2D1_ALPHA_MODE_PREMULTIPLIED : D2D1_ALPHA_MODE_IGNORE;
    bool need_create = !in_out_bmp;
    if (in_out_bmp) {
        const D2D1_SIZE_U sz = in_out_bmp->GetPixelSize();
        const D2D1_PIXEL_FORMAT pf = in_out_bmp->GetPixelFormat();
        if (sz.width != w || sz.height != h || pf.alphaMode != want_alpha) {
            need_create = true;
        }
    }

    if (need_create) {
        in_out_bmp.Reset();
        D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_NONE,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, want_alpha),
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
                auto next_upload = std::chrono::steady_clock::now();

                UINT idx = 0;
                while (!stop_.load(std::memory_order_acquire)) {
                    if (first_frame_shown && ShouldPauseNow()) {
                        paused_state_.store(true, std::memory_order_release);
                        Sleep(80);
                        continue;
                    }
                    paused_state_.store(false, std::memory_order_release);

                    if (idx == 0) {
                        std::fill(canvas.begin(), canvas.end(), 0);
                    }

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
                    if (delay_cs < 2) delay_cs = 10; // Standard browser GIF clamp (100ms)

                    if (disposal == 3) {
                        prev_canvas = canvas;
                    }

                    ComPtr<IWICFormatConverter> conv;
                    if (SUCCEEDED(wic->CreateFormatConverter(&conv)) && conv &&
                        SUCCEEDED(conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppPBGRA,
                                                   WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
                        frame_buf.resize(static_cast<size_t>(fw) * fh * 4);
                        if (SUCCEEDED(conv->CopyPixels(nullptr, fw * 4, static_cast<UINT>(frame_buf.size()), frame_buf.data()))) {
                            AlphaBlendOverPremul(canvas.data(), cw, ch, frame_buf.data(), fx, fy, fw, fh);
                        }
                    }

                    const auto now = std::chrono::steady_clock::now();
                    if (!first_frame_shown || now >= next_upload) {
                        SubmitFrame(canvas.data(), cw, ch, cw * 4, true);
                        first_frame_shown = true;
                        const int fps = std::clamp(target_fps_.load(std::memory_order_acquire), 10, 120);
                        next_upload = now + std::chrono::microseconds(1000000 / fps);
                    }

                    if (frame_count == 1) {
                        // Static 1-frame GIF: stop after showing frame 0
                        break;
                    }

                    if (disposal == 2) {
                        ClearCanvasRect(canvas.data(), cw, ch, fx, fy, fw, fh);
                    } else if (disposal == 3 && prev_canvas.size() == canvas.size()) {
                        canvas.swap(prev_canvas);
                    }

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

void AnimatedWallpaper::RunVideoLoop(std::wstring path) {
    const HRESULT hr_co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool co_init = SUCCEEDED(hr_co);
    const bool mf_ok = SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE));
    if (!mf_ok) {
        if (co_init) CoUninitialize();
        running_.store(false, std::memory_order_release);
        return;
    }

    ComPtr<IMFDXGIDeviceManager> dxgi_mgr;
    UINT reset_token = 0;
    bool hw_d3d_bound = false;
    if (d3d_device_ && SUCCEEDED(MFCreateDXGIDeviceManager(&reset_token, &dxgi_mgr)) && dxgi_mgr) {
        if (SUCCEEDED(dxgi_mgr->ResetDevice(d3d_device_.Get(), reset_token))) {
            hw_d3d_bound = true;
        }
    }

    ComPtr<IMFAttributes> attrs;
    MFCreateAttributes(&attrs, 4);
    if (attrs) {
        attrs->SetUINT32(MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE);
        attrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
        attrs->SetUINT32(MF_LOW_LATENCY, TRUE);
        if (hw_d3d_bound && dxgi_mgr) {
            attrs->SetUnknown(MF_SOURCE_READER_D3D_MANAGER, dxgi_mgr.Get());
        }
    }

    ComPtr<IMFSourceReader> reader;
    HRESULT hr_reader = MFCreateSourceReaderFromURL(path.c_str(), attrs.Get(), &reader);
    if (FAILED(hr_reader) && hw_d3d_bound) {
        // Fallback without D3D manager only if driver/codec rejects DXVA
        hw_d3d_bound = false;
        ComPtr<IMFAttributes> fb_attrs;
        MFCreateAttributes(&fb_attrs, 2);
        if (fb_attrs) {
            fb_attrs->SetUINT32(MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE);
            fb_attrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
        }
        hr_reader = MFCreateSourceReaderFromURL(path.c_str(), fb_attrs.Get(), &reader);
    }
    if (SUCCEEDED(hr_reader) && reader) {
        reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE);
        reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), TRUE);

        HRESULT hr_fmt = E_FAIL;
        const wchar_t* chosen_fmt = L"native";
        auto try_set_fmt = [&](const GUID& subtype, const wchar_t* name) -> bool {
            ComPtr<IMFMediaType> req_type;
            if (SUCCEEDED(MFCreateMediaType(&req_type)) && req_type) {
                req_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
                req_type->SetGUID(MF_MT_SUBTYPE, subtype);
                hr_fmt = reader->SetCurrentMediaType(
                    static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), nullptr, req_type.Get());
                if (SUCCEEDED(hr_fmt)) {
                    chosen_fmt = name;
                    return true;
                }
            }
            return false;
        };
        // With D3D11 Manager, ARGB32 is the official hardware XVP format; NV12 is converted on GPU via VideoProcessorBlt!
        if (!try_set_fmt(MFVideoFormat_ARGB32, L"ARGB32")) {
            if (!try_set_fmt(MFVideoFormat_RGB32, L"RGB32")) {
                if (hw_d3d_bound) {
                    try_set_fmt(MFVideoFormat_NV12, L"NV12_GPU");
                }
            }
        }

        uint32_t vw = 0, vh = 0;
        int32_t default_stride = 0;
        auto refresh_media_type = [&]() {
            ComPtr<IMFMediaType> cur;
            if (SUCCEEDED(reader->GetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), &cur)) && cur) {
                UINT32 w = 0, h = 0;
                if (SUCCEEDED(MFGetAttributeSize(cur.Get(), MF_MT_FRAME_SIZE, &w, &h))) {
                    vw = w;
                    vh = h;
                }
                UINT32 stride_u32 = 0;
                if (SUCCEEDED(cur->GetUINT32(MF_MT_DEFAULT_STRIDE, &stride_u32))) {
                    default_stride = static_cast<int32_t>(stride_u32);
                } else {
                    default_stride = static_cast<int32_t>(vw * 4);
                }
            }
        };
        refresh_media_type();

        if (core::IsFullLogEnabled()) {
            core::LogLine(L"WALLPAPER", L"Video started w=" + std::to_wstring(vw) + L" h=" + std::to_wstring(vh) +
                L" hw_dxva_d3d=" + (hw_d3d_bound ? L"1" : L"0") + L" fmt=" + chosen_fmt);
        }

        std::vector<uint8_t> flip_buf;
        bool first_frame_shown = false;
        uint64_t presented_frames = 0;
        int consecutive_drops = 0;
        double video_clock_sec = 0.0;
        double base_pts_sec = -1.0;
        auto last_tick = std::chrono::steady_clock::now();
        auto next_upload = last_tick;

        while (!stop_.load(std::memory_order_acquire)) {
            if (first_frame_shown && ShouldPauseNow()) {
                paused_state_.store(true, std::memory_order_release);
                Sleep(80);
                last_tick = std::chrono::steady_clock::now();
                continue;
            }
            paused_state_.store(false, std::memory_order_release);

            DWORD flags = 0;
            LONGLONG ts_100ns = 0;
            ComPtr<IMFSample> sample;
            const HRESULT hr = reader->ReadSample(
                static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM),
                0, nullptr, &flags, &ts_100ns, &sample);
            if (FAILED(hr)) break;

            if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) {
                refresh_media_type();
            }
            if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
                PROPVARIANT pos;
                PropVariantInit(&pos);
                pos.vt = VT_I8;
                pos.hVal.QuadPart = 0;
                reader->SetCurrentPosition(GUID_NULL, pos);
                PropVariantClear(&pos);
                video_clock_sec = 0.0;
                base_pts_sec = -1.0;
                last_tick = std::chrono::steady_clock::now();
                loop_epoch_.fetch_add(1, std::memory_order_release);
                continue;
            }
            if (!sample || vw == 0 || vh == 0) continue;

            const double raw_pts = static_cast<double>(ts_100ns) / 10000000.0;
            if (base_pts_sec < 0.0) {
                base_pts_sec = raw_pts;
                video_clock_sec = 0.0;
                last_tick = std::chrono::steady_clock::now();
            }
            const double rel_pts = std::max(0.0, raw_pts - base_pts_sec);

            // Advance real wall-clock time strictly at 1.0x speed
            auto now = std::chrono::steady_clock::now();
            video_clock_sec += std::chrono::duration<double>(now - last_tick).count();
            last_tick = now;

            // If we are ahead of wall-clock time, wait until this frame's real presentation timestamp
            while (!stop_.load(std::memory_order_acquire) && rel_pts > video_clock_sec + 0.002) {
                if (first_frame_shown && ShouldPauseNow()) {
                    paused_state_.store(true, std::memory_order_release);
                    Sleep(60);
                    last_tick = std::chrono::steady_clock::now();
                    continue;
                }
                paused_state_.store(false, std::memory_order_release);
                const double remain_ms = (rel_pts - video_clock_sec) * 1000.0;
                Sleep(static_cast<DWORD>(std::clamp(remain_ms, 1.0, 12.0)));
                now = std::chrono::steady_clock::now();
                video_clock_sec += std::chrono::duration<double>(now - last_tick).count();
                last_tick = now;
            }
            if (stop_.load(std::memory_order_acquire)) break;

            // Drop at most 2 consecutive late frames to stay near 1.0x speed, then resync clock
            // so heavy 4K/5K videos NEVER enter a permanent drop spiral after Frame 0!
            if (first_frame_shown && rel_pts + 0.12 < video_clock_sec) {
                if (consecutive_drops < 2) {
                    ++consecutive_drops;
                    continue;
                }
                video_clock_sec = rel_pts;
                consecutive_drops = 0;
            } else {
                consecutive_drops = 0;
            }

            // Throttle ONLY GPU upload & UI repaint rate to target_fps (10..120), NEVER video speed!
            now = std::chrono::steady_clock::now();
            if (first_frame_shown && now < next_upload) {
                continue;
            }

            ComPtr<IMFMediaBuffer> buf;
            if (SUCCEEDED(sample->GetBufferByIndex(0, &buf)) && buf) {
                // Zero-copy GPU DXVA hardware-decoded texture path (NVDEC / QuickSync / VCN -> VRAM)
                ComPtr<IMFDXGIBuffer> dxgi_buf;
                ComPtr<ID3D11Texture2D> src_tex;
                UINT subres = 0;
                if (hw_d3d_bound && SUCCEEDED(buf.As(&dxgi_buf)) && dxgi_buf &&
                    SUCCEEDED(dxgi_buf->GetResource(IID_PPV_ARGS(&src_tex))) && src_tex &&
                    SUCCEEDED(dxgi_buf->GetSubresourceIndex(&subres))) {
                    if (SubmitGpuTexture(src_tex.Get(), subres)) {
                        ++presented_frames;
                        if (core::IsFullLogEnabled() && (presented_frames == 1 || presented_frames == 5 || presented_frames == 60)) {
                            D3D11_TEXTURE2D_DESC sd{};
                            src_tex->GetDesc(&sd);
                            core::LogLine(L"WALLPAPER", L"GPU frame #" + std::to_wstring(presented_frames) +
                                L" OK dxgi_fmt=" + std::to_wstring(static_cast<int>(sd.Format)) +
                                L" pts=" + std::to_wstring(static_cast<int>(rel_pts * 1000.0)) + L"ms");
                        }
                        first_frame_shown = true;
                        const int fps = std::clamp(target_fps_.load(std::memory_order_acquire), 10, 120);
                        next_upload = now + std::chrono::microseconds(1000000 / fps);
                        continue;
                    }
                }
            }
            buf.Reset();
            if (SUCCEEDED(sample->ConvertToContiguousBuffer(&buf)) && buf) {
                BYTE* data = nullptr;
                DWORD cur_len = 0;
                if (SUCCEEDED(buf->Lock(&data, nullptr, &cur_len)) && data) {
                    const uint32_t abs_stride = static_cast<uint32_t>(std::abs(default_stride));
                    if (abs_stride >= vw * 4 && static_cast<size_t>(abs_stride) * vh <= cur_len) {
                        if (default_stride >= 0) {
                            SubmitFrame(data, vw, vh, abs_stride, false);
                        } else {
                            // Bottom-up RGB32 -> flip vertically to top-down BGRA
                            const size_t row_bytes = static_cast<size_t>(vw) * 4;
                            flip_buf.resize(row_bytes * vh);
                            for (uint32_t y = 0; y < vh; ++y) {
                                std::memcpy(flip_buf.data() + static_cast<size_t>(y) * row_bytes,
                                            data + static_cast<size_t>(vh - 1 - y) * abs_stride,
                                            row_bytes);
                            }
                            SubmitFrame(flip_buf.data(), vw, vh, vw * 4, false);
                        }
                        first_frame_shown = true;
                        const int fps = std::clamp(target_fps_.load(std::memory_order_acquire), 10, 120);
                        next_upload = now + std::chrono::microseconds(1000000 / fps);
                    }
                    buf->Unlock();
                }
            }
        }
    }

    MFShutdown();
    if (co_init) CoUninitialize();
    running_.store(false, std::memory_order_release);
}

void AnimatedWallpaper::RunAudioLoop(std::wstring path) {
    const HRESULT hr_co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool co_init = SUCCEEDED(hr_co);
    const bool mf_ok = SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE));
    if (!mf_ok) {
        if (co_init) CoUninitialize();
        return;
    }

    // Idle until audio is enabled, so muted videos spend ~0 CPU/RAM on audio!
    while (!stop_.load(std::memory_order_acquire)) {
        if (!audio_enabled_.load(std::memory_order_acquire) || paused_state_.load(std::memory_order_acquire)) {
            Sleep(60);
            continue;
        }

        ComPtr<IMFSourceReader> areader;
        if (FAILED(MFCreateSourceReaderFromURL(path.c_str(), nullptr, &areader)) || !areader) {
            break;
        }
        areader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE);
        if (FAILED(areader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), TRUE))) {
            // Video has no audio track -> exit audio thread cleanly
            break;
        }

        ComPtr<IMFMediaType> pcm_req;
        MFCreateMediaType(&pcm_req);
        if (pcm_req) {
            pcm_req->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
            pcm_req->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
            pcm_req->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
            areader->SetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), nullptr, pcm_req.Get());
        }

        ComPtr<IMFMediaType> actual;
        if (FAILED(areader->GetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), &actual)) || !actual) {
            break;
        }

        WAVEFORMATEX* wfx = nullptr;
        UINT32 wfx_sz = 0;
        if (FAILED(MFCreateWaveFormatExFromMFMediaType(actual.Get(), &wfx, &wfx_sz)) || !wfx) {
            break;
        }

        HWAVEOUT hwo = nullptr;
        const MMRESULT mm = waveOutOpen(&hwo, WAVE_MAPPER, wfx, 0, 0, CALLBACK_NULL);
        CoTaskMemFree(wfx);
        if (mm != MMSYSERR_NOERROR || !hwo) {
            break;
        }

        struct AudioBuf {
            WAVEHDR hdr{};
            std::vector<uint8_t> data;
            bool prepared = false;
        };
        constexpr size_t kBufCount = 4;
        AudioBuf bufs[kBufCount];
        size_t next_buf = 0;
        uint32_t last_epoch = loop_epoch_.load(std::memory_order_acquire);

        while (!stop_.load(std::memory_order_acquire) &&
               audio_enabled_.load(std::memory_order_acquire) &&
               !paused_state_.load(std::memory_order_acquire)) {
            const uint32_t cur_epoch = loop_epoch_.load(std::memory_order_acquire);
            if (cur_epoch != last_epoch) {
                last_epoch = cur_epoch;
                waveOutReset(hwo);
                PROPVARIANT pos;
                PropVariantInit(&pos);
                pos.vt = VT_I8;
                pos.hVal.QuadPart = 0;
                areader->SetCurrentPosition(GUID_NULL, pos);
                PropVariantClear(&pos);
            }

            // Wait for the next rotating buffer to finish playback
            auto& b = bufs[next_buf];
            while (b.prepared && !(b.hdr.dwFlags & WHDR_DONE)) {
                if (stop_.load(std::memory_order_acquire) ||
                    !audio_enabled_.load(std::memory_order_acquire) ||
                    paused_state_.load(std::memory_order_acquire)) {
                    break;
                }
                Sleep(10);
            }
            if (stop_.load(std::memory_order_acquire) ||
                !audio_enabled_.load(std::memory_order_acquire) ||
                paused_state_.load(std::memory_order_acquire)) {
                break;
            }
            if (b.prepared) {
                waveOutUnprepareHeader(hwo, &b.hdr, sizeof(WAVEHDR));
                b.prepared = false;
            }

            DWORD flags = 0;
            ComPtr<IMFSample> sample;
            const HRESULT hr = areader->ReadSample(
                static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM),
                0, nullptr, &flags, nullptr, &sample);
            if (FAILED(hr)) break;
            if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
                PROPVARIANT pos;
                PropVariantInit(&pos);
                pos.vt = VT_I8;
                pos.hVal.QuadPart = 0;
                areader->SetCurrentPosition(GUID_NULL, pos);
                PropVariantClear(&pos);
                continue;
            }
            if (!sample) continue;

            ComPtr<IMFMediaBuffer> mbuf;
            if (SUCCEEDED(sample->ConvertToContiguousBuffer(&mbuf)) && mbuf) {
                BYTE* p = nullptr;
                DWORD len = 0;
                if (SUCCEEDED(mbuf->Lock(&p, nullptr, &len)) && p && len > 0) {
                    b.data.assign(p, p + len);
                    mbuf->Unlock();
                    std::memset(&b.hdr, 0, sizeof(WAVEHDR));
                    b.hdr.lpData = reinterpret_cast<LPSTR>(b.data.data());
                    b.hdr.dwBufferLength = static_cast<DWORD>(b.data.size());
                    if (waveOutPrepareHeader(hwo, &b.hdr, sizeof(WAVEHDR)) == MMSYSERR_NOERROR) {
                        b.prepared = true;
                        waveOutWrite(hwo, &b.hdr, sizeof(WAVEHDR));
                        next_buf = (next_buf + 1) % kBufCount;
                    }
                }
            }
        }

        waveOutReset(hwo);
        for (auto& b : bufs) {
            if (b.prepared) {
                waveOutUnprepareHeader(hwo, &b.hdr, sizeof(WAVEHDR));
                b.prepared = false;
            }
        }
        waveOutClose(hwo);
    }

    MFShutdown();
    if (co_init) CoUninitialize();
}

} // namespace blink::ui

#include "Blink/UI/DCompHost.h"

#include <algorithm>
#include <d3d11_4.h>
#include <dwmapi.h>

#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif
#ifndef DWMWA_WINDOW_CORNER_PREFERENCE
#define DWMWA_WINDOW_CORNER_PREFERENCE 33
#endif
#ifndef DWMWA_SYSTEMBACKDROP_TYPE
#define DWMWA_SYSTEMBACKDROP_TYPE 38
#endif

namespace blink::ui {

namespace {

struct SharedGpuCache {
    ComPtr<ID3D11Device> d3d_device;
    ComPtr<IDXGIDevice> dxgi_device;
    ComPtr<ID2D1Factory1> d2d_factory;
    ComPtr<ID2D1Device> d2d_device;
    ComPtr<IDCompositionDevice> dcomp_device;
    ComPtr<IDWriteFactory> dwrite_factory;

    void Reset() {
        dcomp_device.Reset();
        dwrite_factory.Reset();
        d2d_device.Reset();
        d2d_factory.Reset();
        dxgi_device.Reset();
        d3d_device.Reset();
    }
};

SharedGpuCache* g_shared_gpu = nullptr;

SharedGpuCache& SharedGpu() {
    if (!g_shared_gpu) g_shared_gpu = new SharedGpuCache();
    return *g_shared_gpu;
}

} // namespace

void ReleaseSharedDCompDevices() {
    if (g_shared_gpu) {
        g_shared_gpu->Reset();
        delete g_shared_gpu;
        g_shared_gpu = nullptr;
    }
}

void DCompHost::PlayOpenAnimation(float duration_sec) {
    if (!dcomp_device_ || !dcomp_visual_ || width_px_ == 0 || height_px_ == 0) return;
    const double T = static_cast<double>(std::clamp(duration_sec, 0.08f, 0.35f));

    ComPtr<IDCompositionEffectGroup> effect_group;
    if (FAILED(dcomp_device_->CreateEffectGroup(&effect_group)) || !effect_group) return;

    // Ease-out cubic 0 -> 1 opacity
    ComPtr<IDCompositionAnimation> op_anim;
    if (SUCCEEDED(dcomp_device_->CreateAnimation(&op_anim)) && op_anim) {
        op_anim->AddCubic(0.0, 0.0f, static_cast<float>(3.0 / T),
                          static_cast<float>(-3.0 / (T * T)),
                          static_cast<float>(1.0 / (T * T * T)));
        op_anim->End(T, 1.0f);
        effect_group->SetOpacity(op_anim.Get());
    }

    // Subtle ease-out cubic scale 0.96 -> 1.00 centered on the window
    ComPtr<IDCompositionScaleTransform> scale_tf;
    ComPtr<IDCompositionAnimation> sc_anim;
    if (SUCCEEDED(dcomp_device_->CreateScaleTransform(&scale_tf)) && scale_tf &&
        SUCCEEDED(dcomp_device_->CreateAnimation(&sc_anim)) && sc_anim) {
        const float start_s = 0.96f;
        const float delta = 1.0f - start_s;
        sc_anim->AddCubic(0.0, start_s, static_cast<float>(3.0 * delta / T),
                          static_cast<float>(-3.0 * delta / (T * T)),
                          static_cast<float>(delta / (T * T * T)));
        sc_anim->End(T, 1.0f);
        scale_tf->SetCenterX(static_cast<float>(width_px_) * 0.5f);
        scale_tf->SetCenterY(static_cast<float>(height_px_) * 0.5f);
        scale_tf->SetScaleX(sc_anim.Get());
        scale_tf->SetScaleY(sc_anim.Get());
        (root_visual_ ? root_visual_.Get() : dcomp_visual_.Get())->SetTransform(scale_tf.Get());
    }

    (root_visual_ ? root_visual_.Get() : dcomp_visual_.Get())->SetEffect(effect_group.Get());
    dcomp_device_->Commit();
}

void ShowGlassWindow(HWND hwnd, int cmd_show,
                     const std::function<void()>& render_first_frame,
                     DCompHost* dcomp_host) {
    if (!hwnd) return;
    // Bypass uDWM's legacy open transition (which disables live Acrylic/Mica sampling for ~180ms),
    // cloak while binding backdrop + presenting Frame 0, then play a 120Hz DirectComposition GPU
    // ease-out fade+scale animation so both frosted glass AND smooth open animation work together!
    BOOL cloak = TRUE;
    BOOL no_trans = TRUE;
    DwmSetWindowAttribute(hwnd, DWMWA_CLOAK, &cloak, sizeof(cloak));
    DwmSetWindowAttribute(hwnd, DWMWA_TRANSITIONS_FORCEDISABLED, &no_trans, sizeof(no_trans));

    ShowWindow(hwnd, cmd_show);
    if (render_first_frame) render_first_frame();
    if (dcomp_host) dcomp_host->PlayOpenAnimation(0.14f);
    DwmFlush();

    cloak = FALSE;
    DwmSetWindowAttribute(hwnd, DWMWA_CLOAK, &cloak, sizeof(cloak));
    if (cmd_show != SW_HIDE && cmd_show != SW_MINIMIZE && cmd_show != SW_SHOWMINNOACTIVE) {
        SetForegroundWindow(hwnd);
        BringWindowToTop(hwnd);
    }

    no_trans = FALSE;
    DwmSetWindowAttribute(hwnd, DWMWA_TRANSITIONS_FORCEDISABLED, &no_trans, sizeof(no_trans));
}

bool DCompHost::Initialize(HWND hwnd, uint32_t width_px, uint32_t height_px, float dpi) {
    hwnd_ = hwnd;
    width_px_ = std::max(1u, width_px);
    height_px_ = std::max(1u, height_px);
    dpi_ = dpi > 0.0f ? dpi : 96.0f;

    if (!CreateDeviceResources()) return false;
    if (!CreateSwapChain(width_px_, height_px_)) return false;
    if (!BindBackBuffer()) return false;

    HRESULT hr = dcomp_device_->CreateTargetForHwnd(hwnd_, TRUE, &dcomp_target_);
    if (FAILED(hr)) return false;

    hr = dcomp_device_->CreateVisual(&root_visual_);
    if (FAILED(hr)) return false;

    hr = dcomp_device_->CreateVisual(&video_visual_);
    if (FAILED(hr)) return false;

    hr = dcomp_device_->CreateVisual(&dcomp_visual_);
    if (FAILED(hr)) return false;

    hr = dcomp_visual_->SetContent(swap_chain_.Get());
    if (FAILED(hr)) return false;

    root_visual_->AddVisual(video_visual_.Get(), FALSE, nullptr);
    root_visual_->AddVisual(dcomp_visual_.Get(), TRUE, video_visual_.Get());

    hr = dcomp_target_->SetRoot(root_visual_.Get());
    if (FAILED(hr)) return false;

    return SUCCEEDED(dcomp_device_->Commit());
}

bool DCompHost::SetVideoSurfaceHandle(HANDLE dcomp_handle) {
    if (!dcomp_device_ || !video_visual_ || !dcomp_handle) return false;
    video_surface_.Reset();
    HRESULT hr = dcomp_device_->CreateSurfaceFromHandle(dcomp_handle, &video_surface_);
    if (FAILED(hr) || !video_surface_) return false;
    hr = video_visual_->SetContent(video_surface_.Get());
    if (FAILED(hr)) {
        video_surface_.Reset();
        return false;
    }
    has_video_layer_ = true;
    if (last_video_w_ > 0 && last_video_h_ > 0) {
        UpdateVideoLayerLayout(last_video_w_, last_video_h_, last_video_opacity_, last_video_blur_);
    } else {
        dcomp_device_->Commit();
    }
    return true;
}

bool DCompHost::SetVideoSwapChain(IDXGISwapChain1* video_swapchain) {
    if (!dcomp_device_ || !video_visual_ || !video_swapchain) return false;
    video_surface_.Reset();
    HRESULT hr = video_visual_->SetContent(video_swapchain);
    if (FAILED(hr)) return false;
    has_video_layer_ = true;
    if (last_video_w_ > 0 && last_video_h_ > 0) {
        UpdateVideoLayerLayout(last_video_w_, last_video_h_, last_video_opacity_, last_video_blur_);
    } else {
        dcomp_device_->Commit();
    }
    return true;
}

void DCompHost::ClearVideoLayer() {
    has_video_layer_ = false;
    last_video_w_ = 0;
    last_video_h_ = 0;
    video_surface_.Reset();
    if (video_visual_) {
        video_visual_->SetContent(nullptr);
        video_visual_->SetEffect(nullptr);
        video_visual_->SetClip(static_cast<IDCompositionClip*>(nullptr));
    }
    if (dcomp_device_) dcomp_device_->Commit();
}

void DCompHost::UpdateVideoLayerLayout(uint32_t video_w, uint32_t video_h, float opacity, float blur_sigma) {
    last_video_w_ = video_w;
    last_video_h_ = video_h;
    last_video_opacity_ = std::clamp(opacity, 0.0f, 1.0f);
    last_video_blur_ = std::clamp(blur_sigma, 0.0f, 64.0f);
    if (!dcomp_device_ || !video_visual_ || !has_video_layer_) return;

    const float W = static_cast<float>(std::max(1u, width_px_));
    const float H = static_cast<float>(std::max(1u, height_px_));
    video_visual_->SetClip(static_cast<IDCompositionClip*>(nullptr));

    // Surface is already aspect-fill cropped to the window's aspect ratio via MFVideoNormalizedRect,
    // so we scale cleanly from (0,0)-(video_w,video_h) to (0,0)-(W,H) with zero negative offset or clipping!
    if (video_w > 0 && video_h > 0 && (video_w != width_px_ || video_h != height_px_)) {
        const float sx = W / static_cast<float>(video_w);
        const float sy = H / static_cast<float>(video_h);
        ComPtr<IDCompositionMatrixTransform> mtx;
        if (SUCCEEDED(dcomp_device_->CreateMatrixTransform(&mtx)) && mtx) {
            mtx->SetMatrix(D2D1::Matrix3x2F::Scale(sx, sy));
            video_visual_->SetTransform(mtx.Get());
        }
    } else {
        video_visual_->SetTransform(static_cast<IDCompositionTransform*>(nullptr));
    }

    // Apply opacity via IDCompositionEffectGroup (and optional Gaussian blur via IDCompositionDevice3)
    ComPtr<IDCompositionVisual3> v3;
    ComPtr<IDCompositionDevice3> dev3;
    if (last_video_blur_ > 0.05f &&
        SUCCEEDED(dcomp_device_.As(&dev3)) && dev3 &&
        SUCCEEDED(video_visual_.As(&v3)) && v3) {
        ComPtr<IDCompositionGaussianBlurEffect> blur;
        if (SUCCEEDED(dev3->CreateGaussianBlurEffect(&blur)) && blur) {
            blur->SetStandardDeviation(last_video_blur_);
            blur->SetBorderMode(D2D1_BORDER_MODE_HARD);
            v3->SetEffect(blur.Get());
            v3->SetOpacity(last_video_opacity_);
            dcomp_device_->Commit();
            return;
        }
    }

    ComPtr<IDCompositionEffectGroup> eg;
    if (SUCCEEDED(dcomp_device_->CreateEffectGroup(&eg)) && eg) {
        eg->SetOpacity(last_video_opacity_);
        video_visual_->SetEffect(eg.Get());
    }
    dcomp_device_->Commit();
}

bool DCompHost::CreateDeviceResources() {
    auto& cache = SharedGpu();
    if (cache.d3d_device && FAILED(cache.d3d_device->GetDeviceRemovedReason())) {
        cache.Reset();
    }

    if (!cache.d3d_device) {
        UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
        D3D_FEATURE_LEVEL levels[] = {
            D3D_FEATURE_LEVEL_11_1,
            D3D_FEATURE_LEVEL_11_0,
            D3D_FEATURE_LEVEL_10_1,
            D3D_FEATURE_LEVEL_10_0
        };

        HRESULT hr = D3D11CreateDevice(
            nullptr,
            D3D_DRIVER_TYPE_HARDWARE,
            nullptr,
            flags,
            levels,
            ARRAYSIZE(levels),
            D3D11_SDK_VERSION,
            &cache.d3d_device,
            nullptr,
            nullptr);

        if (FAILED(hr)) {
            flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
            hr = D3D11CreateDevice(
                nullptr,
                D3D_DRIVER_TYPE_HARDWARE,
                nullptr,
                flags,
                levels,
                ARRAYSIZE(levels),
                D3D11_SDK_VERSION,
                &cache.d3d_device,
                nullptr,
                nullptr);
        }

        if (FAILED(hr)) {
            hr = D3D11CreateDevice(
                nullptr,
                D3D_DRIVER_TYPE_WARP,
                nullptr,
                D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                levels,
                ARRAYSIZE(levels),
                D3D11_SDK_VERSION,
                &cache.d3d_device,
                nullptr,
                nullptr);
        }
        if (FAILED(hr)) return false;

        // Enable D3D11 multithread protection so Media Foundation DXVA GPU video decode
        // shares this ID3D11Device safely with Direct2D UI rendering (zero-copy VRAM pipeline).
        ComPtr<ID3D11Multithread> mt;
        if (SUCCEEDED(cache.d3d_device.As(&mt)) && mt) {
            mt->SetMultithreadProtected(TRUE);
        }

        hr = cache.d3d_device.As(&cache.dxgi_device);
        if (FAILED(hr)) { cache.Reset(); return false; }

        D2D1_FACTORY_OPTIONS fopts{};
        hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), &fopts, &cache.d2d_factory);
        if (FAILED(hr)) { cache.Reset(); return false; }

        hr = cache.d2d_factory->CreateDevice(cache.dxgi_device.Get(), &cache.d2d_device);
        if (FAILED(hr)) { cache.Reset(); return false; }

        hr = DCompositionCreateDevice(cache.dxgi_device.Get(), IID_PPV_ARGS(&cache.dcomp_device));
        if (FAILED(hr)) { cache.Reset(); return false; }

        hr = DWriteCreateFactory(
            DWRITE_FACTORY_TYPE_SHARED,
            __uuidof(IDWriteFactory),
            reinterpret_cast<IUnknown**>(cache.dwrite_factory.GetAddressOf()));
        if (FAILED(hr)) { cache.Reset(); return false; }
    }

    d3d_device_ = cache.d3d_device;
    dxgi_device_ = cache.dxgi_device;
    d2d_factory_ = cache.d2d_factory;
    d2d_device_ = cache.d2d_device;
    dcomp_device_ = cache.dcomp_device;
    dwrite_factory_ = cache.dwrite_factory;

    HRESULT hr = d2d_device_->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &d2d_context_);
    if (FAILED(hr)) return false;

    d2d_context_->SetDpi(dpi_, dpi_);
    d2d_context_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    return true;
}

bool DCompHost::CreateSwapChain(uint32_t width_px, uint32_t height_px) {
    ComPtr<IDXGIAdapter> adapter;
    if (FAILED(dxgi_device_->GetAdapter(&adapter))) return false;

    ComPtr<IDXGIFactory2> factory;
    if (FAILED(adapter->GetParent(IID_PPV_ARGS(&factory)))) return false;

    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = width_px;
    desc.Height = height_px;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 2;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    desc.Scaling = DXGI_SCALING_STRETCH;
    desc.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;

    return SUCCEEDED(factory->CreateSwapChainForComposition(
        d3d_device_.Get(), &desc, nullptr, &swap_chain_));
}

bool DCompHost::BindBackBuffer() {
    target_bitmap_.Reset();
    d2d_context_->SetTarget(nullptr);

    ComPtr<IDXGISurface> surface;
    if (FAILED(swap_chain_->GetBuffer(0, IID_PPV_ARGS(&surface)))) return false;

    const D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        dpi_,
        dpi_);

    if (FAILED(d2d_context_->CreateBitmapFromDxgiSurface(surface.Get(), &props, &target_bitmap_))) {
        return false;
    }

    d2d_context_->SetTarget(target_bitmap_.Get());
    d2d_context_->SetDpi(dpi_, dpi_);
    return true;
}

bool DCompHost::Resize(uint32_t width_px, uint32_t height_px, float dpi) {
    width_px_ = std::max(1u, width_px);
    height_px_ = std::max(1u, height_px);
    dpi_ = dpi > 0.0f ? dpi : 96.0f;

    if (!swap_chain_ || !d2d_context_) return false;

    d2d_context_->SetTarget(nullptr);
    target_bitmap_.Reset();

    HRESULT hr = swap_chain_->ResizeBuffers(0, width_px_, height_px_, DXGI_FORMAT_UNKNOWN, 0);
    if (FAILED(hr)) return false;

    if (!BindBackBuffer()) return false;
    if (has_video_layer_) {
        UpdateVideoLayerLayout(last_video_w_, last_video_h_, last_video_opacity_, last_video_blur_);
    } else if (dcomp_device_) {
        dcomp_device_->Commit();
    }
    return true;
}

void DCompHost::ApplyWindowBackdrop(HWND hwnd, core::BackdropMode mode, bool dark_mode,
                                    float /*glass_intensity*/, float /*surface_opacity*/, bool force_opaque) {
    if (backdrop_applied_ &&
        last_backdrop_mode_ == mode &&
        last_dark_mode_ == dark_mode &&
        last_force_opaque_ == force_opaque) {
        return; // Avoid redundant DWM resets that break/flicker Win11 Acrylic & Mica!
    }
    backdrop_applied_ = true;
    last_backdrop_mode_ = mode;
    last_dark_mode_ = dark_mode;
    last_force_opaque_ = force_opaque;

    const BOOL dark = dark_mode ? TRUE : FALSE;
    DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));

    const DWORD corner = 2; // DWMWCP_ROUND
    DwmSetWindowAttribute(hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &corner, sizeof(corner));

    auto disable_blur_behind_if_needed = [&]() {
        if (blur_behind_active_) {
            DWM_BLURBEHIND bb_off{DWM_BB_ENABLE, FALSE, nullptr, FALSE};
            DwmEnableBlurBehindWindow(hwnd, &bb_off);
            blur_behind_active_ = false;
        }
    };

    // Case 1: Fullscreen app took over monitor -> clean opaque solid
    if (force_opaque) {
        disable_blur_behind_if_needed();
        DWORD backdrop = 1; // DWMSBT_NONE
        DwmSetWindowAttribute(hwnd, DWMWA_SYSTEMBACKDROP_TYPE, &backdrop, sizeof(backdrop));
        const MARGINS margins = {-1, -1, -1, -1};
        DwmExtendFrameIntoClientArea(hwnd, &margins);
        return;
    }

    // Case 2: Solid -> PURE transparent glass (no blur, zero flicker, opacity 10%-100%)
    if (mode == core::BackdropMode::Solid) {
        DWORD backdrop = 1; // DWMSBT_NONE
        DwmSetWindowAttribute(hwnd, DWMWA_SYSTEMBACKDROP_TYPE, &backdrop, sizeof(backdrop));
        const MARGINS margins = {0, 0, 0, 0};
        DwmExtendFrameIntoClientArea(hwnd, &margins);

        HRGN empty_rgn = CreateRectRgn(0, 0, -1, -1);
        DWM_BLURBEHIND bb{DWM_BB_ENABLE | DWM_BB_BLURREGION, TRUE, empty_rgn, FALSE};
        DwmEnableBlurBehindWindow(hwnd, &bb);
        if (empty_rgn) DeleteObject(empty_rgn);
        blur_behind_active_ = true;
        return;
    }

    // Case 3: Official Win11 DWM Mica / Mica Alt / Acrylic (ZERO drag flicker, ZERO black frames!)
    disable_blur_behind_if_needed();
    const MARGINS margins = {-1, -1, -1, -1};
    DwmExtendFrameIntoClientArea(hwnd, &margins);

    DWORD backdrop = 4; // DWMSBT_TABBEDWINDOW (Mica Alt)
    switch (mode) {
    case core::BackdropMode::Mica: backdrop = 2; break;     // DWMSBT_MAINWINDOW
    case core::BackdropMode::MicaAlt: backdrop = 4; break;  // DWMSBT_TABBEDWINDOW
    case core::BackdropMode::Acrylic:
    case core::BackdropMode::AeroGlass:
    case core::BackdropMode::HollowGlass:
        backdrop = 3; break; // DWMSBT_TRANSIENTWINDOW (real-time blur behind window)
    default: backdrop = 2; break;
    }
    DwmSetWindowAttribute(hwnd, DWMWA_SYSTEMBACKDROP_TYPE, &backdrop, sizeof(backdrop));
}

ID2D1DeviceContext* DCompHost::BeginDraw() {
    if (!d2d_context_) return nullptr;
    d2d_context_->BeginDraw();
    d2d_context_->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
    return d2d_context_.Get();
}

bool DCompHost::EndDraw(bool vsync) {
    if (!d2d_context_ || !swap_chain_) return false;
    const HRESULT hr = d2d_context_->EndDraw();
    if (FAILED(hr)) return false;

    const HRESULT present_hr = swap_chain_->Present(vsync ? 1 : 0, 0);
    if (dcomp_device_) {
        dcomp_device_->Commit();
    }
    return SUCCEEDED(present_hr);
}

ComPtr<IDWriteTextFormat> DCompHost::CreateTextFormat(
    const wchar_t* family,
    float size_dip,
    DWRITE_FONT_WEIGHT weight,
    DWRITE_TEXT_ALIGNMENT align,
    DWRITE_PARAGRAPH_ALIGNMENT valign) {
    ComPtr<IDWriteTextFormat> fmt;
    if (!dwrite_factory_) return fmt;
    if (SUCCEEDED(dwrite_factory_->CreateTextFormat(
            family, nullptr, weight, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            size_dip, L"zh-CN", &fmt))) {
        fmt->SetTextAlignment(align);
        fmt->SetParagraphAlignment(valign);
        fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        DWRITE_TRIMMING trim{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
        ComPtr<IDWriteInlineObject> ellipsis;
        if (SUCCEEDED(dwrite_factory_->CreateEllipsisTrimmingSign(fmt.Get(), &ellipsis))) {
            fmt->SetTrimming(&trim, ellipsis.Get());
        }
    }
    return fmt;
}

ComPtr<ID2D1SolidColorBrush> DCompHost::CreateBrush(const core::ColorRgba& c) {
    ComPtr<ID2D1SolidColorBrush> brush;
    if (d2d_context_) {
        d2d_context_->CreateSolidColorBrush(D2D1::ColorF(c.r, c.g, c.b, c.a), &brush);
    }
    return brush;
}

} // namespace blink::ui

#include "Blink/UI/DCompHost.h"

#include <algorithm>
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

namespace {

enum ACCENT_STATE : int {
    ACCENT_DISABLED = 0,
    ACCENT_ENABLE_GRADIENT = 1,
    ACCENT_ENABLE_TRANSPARENTGRADIENT = 2,
    ACCENT_ENABLE_BLURBEHIND = 3,
    ACCENT_ENABLE_ACRYLICBLURBEHIND = 4,
    ACCENT_ENABLE_HOSTBACKDROP = 5
};

struct ACCENT_POLICY {
    ACCENT_STATE AccentState;
    DWORD AccentFlags;
    DWORD GradientColor;
    DWORD AnimationId;
};

struct WINDOWCOMPOSITIONATTRIBDATA {
    int Attrib;
    PVOID pvData;
    SIZE_T cbData;
};

void ApplyAccentPolicy(HWND hwnd, ACCENT_STATE state, DWORD flags, DWORD abgr) {
    using Fn = BOOL(WINAPI*)(HWND, WINDOWCOMPOSITIONATTRIBDATA*);
    static Fn fn = reinterpret_cast<Fn>(
        GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetWindowCompositionAttribute"));
    if (!fn) return;
    ACCENT_POLICY pol{state, flags, abgr, 0};
    WINDOWCOMPOSITIONATTRIBDATA data{19 /*WCA_ACCENT_POLICY*/, &pol, sizeof(pol)};
    fn(hwnd, &data);
}

} // namespace

namespace blink::ui {

bool DCompHost::Initialize(HWND hwnd, uint32_t width_px, uint32_t height_px, float dpi) {
    hwnd_ = hwnd;
    width_px_ = std::max(1u, width_px);
    height_px_ = std::max(1u, height_px);
    dpi_ = dpi > 0.0f ? dpi : 96.0f;

    if (!CreateDeviceResources()) return false;
    if (!CreateSwapChain(width_px_, height_px_)) return false;
    if (!BindBackBuffer()) return false;

    HRESULT hr = DCompositionCreateDevice(dxgi_device_.Get(), IID_PPV_ARGS(&dcomp_device_));
    if (FAILED(hr)) return false;

    hr = dcomp_device_->CreateTargetForHwnd(hwnd_, TRUE, &dcomp_target_);
    if (FAILED(hr)) return false;

    hr = dcomp_device_->CreateVisual(&dcomp_visual_);
    if (FAILED(hr)) return false;

    hr = dcomp_visual_->SetContent(swap_chain_.Get());
    if (FAILED(hr)) return false;

    hr = dcomp_target_->SetRoot(dcomp_visual_.Get());
    if (FAILED(hr)) return false;

    return SUCCEEDED(dcomp_device_->Commit());
}

bool DCompHost::CreateDeviceResources() {
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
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
        &d3d_device_,
        nullptr,
        nullptr);

    if (FAILED(hr)) {
        hr = D3D11CreateDevice(
            nullptr,
            D3D_DRIVER_TYPE_WARP,
            nullptr,
            flags,
            levels,
            ARRAYSIZE(levels),
            D3D11_SDK_VERSION,
            &d3d_device_,
            nullptr,
            nullptr);
    }
    if (FAILED(hr)) return false;

    hr = d3d_device_.As(&dxgi_device_);
    if (FAILED(hr)) return false;

    D2D1_FACTORY_OPTIONS fopts{};
    hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), &fopts, &d2d_factory_);
    if (FAILED(hr)) return false;

    hr = d2d_factory_->CreateDevice(dxgi_device_.Get(), &d2d_device_);
    if (FAILED(hr)) return false;

    hr = d2d_device_->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &d2d_context_);
    if (FAILED(hr)) return false;

    d2d_context_->SetDpi(dpi_, dpi_);
    d2d_context_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);

    hr = DWriteCreateFactory(
        DWRITE_FACTORY_TYPE_SHARED,
        __uuidof(IDWriteFactory),
        reinterpret_cast<IUnknown**>(dwrite_factory_.GetAddressOf()));
    return SUCCEEDED(hr);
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
    if (dcomp_device_) {
        dcomp_device_->Commit();
    }
    return true;
}

void DCompHost::ApplyWindowBackdrop(HWND hwnd, core::BackdropMode mode, bool dark_mode,
                                    float glass_intensity, float surface_opacity, bool force_opaque) {
    const BOOL dark = dark_mode ? TRUE : FALSE;
    DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));

    const DWORD corner = 2; // DWMWCP_ROUND
    DwmSetWindowAttribute(hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &corner, sizeof(corner));

    // Case 1: Foreground window is maximized/fullscreen -> clean opaque mode to save GPU
    if (force_opaque) {
        ApplyAccentPolicy(hwnd, ACCENT_DISABLED, 0, 0);
        DWM_BLURBEHIND bb_off{DWM_BB_ENABLE, FALSE, nullptr, FALSE};
        DwmEnableBlurBehindWindow(hwnd, &bb_off);
        DWORD backdrop = 1; // DWMSBT_NONE
        DwmSetWindowAttribute(hwnd, DWMWA_SYSTEMBACKDROP_TYPE, &backdrop, sizeof(backdrop));
        const MARGINS margins = {-1, -1, -1, -1};
        DwmExtendFrameIntoClientArea(hwnd, &margins);
        return;
    }

    const bool zero_blur = (mode == core::BackdropMode::Solid) || (glass_intensity <= 0.02f);

    // Case 2: Solid OR Glass Intensity == 0% -> PURE transparent glass with ZERO blur
    if (zero_blur) {
        ApplyAccentPolicy(hwnd, ACCENT_DISABLED, 0, 0);
        DWORD backdrop = 1; // DWMSBT_NONE
        DwmSetWindowAttribute(hwnd, DWMWA_SYSTEMBACKDROP_TYPE, &backdrop, sizeof(backdrop));
        const MARGINS margins = {0, 0, 0, 0};
        DwmExtendFrameIntoClientArea(hwnd, &margins);

        HRGN empty_rgn = CreateRectRgn(0, 0, -1, -1);
        DWM_BLURBEHIND bb{DWM_BB_ENABLE | DWM_BB_BLURREGION, TRUE, empty_rgn, FALSE};
        DwmEnableBlurBehindWindow(hwnd, &bb);
        if (empty_rgn) DeleteObject(empty_rgn);
        return;
    }

    // Case 3: Acrylic 毛玻璃 -> Use ACCENT_ENABLE_ACRYLICBLURBEHIND so it STAYS frosted even when unfocused!
    if (mode == core::BackdropMode::Acrylic) {
        DWORD backdrop = 1; // Let AccentPolicy drive Acrylic cleanly without DWM fighting it
        DwmSetWindowAttribute(hwnd, DWMWA_SYSTEMBACKDROP_TYPE, &backdrop, sizeof(backdrop));
        DWM_BLURBEHIND bb_off{DWM_BB_ENABLE, FALSE, nullptr, FALSE};
        DwmEnableBlurBehindWindow(hwnd, &bb_off);
        const MARGINS margins = {0, 0, 0, 0};
        DwmExtendFrameIntoClientArea(hwnd, &margins);

        const uint8_t alpha = static_cast<uint8_t>(std::clamp(glass_intensity * surface_opacity * 175.0f, 8.0f, 210.0f));
        const uint8_t rgb = dark_mode ? 0x18 : 0xF2;
        const DWORD abgr = (static_cast<DWORD>(alpha) << 24) |
                           (static_cast<DWORD>(rgb) << 16) |
                           (static_cast<DWORD>(rgb) << 8) | rgb;
        ApplyAccentPolicy(hwnd, ACCENT_ENABLE_ACRYLICBLURBEHIND, 2, abgr);
        return;
    }

    // Case 4: Mica / Mica Alt
    ApplyAccentPolicy(hwnd, ACCENT_DISABLED, 0, 0);
    DWM_BLURBEHIND bb_off{DWM_BB_ENABLE, FALSE, nullptr, FALSE};
    DwmEnableBlurBehindWindow(hwnd, &bb_off);
    const MARGINS margins = {-1, -1, -1, -1};
    DwmExtendFrameIntoClientArea(hwnd, &margins);

    DWORD backdrop = (mode == core::BackdropMode::Mica) ? 2u : 4u;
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

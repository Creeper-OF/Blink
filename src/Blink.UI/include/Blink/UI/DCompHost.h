#pragma once

#include "Blink/Core/Theme.h"

#include <cstdint>
#include <functional>
#include <d2d1_1.h>
#include <d3d11_1.h>
#include <dcomp.h>
#include <dwrite_3.h>
#include <dxgi1_3.h>
#include <wrl/client.h>

namespace blink::ui {

using Microsoft::WRL::ComPtr;

// Owns D3D11 + Direct2D 1.1 + DirectWrite + DirectComposition swapchain bound to an HWND.
// Renders premultiplied alpha directly over Win11 DWM Mica / Acrylic backdrops.
class DCompHost final {
public:
    DCompHost() = default;
    ~DCompHost() = default;

    DCompHost(const DCompHost&) = delete;
    DCompHost& operator=(const DCompHost&) = delete;

    bool Initialize(HWND hwnd, uint32_t width_px, uint32_t height_px, float dpi);
    bool Resize(uint32_t width_px, uint32_t height_px, float dpi);
    void ApplyWindowBackdrop(HWND hwnd, core::BackdropMode mode, bool dark_mode,
                             float glass_intensity = 0.65f, float surface_opacity = 0.72f,
                             bool force_opaque = false);

    ID2D1DeviceContext* BeginDraw();
    bool EndDraw(bool vsync = true);
    void PlayOpenAnimation(float duration_sec = 0.14f);

    IDWriteFactory* DWrite() const noexcept { return dwrite_factory_.Get(); }
    ID2D1DeviceContext* Context() const noexcept { return d2d_context_.Get(); }
    ID3D11Device* D3DDevice() const noexcept { return d3d_device_.Get(); }
    IDXGIDevice* DxgiDevice() const noexcept { return dxgi_device_.Get(); }
    uint32_t WidthPx() const noexcept { return width_px_; }
    uint32_t HeightPx() const noexcept { return height_px_; }

    // DirectComposition bottom hardware video layer (zero Blink UI redraws!)
    bool SetVideoSurfaceHandle(HANDLE dcomp_handle);
    bool SetVideoSwapChain(IDXGISwapChain1* video_swapchain);
    void ClearVideoLayer();
    void UpdateVideoLayerLayout(uint32_t video_w, uint32_t video_h, float opacity, float blur_sigma);
    bool HasVideoLayer() const noexcept { return has_video_layer_; }
    float Dpi() const noexcept { return dpi_; }
    float WidthDip() const noexcept { return static_cast<float>(width_px_) * 96.0f / dpi_; }
    float HeightDip() const noexcept { return static_cast<float>(height_px_) * 96.0f / dpi_; }

    ComPtr<IDWriteTextFormat> CreateTextFormat(
        const wchar_t* family,
        float size_dip,
        DWRITE_FONT_WEIGHT weight = DWRITE_FONT_WEIGHT_NORMAL,
        DWRITE_TEXT_ALIGNMENT align = DWRITE_TEXT_ALIGNMENT_LEADING,
        DWRITE_PARAGRAPH_ALIGNMENT valign = DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    ComPtr<ID2D1SolidColorBrush> CreateBrush(const core::ColorRgba& c);

private:
    bool CreateDeviceResources();
    bool CreateSwapChain(uint32_t width_px, uint32_t height_px);
    bool BindBackBuffer();

    HWND hwnd_ = nullptr;
    uint32_t width_px_ = 1;
    uint32_t height_px_ = 1;
    float dpi_ = 96.0f;

    ComPtr<ID3D11Device> d3d_device_;
    ComPtr<IDXGIDevice> dxgi_device_;
    ComPtr<ID2D1Factory1> d2d_factory_;
    ComPtr<ID2D1Device> d2d_device_;
    ComPtr<ID2D1DeviceContext> d2d_context_;
    ComPtr<IDWriteFactory> dwrite_factory_;

    ComPtr<IDXGISwapChain1> swap_chain_;
    ComPtr<ID2D1Bitmap1> target_bitmap_;
    ComPtr<IDCompositionDevice> dcomp_device_;
    ComPtr<IDCompositionTarget> dcomp_target_;
    ComPtr<IDCompositionVisual> root_visual_;
    ComPtr<IDCompositionVisual> video_visual_;
    ComPtr<IDCompositionVisual> dcomp_visual_;
    ComPtr<IUnknown> video_surface_;
    bool has_video_layer_ = false;
    uint32_t last_video_w_ = 0;
    uint32_t last_video_h_ = 0;
    float last_video_opacity_ = 1.0f;
    float last_video_blur_ = 0.0f;

    bool backdrop_applied_ = false;
    core::BackdropMode last_backdrop_mode_ = core::BackdropMode::Mica;
    bool last_dark_mode_ = true;
    bool last_force_opaque_ = false;
    bool blur_behind_active_ = false;
};

// Releases process-wide shared D3D11/D2D1/DComp/DWrite devices before OleUninitialize().
void ReleaseSharedDCompDevices();

// Shows a Win11 Acrylic/Mica DirectComposition window via DWMWA_CLOAK + DWMWA_TRANSITIONS_FORCEDISABLED
// so the live frosted-glass backdrop and first frame are 100% composited before the window becomes visible
// (eliminates Win11's transparent-during-open-animation blur delay across all Blink windows).
void ShowGlassWindow(HWND hwnd, int cmd_show,
                     const std::function<void()>& render_first_frame = nullptr,
                     DCompHost* dcomp_host = nullptr);

} // namespace blink::ui

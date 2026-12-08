#pragma once

#include "Blink/Core/Settings.h"

#include <d2d1_1.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <windows.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace blink::ui {

class DCompHost;

enum class WallpaperMediaKind : uint8_t {
    None = 0,
    StaticImage,
    Gif,
    Video
};

WallpaperMediaKind DetectWallpaperMediaKind(const std::wstring& path);
bool IsVideoWallpaperPath(const std::wstring& path);
bool IsGifWallpaperPath(const std::wstring& path);

struct WallpaperPlaybackConfig {
    bool audio_enabled = false;
    core::WallpaperPauseMode pause_mode = core::WallpaperPauseMode::PauseOnOtherMaximizedOrFullscreen;
    int target_fps = 60; // 10..native_fps; >= native_fps uses DComp zero-redraw hardware direct-out!
};

// Hardware-accelerated background engine:
// - Video: Windows IMFMediaEngineEx (NVDEC / AMD VCN / Intel QuickSync):
//     * target_fps >= native_fps -> DirectComposition Windowless Swapchain (0% CPU, 0 UI redraws!)
//     * target_fps <  native_fps -> Hardware Frame-Server TransferVideoFrame onto dedicated
//                                   DComp bottom IDXGISwapChain1 (exact N FPS sampling, STILL 0 UI redraws!)
// - GIF:   WIC multi-frame canvas compositor with disposal & delay support.
class AnimatedWallpaper {
public:
    AnimatedWallpaper() = default;
    ~AnimatedWallpaper();

    AnimatedWallpaper(const AnimatedWallpaper&) = delete;
    AnimatedWallpaper& operator=(const AnimatedWallpaper&) = delete;

    bool Start(const std::wstring& path, HWND notify_hwnd, UINT notify_msg,
               const WallpaperPlaybackConfig& cfg, ID3D11Device* d3d_device = nullptr);

    void UpdateConfig(const WallpaperPlaybackConfig& cfg);
    void NotifyWindowSize(uint32_t width_px, uint32_t height_px);
    void Stop();

    // Called on UI thread when notify_msg arrives:
    // - For Video: binds DComp surface handle or dedicated video swapchain to DCompHost's bottom layer
    //              and returns false (no Blink UI redraw needed after binding!).
    // - For GIF:   uploads latest composited frame into in_out_bmp and returns true (redraw needed).
    bool SyncToHostAndBitmap(DCompHost& host, Microsoft::WRL::ComPtr<ID2D1Bitmap1>& in_out_bmp,
                             float opacity, float blur_sigma);

    bool IsRunning() const noexcept { return running_.load(std::memory_order_acquire); }
    WallpaperMediaKind MediaKind() const noexcept { return kind_.load(std::memory_order_acquire); }
    int NativeFps() const noexcept { return native_fps_.load(std::memory_order_acquire); }
    int ActualFps() const noexcept { return actual_fps_.load(std::memory_order_acquire); }
    bool IsDirectOutMode() const noexcept { return direct_out_mode_.load(std::memory_order_acquire); }
    uint32_t OutputWidth() const noexcept { return out_w_.load(std::memory_order_acquire); }
    uint32_t OutputHeight() const noexcept { return out_h_.load(std::memory_order_acquire); }
    std::wstring CurrentPath() const;

private:
    void RunGifLoop(std::wstring path);
    void RunMediaEngineLoop(std::wstring path);
    void SubmitGifFrame(const uint8_t* bgra, uint32_t width, uint32_t height, uint32_t stride);
    bool ShouldPauseNow() const;

    std::atomic<bool> stop_{false};
    std::atomic<bool> running_{false};
    std::atomic<WallpaperMediaKind> kind_{WallpaperMediaKind::None};

    HWND notify_hwnd_ = nullptr;
    UINT notify_msg_ = 0;

    std::atomic<bool> audio_enabled_{false};
    std::atomic<uint8_t> pause_mode_{static_cast<uint8_t>(core::WallpaperPauseMode::PauseOnOtherMaximizedOrFullscreen)};
    std::atomic<int> target_fps_{60};
    std::atomic<int> native_fps_{60};
    std::atomic<int> actual_fps_{0};
    std::atomic<bool> direct_out_mode_{true};
    std::atomic<uint32_t> out_w_{0};
    std::atomic<uint32_t> out_h_{0};
    std::atomic<uint32_t> win_w_{1920};
    std::atomic<uint32_t> win_h_{1080};

    std::thread worker_thread_;
    Microsoft::WRL::ComPtr<ID3D11Device> d3d_device_;

    mutable std::mutex path_mu_;
    std::wstring current_path_;

    // Video DComp binding state (transferred once to UI thread on mode init/switch)
    std::mutex video_bind_mu_;
    HANDLE pending_dcomp_handle_ = nullptr;
    Microsoft::WRL::ComPtr<IDXGISwapChain1> pending_video_sc_;
    bool video_bind_dirty_ = false;
    bool video_clear_requested_ = false;

    // GIF CPU staging buffer
    std::mutex gif_mu_;
    std::vector<uint8_t> gif_bgra_;
    uint32_t gif_w_ = 0;
    uint32_t gif_h_ = 0;
    bool gif_dirty_ = false;
    std::atomic<bool> notify_pending_{false};
};

} // namespace blink::ui

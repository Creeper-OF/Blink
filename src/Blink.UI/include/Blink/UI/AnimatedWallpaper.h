#pragma once

#include "Blink/Core/Settings.h"

#include <d2d1_1.h>
#include <d3d11.h>
#include <windows.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace blink::ui {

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
    int target_fps = 30; // 10..120, affects background frame upload rate only (never video speed or UI FPS)
};

// Independent background decoder for animated GIF (WIC) and local Video (Media Foundation + waveOut).
// Decodes off the UI thread, advances playback in real 1.0x wall-clock time, throttles ONLY background
// frame uploads to `target_fps` (10..120), and coalesces UI notifications so Blink's UI stays full-FPS.
class AnimatedWallpaper {
public:
    AnimatedWallpaper() = default;
    ~AnimatedWallpaper();

    AnimatedWallpaper(const AnimatedWallpaper&) = delete;
    AnimatedWallpaper& operator=(const AnimatedWallpaper&) = delete;

    // Starts playback for a GIF or Video path. Pass d3d_device for GPU DXVA zero-copy video decode.
    bool Start(const std::wstring& path, HWND notify_hwnd, UINT notify_msg,
               const WallpaperPlaybackConfig& cfg, ID3D11Device* d3d_device = nullptr);

    // Hot-updates audio, pause policy, and target FPS without restarting playback.
    void UpdateConfig(const WallpaperPlaybackConfig& cfg);

    // Stops background decode & audio threads cleanly.
    void Stop();

    // Called on UI thread when notify_msg arrives; uploads the latest frame into in_out_bmp
    // via fast ID2D1Bitmap1::CopyFromMemory (reusing the GPU texture when dimensions match).
    bool SyncToBitmap(ID2D1DeviceContext* dc, Microsoft::WRL::ComPtr<ID2D1Bitmap1>& in_out_bmp);

    bool IsRunning() const noexcept { return running_.load(std::memory_order_acquire); }
    WallpaperMediaKind MediaKind() const noexcept { return kind_.load(std::memory_order_acquire); }
    std::wstring CurrentPath() const;

private:
    void RunGifLoop(std::wstring path);
    void RunVideoLoop(std::wstring path);
    void RunAudioLoop(std::wstring path);
    void SubmitFrame(const uint8_t* bgra, uint32_t width, uint32_t height, uint32_t stride, bool has_alpha);
    bool SubmitGpuTexture(ID3D11Texture2D* src_tex, UINT src_subresource);
    bool ShouldPauseNow() const;

    std::atomic<bool> stop_{false};
    std::atomic<bool> running_{false};
    std::atomic<WallpaperMediaKind> kind_{WallpaperMediaKind::None};

    HWND notify_hwnd_ = nullptr;
    UINT notify_msg_ = 0;

    std::atomic<bool> audio_enabled_{false};
    std::atomic<uint8_t> pause_mode_{static_cast<uint8_t>(core::WallpaperPauseMode::PauseOnOtherMaximizedOrFullscreen)};
    std::atomic<int> target_fps_{30};
    std::atomic<bool> paused_state_{false};
    std::atomic<uint32_t> loop_epoch_{0};

    std::thread decode_thread_;
    std::thread audio_thread_;

    mutable std::mutex path_mu_;
    std::wstring current_path_;

    Microsoft::WRL::ComPtr<ID3D11Device> d3d_device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> d3d_ctx_;

    std::mutex frame_mu_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> gpu_tex_;
    Microsoft::WRL::ComPtr<ID3D11VideoDevice> vp_dev_;
    Microsoft::WRL::ComPtr<ID3D11VideoContext> vp_ctx_;
    Microsoft::WRL::ComPtr<ID3D11VideoProcessorEnumerator> vp_enum_;
    Microsoft::WRL::ComPtr<ID3D11VideoProcessor> vp_;
    Microsoft::WRL::ComPtr<ID3D11VideoProcessorOutputView> vp_out_view_;
    uint32_t vp_w_ = 0;
    uint32_t vp_h_ = 0;
    uint64_t gpu_tex_gen_ = 0;
    uint64_t bound_gpu_tex_gen_ = 0;
    bool gpu_frame_dirty_ = false;

    std::vector<uint8_t> staging_bgra_;
    uint32_t staging_w_ = 0;
    uint32_t staging_h_ = 0;
    bool staging_has_alpha_ = false;
    bool staging_dirty_ = false;
    std::atomic<bool> notify_pending_{false};
};

} // namespace blink::ui

#pragma once

#include "Blink/Core/FileBrowser.h"
#include "Blink/Core/Theme.h"
#include "Blink/UI/Animation.h"

#include <d2d1_1.h>
#include <functional>
#include <string>
#include <vector>
#include <wrl/client.h>

namespace blink::ui {

using Microsoft::WRL::ComPtr;

// Loads PNG/JPEG/BMP/WebP/ICO/etc. via Windows Imaging Component into a Direct2D bitmap.
// Safely returns nullptr if file is missing or unreadable.
ComPtr<ID2D1Bitmap1> LoadBitmapFromFile(ID2D1DeviceContext* dc, const std::wstring& path);

// Loads an embedded PNG/JPEG RCDATA resource directly from the module into a Direct2D bitmap.
ComPtr<ID2D1Bitmap1> LoadBitmapFromResource(ID2D1DeviceContext* dc, HMODULE module, int res_id);

// Draws a wallpaper bitmap with aspect-fill (cover) scaling, configurable alpha, and optional GPU Gaussian blur.
void DrawWallpaperCover(ID2D1DeviceContext* dc, ID2D1Bitmap1* bmp, float width, float height,
                        float opacity, float blur_sigma = 0.0f);

// Resolves a built-in folder color preset key (e.g. L"blue", L"mint", L"violet", L"rose", L"gold").
core::ColorRgba ResolveFolderColor(const std::wstring& preset_key);

enum class FluentGlyph : uint8_t {
    Home = 0,
    Desktop,
    Downloads,
    Documents,
    Pictures,
    Music,
    Videos,
    Cloud,
    Drive,
    Remote,
    Back,
    Forward,
    Up,
    Refresh,
    Search,
    SplitPane,
    PreviewPane,
    Palette,
    Eye,
    ViewDetails,
    ViewGrid,
    ViewCompact,
    Trash,
    Sort
};

// Draws a razor-sharp, uniform-stroke Fluent line-art vector icon at any DPI.
void DrawFluentGlyph(ID2D1DeviceContext* dc, const RectF& bounds, FluentGlyph glyph,
                     const core::ColorRgba& color, float stroke = 1.35f);

// Draws a crisp Fluent-style vector icon for a file or folder at any size/DPI.
void DrawFileIcon(
    ID2D1DeviceContext* dc,
    const RectF& bounds,
    core::FileCategory category,
    bool is_reparse,
    bool is_cloud_offline,
    bool is_dark,
    const std::wstring& custom_folder_preset = {});

// Draws the real Windows Explorer associated icon for files (by extension via SHGFI_USEFILEATTRIBUTES)
// and per-file real icons for .lnk / .exe / .ico / .url shortcuts, cached as Direct2D bitmaps.
// Folders continue to use DrawFileIcon (preserving custom folder color presets).
void DrawSystemFileIcon(
    ID2D1DeviceContext* dc,
    const RectF& bounds,
    const std::wstring& full_path,
    const std::wstring& extension_lower,
    core::FileCategory category,
    bool is_directory,
    bool is_reparse,
    bool is_cloud_offline,
    bool is_remote,
    bool is_dark,
    const std::wstring& custom_folder_preset = {});

void ClearSystemIconCache();
void RegisterIconNotifyWindow(HWND hwnd, UINT msg);
void UnregisterIconNotifyWindow(HWND hwnd);
using RemoteIconFetcherFn = std::function<HICON(const std::wstring& remote_key, bool large)>;
void RegisterRemoteIconFetcher(RemoteIconFetcherFn fn);
using SlowPathCheckerFn = std::function<bool(const std::wstring& path)>;
void RegisterSlowPathChecker(SlowPathCheckerFn fn);

struct GlobalIconStyle {
    std::wstring global_folder_icon;
    std::wstring global_folder_front_icon;
    std::wstring global_file_icon;
    bool folder_content_preview = true;
    bool global_icon_override_custom = false;
};

void SetGlobalIconStyle(const GlobalIconStyle& style);
const GlobalIconStyle& GetGlobalIconStyle();

// Reads, sets, or clears a folder's Windows desktop.ini custom icon (supports .ico/.png/.jpg/.bmp/.webp/.exe/.dll).
// PNG/JPG images are automatically encoded to a crisp 256x256 PNG-in-ICO inside the folder so Windows Explorer syncs too!
std::wstring GetFolderDesktopIniIconPath(const std::wstring& folder_path);
bool SetFolderDesktopIniIcon(const std::wstring& folder_path, const std::wstring& icon_or_image_path,
                             std::wstring* err_out = nullptr);
bool ClearFolderDesktopIniIcon(const std::wstring& folder_path);

// Async folder content cover thumbnail (latest image/video inside folder), cached on the thumbnail worker thread.
float GetCachedMediaAspectRatio(const std::wstring& full_path);
bool TryGetFolderCoverBitmap(ID2D1DeviceContext* dc, const std::wstring& folder_path,
                             ComPtr<ID2D1Bitmap1>& out_bmp);

// Classification of Windows Shell IShellItemImageFactory::GetImage / thumbcache.dll HRESULTs
// (specifically handling OneDrive / Cloud Files API WTS_E_EXTRACTIONPENDING 0x8004B205 and
// WTS_E_NOSTORAGEPROVIDERTHUMBNAILHANDLER 0x8004B207).
enum class ShellThumbExtractStatus : uint8_t {
    Success = 0,
    PendingAsync,   // WTS_E_EXTRACTIONPENDING (0x8004B205): OneDrive async cloud thumbnail fetch in flight
    NoCloudHandler, // WTS_E_NOSTORAGEPROVIDERTHUMBNAILHANDLER (0x8004B207)
    Failed
};

inline constexpr uint8_t kMaxCloudThumbnailRetries = 12;
ShellThumbExtractStatus ClassifyShellThumbnailHResult(HRESULT hr) noexcept;
uint32_t ComputeCloudThumbnailRetryDelayMs(uint8_t retry_attempt) noexcept;

// Initializes, registers/unregisters multi-window notification targets, and shuts down the
// background STA worker pool for native Windows Shell & WIC/MF thumbnails.
void InitThumbnailCache(HWND notify_hwnd, UINT notify_msg);
void UnregisterThumbnailNotifyWindow(HWND notify_hwnd);
void ShutdownThumbnailCache();
void ClearThumbnailCache();

// Attempts to draw a native Windows video/image thumbnail (cached asynchronously on background
// STA threads). Returns true if drawn, or false if pending / unavailable.
// Never hydrates cloud-offline files: invokes OneDrive's non-hydrating StorageProvider cloud
// thumbnail handler with non-blocking WTS_E_EXTRACTIONPENDING retry + SSD cache persistence.
bool TryDrawMediaThumbnail(
    ID2D1DeviceContext* dc,
    const RectF& bounds,
    const std::wstring& full_path,
    core::FileCategory category,
    bool is_cloud_offline,
    bool is_remote,
    float corner_radius = 6.0f,
    uint64_t modified_ft = 0);

using RemoteThumbJobFn = std::function<bool(uint32_t& out_w, uint32_t& out_h, std::vector<uint8_t>& out_bgra)>;

// Draws a cached remote video/image thumbnail (WebDAV / SFTP) fetched on a dedicated
// background remote worker thread with persistent disk cache (%LOCALAPPDATA%\BlinkV2\thumb_cache).
bool TryDrawRemoteThumbnail(
    ID2D1DeviceContext* dc,
    const RectF& bounds,
    const std::wstring& cache_key,
    core::FileCategory category,
    float corner_radius,
    RemoteThumbJobFn fetch_fn);

// Decodes a single video keyframe via Windows Media Foundation from a local path or HTTP Range URL
// (e.g. Blink's local RemoteStreamProxy) and downscales to max_dim BGRA.
bool ExtractVideoThumbnailFromUrl(
    const std::wstring& url,
    uint32_t max_dim,
    uint32_t& out_w,
    uint32_t& out_h,
    std::vector<uint8_t>& out_bgra);

// Extracts a thumbnail from a local hydrated image file (using FILE_SHARE_READ | WRITE | DELETE +
// long-path support + EXIF orientation, and strictly refusing offline/recall cloud placeholders)
// or from in-memory encoded image bytes (up to 320px) into premultiplied BGRA.
bool ExtractImageThumbnailFromFile(
    const std::wstring& file_path,
    uint32_t& out_w,
    uint32_t& out_h,
    std::vector<uint8_t>& out_bgra);

bool ExtractImageThumbnailFromMemory(
    const void* data,
    size_t len,
    uint32_t& out_w,
    uint32_t& out_h,
    std::vector<uint8_t>& out_bgra);

bool ExtractAudioCoverThumbnailFromFile(
    const std::wstring& file_path,
    uint32_t& out_w,
    uint32_t& out_h,
    std::vector<uint8_t>& out_bgra);

} // namespace blink::ui

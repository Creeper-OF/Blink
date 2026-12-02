#pragma once

#include "Blink/Core/FileBrowser.h"
#include "Blink/Core/Theme.h"
#include "Blink/UI/Animation.h"

#include <d2d1_1.h>
#include <string>
#include <wrl/client.h>

namespace blink::ui {

using Microsoft::WRL::ComPtr;

// Loads PNG/JPEG/BMP/WebP/ICO/etc. via Windows Imaging Component into a Direct2D bitmap.
// Safely returns nullptr if file is missing or unreadable.
ComPtr<ID2D1Bitmap1> LoadBitmapFromFile(ID2D1DeviceContext* dc, const std::wstring& path);

// Draws a wallpaper bitmap with aspect-fill (cover) scaling, configurable alpha, and optional GPU Gaussian blur.
void DrawWallpaperCover(ID2D1DeviceContext* dc, ID2D1Bitmap1* bmp, float width, float height,
                        float opacity, float blur_sigma = 0.0f);

// Resolves a built-in folder color preset key (e.g. L"blue", L"mint", L"violet", L"rose", L"gold").
core::ColorRgba ResolveFolderColor(const std::wstring& preset_key);

// Draws a crisp Fluent-style vector icon for a file or folder at any size/DPI.
void DrawFileIcon(
    ID2D1DeviceContext* dc,
    const RectF& bounds,
    core::FileCategory category,
    bool is_reparse,
    bool is_cloud_offline,
    bool is_dark,
    const std::wstring& custom_folder_preset = {});

} // namespace blink::ui

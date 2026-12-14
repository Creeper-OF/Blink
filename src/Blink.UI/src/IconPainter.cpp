#include "Blink/UI/IconPainter.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <d2d1effects.h>
#include <deque>
#include <fstream>
#include <mutex>
#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <wincodec.h>

namespace blink::ui {

namespace {

D2D1_COLOR_F ToColorF(const core::ColorRgba& c) {
    return D2D1::ColorF(c.r, c.g, c.b, c.a);
}

core::ColorRgba Darken(const core::ColorRgba& c, float factor) {
    return {c.r * factor, c.g * factor, c.b * factor, c.a};
}

core::ColorRgba CategoryColor(core::FileCategory cat) {
    switch (cat) {
        case core::FileCategory::Folder:     return {0.96f, 0.76f, 0.25f, 1.0f}; // Fluent Gold
        case core::FileCategory::TextCode:   return {0.32f, 0.67f, 0.99f, 1.0f}; // Code Blue
        case core::FileCategory::Image:      return {0.20f, 0.78f, 0.64f, 1.0f}; // Media Mint
        case core::FileCategory::Video:      return {0.65f, 0.45f, 0.98f, 1.0f}; // Video Violet
        case core::FileCategory::Audio:      return {0.95f, 0.42f, 0.62f, 1.0f}; // Audio Rose
        case core::FileCategory::Archive:    return {0.94f, 0.56f, 0.24f, 1.0f}; // Archive Amber
        case core::FileCategory::Document:   return {0.90f, 0.34f, 0.34f, 1.0f}; // Doc Red
        case core::FileCategory::Executable: return {0.36f, 0.80f, 0.44f, 1.0f}; // App Green
        default:                             return {0.58f, 0.64f, 0.72f, 1.0f}; // Neutral Slate
    }
}

} // namespace

ComPtr<ID2D1Bitmap1> LoadBitmapFromFile(ID2D1DeviceContext* dc, const std::wstring& path) {
    if (!dc || path.empty()) return nullptr;

    ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory2, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&wic)))) {
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                    IID_PPV_ARGS(&wic)))) {
            return nullptr;
        }
    }

    std::wstring open_path = path;
    if (open_path.size() >= MAX_PATH && !open_path.starts_with(L"\\\\?\\")) {
        open_path = open_path.starts_with(L"\\\\")
            ? (L"\\\\?\\UNC\\" + open_path.substr(2))
            : (L"\\\\?\\" + open_path);
    }
    const DWORD attrs = GetFileAttributesW(open_path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES ||
        (attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_OFFLINE |
                  FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS | FILE_ATTRIBUTE_RECALL_ON_OPEN)) != 0) {
        return nullptr;
    }

    HANDLE hf = CreateFileW(
        open_path.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
        nullptr);
    if (hf == INVALID_HANDLE_VALUE) {
        return nullptr;
    }

    ComPtr<ID2D1Bitmap1> bmp;
    {
        ComPtr<IWICBitmapDecoder> decoder;
        if (SUCCEEDED(wic->CreateDecoderFromFileHandle(
                reinterpret_cast<ULONG_PTR>(hf),
                nullptr,
                WICDecodeMetadataCacheOnDemand,
                &decoder)) && decoder) {
            ComPtr<IWICBitmapFrameDecode> frame;
            ComPtr<IWICFormatConverter> converter;
            if (SUCCEEDED(decoder->GetFrame(0, &frame)) && frame &&
                SUCCEEDED(wic->CreateFormatConverter(&converter)) && converter &&
                SUCCEEDED(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppPBGRA,
                                                WICBitmapDitherTypeNone, nullptr, 0.0,
                                                WICBitmapPaletteTypeMedianCut))) {
                D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
                    D2D1_BITMAP_OPTIONS_NONE,
                    D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                    96.0f, 96.0f);
                dc->CreateBitmapFromWicBitmap(converter.Get(), &props, &bmp);
            }
        }
    }
    CloseHandle(hf);
    return bmp;
}

ComPtr<ID2D1Bitmap1> LoadBitmapFromResource(ID2D1DeviceContext* dc, HMODULE module, int res_id) {
    if (!dc) return nullptr;
    HRSRC hrsrc = FindResourceW(module, MAKEINTRESOURCEW(res_id), RT_RCDATA);
    if (!hrsrc) return nullptr;
    const DWORD sz = SizeofResource(module, hrsrc);
    HGLOBAL hglob = LoadResource(module, hrsrc);
    if (!hglob || sz == 0) return nullptr;
    void* data = LockResource(hglob);
    if (!data) return nullptr;

    ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory2, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&wic)))) {
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                    IID_PPV_ARGS(&wic)))) {
            return nullptr;
        }
    }
    ComPtr<IWICStream> stream;
    if (FAILED(wic->CreateStream(&stream)) || !stream) return nullptr;
    if (FAILED(stream->InitializeFromMemory(static_cast<WICInProcPointer>(data), sz))) return nullptr;

    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(wic->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnLoad, &decoder)) || !decoder) {
        return nullptr;
    }
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, &frame)) || !frame) return nullptr;

    ComPtr<IWICFormatConverter> converter;
    if (FAILED(wic->CreateFormatConverter(&converter)) || !converter) return nullptr;
    if (FAILED(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppPBGRA,
                                     WICBitmapDitherTypeNone, nullptr, 0.0,
                                     WICBitmapPaletteTypeMedianCut))) {
        return nullptr;
    }

    ComPtr<ID2D1Bitmap1> bmp;
    D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_NONE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    if (FAILED(dc->CreateBitmapFromWicBitmap(converter.Get(), &props, &bmp))) return nullptr;
    return bmp;
}

void DrawWallpaperCover(ID2D1DeviceContext* dc, ID2D1Bitmap1* bmp,
                        float width, float height, float opacity, float blur_sigma) {
    if (!dc || !bmp || width <= 1.0f || height <= 1.0f || opacity <= 0.0f) return;

    const D2D1_SIZE_U px = bmp->GetPixelSize();
    if (px.width == 0 || px.height == 0) return;
    const float bw = static_cast<float>(px.width);
    const float bh = static_cast<float>(px.height);

    const float scale = std::max(width / bw, height / bh);
    const float draw_w = bw * scale;
    const float draw_h = bh * scale;
    const float x = (width - draw_w) * 0.5f;
    const float y = (height - draw_h) * 0.5f;
    const float clamped_op = std::clamp(opacity, 0.0f, 1.0f);

    // Fast path when 100% sharp (blur_sigma <= 0.01f): direct GPU DrawBitmap without
    // allocating a full-resolution GaussianBlur effect + PushLayer offscreen target every frame!
    if (blur_sigma <= 0.01f) {
        dc->DrawBitmap(bmp, D2D1::RectF(x, y, x + draw_w, y + draw_h),
                       clamped_op, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        return;
    }

    // Unified transform + single GaussianBlur pipeline when blur is active:
    ComPtr<ID2D1Effect> blur;
    if (SUCCEEDED(dc->CreateEffect(CLSID_D2D1GaussianBlur, &blur)) && blur) {
        const float eff_sigma = (blur_sigma > 0.0f && scale > 0.01f)
            ? std::clamp(blur_sigma / scale, 0.0f, 64.0f)
            : 0.0f;
        blur->SetInput(0, bmp);
        blur->SetValue(D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION, eff_sigma);
        blur->SetValue(D2D1_GAUSSIANBLUR_PROP_BORDER_MODE, D2D1_BORDER_MODE_HARD);

        D2D1_MATRIX_3X2_F old_tx{};
        dc->GetTransform(&old_tx);
        float dc_dpi_x = 96.0f, dc_dpi_y = 96.0f;
        dc->GetDpi(&dc_dpi_x, &dc_dpi_y);
        const float eff_sx = scale * (dc_dpi_x > 0.0f ? (dc_dpi_x / 96.0f) : 1.0f);
        const float eff_sy = scale * (dc_dpi_y > 0.0f ? (dc_dpi_y / 96.0f) : 1.0f);
        dc->PushLayer(D2D1::LayerParameters1(
            D2D1::RectF(0, 0, width, height), nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
            D2D1::IdentityMatrix(), clamped_op), nullptr);
        dc->SetTransform(D2D1::Matrix3x2F::Scale(eff_sx, eff_sy) *
                         D2D1::Matrix3x2F::Translation(x, y) * old_tx);
        dc->DrawImage(blur.Get(), D2D1::Point2F(0.0f, 0.0f),
                      D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
        dc->SetTransform(old_tx);
        dc->PopLayer();
        return;
    }

    dc->DrawBitmap(bmp, D2D1::RectF(x, y, x + draw_w, y + draw_h),
                   clamped_op, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
}

core::ColorRgba ResolveFolderColor(const std::wstring& key) {
    if (key == L"blue")   return {0.29f, 0.62f, 1.00f, 1.0f};
    if (key == L"violet") return {0.58f, 0.45f, 0.98f, 1.0f};
    if (key == L"mint")   return {0.16f, 0.78f, 0.64f, 1.0f};
    if (key == L"rose")   return {0.93f, 0.38f, 0.56f, 1.0f};
    if (key == L"slate")  return {0.56f, 0.62f, 0.70f, 1.0f};
    return CategoryColor(core::FileCategory::Folder);
}

void DrawFileIcon(ID2D1DeviceContext* dc, const RectF& b, core::FileCategory cat,
                  bool is_reparse, bool is_cloud_offline, bool is_dark,
                  const std::wstring& custom_folder_preset) {
    if (!dc) return;
    const float w = b.Width();
    const float h = b.Height();
    const float s = std::min(w, h);
    const float x = b.left + (w - s) * 0.5f;
    const float y = b.top + (h - s) * 0.5f;

    ComPtr<ID2D1SolidColorBrush> br;

    if (cat == core::FileCategory::Folder) {
        const core::ColorRgba front = ResolveFolderColor(custom_folder_preset);
        const core::ColorRgba back = Darken(front, 0.76f);

        // Back tab
        dc->CreateSolidColorBrush(ToColorF(back), &br);
        dc->FillRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(x + s * 0.06f, y + s * 0.14f, x + s * 0.48f, y + s * 0.42f),
                              s * 0.10f, s * 0.10f), br.Get());
        dc->FillRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(x + s * 0.06f, y + s * 0.24f, x + s * 0.94f, y + s * 0.86f),
                              s * 0.11f, s * 0.11f), br.Get());

        // Front flap
        dc->CreateSolidColorBrush(ToColorF(front), &br);
        dc->FillRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(x + s * 0.06f, y + s * 0.32f, x + s * 0.94f, y + s * 0.88f),
                              s * 0.11f, s * 0.11f), br.Get());
    } else {
        // Fluent sheet icon with colored header stripe
        const core::ColorRgba accent = CategoryColor(cat);
        const core::ColorRgba sheet = is_dark
            ? core::ColorRgba{0.22f, 0.24f, 0.28f, 0.96f}
            : core::ColorRgba{0.97f, 0.98f, 1.00f, 0.98f};
        const core::ColorRgba border = is_dark
            ? core::ColorRgba{1.0f, 1.0f, 1.0f, 0.18f}
            : core::ColorRgba{0.0f, 0.0f, 0.0f, 0.16f};

        const D2D1_ROUNDED_RECT page = D2D1::RoundedRect(
            D2D1::RectF(x + s * 0.16f, y + s * 0.08f, x + s * 0.84f, y + s * 0.92f),
            s * 0.10f, s * 0.10f);
        dc->CreateSolidColorBrush(ToColorF(sheet), &br);
        dc->FillRoundedRectangle(page, br.Get());
        dc->CreateSolidColorBrush(ToColorF(border), &br);
        dc->DrawRoundedRectangle(page, br.Get(), 1.0f);

        // Colored category badge bar inside sheet
        dc->CreateSolidColorBrush(ToColorF(accent), &br);
        dc->FillRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(x + s * 0.26f, y + s * 0.24f, x + s * 0.74f, y + s * 0.42f),
                              s * 0.05f, s * 0.05f), br.Get());
        dc->FillRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(x + s * 0.26f, y + s * 0.54f, x + s * 0.68f, y + s * 0.62f),
                              s * 0.03f, s * 0.03f), br.Get());
        dc->FillRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(x + s * 0.26f, y + s * 0.70f, x + s * 0.56f, y + s * 0.78f),
                              s * 0.03f, s * 0.03f), br.Get());
    }

    // Symlink / Junction tiny badge (bottom-left)
    if (is_reparse) {
        dc->CreateSolidColorBrush(D2D1::ColorF(0.22f, 0.66f, 1.0f, 0.95f), &br);
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x + s * 0.20f, y + s * 0.82f),
                                      s * 0.14f, s * 0.14f), br.Get());
    }
    // OneDrive / Cloud-only tiny badge (bottom-right)
    if (is_cloud_offline) {
        dc->CreateSolidColorBrush(D2D1::ColorF(0.45f, 0.80f, 1.0f, 0.95f), &br);
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x + s * 0.80f, y + s * 0.82f),
                                      s * 0.14f, s * 0.14f), br.Get());
    }
}

void DrawFluentGlyph(ID2D1DeviceContext* dc, const RectF& b, FluentGlyph g,
                     const core::ColorRgba& color, float stroke) {
    if (!dc) return;
    ComPtr<ID2D1SolidColorBrush> br;
    dc->CreateSolidColorBrush(ToColorF(color), &br);
    if (!br) return;

    const float s = std::min(b.Width(), b.Height());
    const float x = b.left + (b.Width() - s) * 0.5f;
    const float y = b.top + (b.Height() - s) * 0.5f;
    const float cx = x + s * 0.5f;
    const float cy = y + s * 0.5f;

    auto line = [&](float x1, float y1, float x2, float y2) {
        dc->DrawLine(D2D1::Point2F(x + x1 * s, y + y1 * s),
                     D2D1::Point2F(x + x2 * s, y + y2 * s), br.Get(), stroke);
    };
    auto rrect = [&](float l, float t, float r, float bt, float rad) {
        dc->DrawRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(x + l * s, y + t * s, x + r * s, y + bt * s),
                              rad * s, rad * s), br.Get(), stroke);
    };

    switch (g) {
        case FluentGlyph::Home:
            line(0.14f, 0.48f, 0.50f, 0.16f);
            line(0.50f, 0.16f, 0.86f, 0.48f);
            line(0.24f, 0.42f, 0.24f, 0.84f);
            line(0.76f, 0.42f, 0.76f, 0.84f);
            line(0.24f, 0.84f, 0.76f, 0.84f);
            break;
        case FluentGlyph::Desktop:
            rrect(0.12f, 0.18f, 0.88f, 0.68f, 0.10f);
            line(0.50f, 0.68f, 0.50f, 0.84f);
            line(0.32f, 0.84f, 0.68f, 0.84f);
            break;
        case FluentGlyph::Downloads:
            line(0.50f, 0.16f, 0.50f, 0.66f);
            line(0.30f, 0.48f, 0.50f, 0.68f);
            line(0.70f, 0.48f, 0.50f, 0.68f);
            line(0.18f, 0.82f, 0.82f, 0.82f);
            break;
        case FluentGlyph::Documents:
            rrect(0.22f, 0.12f, 0.78f, 0.88f, 0.08f);
            line(0.34f, 0.36f, 0.66f, 0.36f);
            line(0.34f, 0.54f, 0.66f, 0.54f);
            line(0.34f, 0.70f, 0.54f, 0.70f);
            break;
        case FluentGlyph::Pictures:
            rrect(0.14f, 0.18f, 0.86f, 0.82f, 0.10f);
            line(0.20f, 0.72f, 0.44f, 0.48f);
            line(0.44f, 0.48f, 0.60f, 0.62f);
            line(0.56f, 0.58f, 0.70f, 0.44f);
            line(0.70f, 0.44f, 0.82f, 0.72f);
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x + 0.33f * s, y + 0.34f * s), s * 0.06f, s * 0.06f), br.Get());
            break;
        case FluentGlyph::Music:
            line(0.42f, 0.72f, 0.42f, 0.22f);
            line(0.42f, 0.22f, 0.78f, 0.16f);
            line(0.78f, 0.16f, 0.78f, 0.64f);
            dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(x + 0.32f * s, y + 0.74f * s), s * 0.10f, s * 0.08f), br.Get(), stroke);
            dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(x + 0.68f * s, y + 0.66f * s), s * 0.10f, s * 0.08f), br.Get(), stroke);
            break;
        case FluentGlyph::Videos:
            rrect(0.12f, 0.20f, 0.88f, 0.80f, 0.10f);
            line(0.42f, 0.36f, 0.64f, 0.50f);
            line(0.64f, 0.50f, 0.42f, 0.64f);
            line(0.42f, 0.64f, 0.42f, 0.36f);
            break;
        case FluentGlyph::Cloud:
            rrect(0.16f, 0.46f, 0.84f, 0.76f, 0.15f);
            dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(x + 0.44f * s, y + 0.44f * s), s * 0.18f, s * 0.16f), br.Get(), stroke);
            break;
        case FluentGlyph::Drive:
            rrect(0.12f, 0.28f, 0.88f, 0.74f, 0.10f);
            line(0.14f, 0.56f, 0.86f, 0.56f);
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x + 0.72f * s, y + 0.65f * s), s * 0.05f, s * 0.05f), br.Get());
            break;
        case FluentGlyph::Remote:
            dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), s * 0.36f, s * 0.36f), br.Get(), stroke);
            line(0.14f, 0.50f, 0.86f, 0.50f);
            dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), s * 0.18f, s * 0.36f), br.Get(), stroke);
            break;
        case FluentGlyph::Back:
            line(0.76f, 0.50f, 0.24f, 0.50f);
            line(0.46f, 0.26f, 0.22f, 0.50f);
            line(0.46f, 0.74f, 0.22f, 0.50f);
            break;
        case FluentGlyph::Forward:
            line(0.24f, 0.50f, 0.76f, 0.50f);
            line(0.54f, 0.26f, 0.78f, 0.50f);
            line(0.54f, 0.74f, 0.78f, 0.50f);
            break;
        case FluentGlyph::Up:
            line(0.50f, 0.78f, 0.50f, 0.22f);
            line(0.26f, 0.46f, 0.50f, 0.22f);
            line(0.74f, 0.46f, 0.50f, 0.22f);
            break;
        case FluentGlyph::Refresh:
            dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), s * 0.30f, s * 0.30f), br.Get(), stroke);
            line(0.68f, 0.20f, 0.82f, 0.36f);
            line(0.82f, 0.36f, 0.62f, 0.38f);
            break;
        case FluentGlyph::Search:
            dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(x + 0.44f * s, y + 0.44f * s), s * 0.24f, s * 0.24f), br.Get(), stroke);
            line(0.62f, 0.62f, 0.84f, 0.84f);
            break;
        case FluentGlyph::SplitPane:
            rrect(0.14f, 0.18f, 0.86f, 0.82f, 0.10f);
            line(0.50f, 0.18f, 0.50f, 0.82f);
            break;
        case FluentGlyph::PreviewPane:
            rrect(0.14f, 0.18f, 0.86f, 0.82f, 0.10f);
            line(0.62f, 0.18f, 0.62f, 0.82f);
            break;
        case FluentGlyph::Palette:
            dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), s * 0.36f, s * 0.34f), br.Get(), stroke);
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x + 0.38f * s, y + 0.40f * s), s * 0.06f, s * 0.06f), br.Get());
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x + 0.58f * s, y + 0.36f * s), s * 0.06f, s * 0.06f), br.Get());
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x + 0.62f * s, y + 0.58f * s), s * 0.06f, s * 0.06f), br.Get());
            break;
        case FluentGlyph::Eye:
            rrect(0.12f, 0.30f, 0.88f, 0.70f, 0.20f);
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), s * 0.11f, s * 0.11f), br.Get());
            break;
        case FluentGlyph::ViewDetails:
            line(0.16f, 0.28f, 0.84f, 0.28f);
            line(0.16f, 0.50f, 0.84f, 0.50f);
            line(0.16f, 0.72f, 0.84f, 0.72f);
            break;
        case FluentGlyph::ViewGrid:
            rrect(0.16f, 0.16f, 0.44f, 0.44f, 0.06f);
            rrect(0.56f, 0.16f, 0.84f, 0.44f, 0.06f);
            rrect(0.16f, 0.56f, 0.44f, 0.84f, 0.06f);
            rrect(0.56f, 0.56f, 0.84f, 0.84f, 0.06f);
            break;
        case FluentGlyph::Trash:
            line(0.20f, 0.24f, 0.80f, 0.24f);
            line(0.38f, 0.14f, 0.62f, 0.14f);
            line(0.38f, 0.14f, 0.38f, 0.24f);
            line(0.62f, 0.14f, 0.62f, 0.24f);
            rrect(0.26f, 0.24f, 0.74f, 0.86f, 0.08f);
            line(0.42f, 0.38f, 0.42f, 0.72f);
            line(0.58f, 0.38f, 0.58f, 0.72f);
            break;
        case FluentGlyph::ViewCompact:
            line(0.16f, 0.24f, 0.84f, 0.24f);
            line(0.16f, 0.42f, 0.84f, 0.42f);
            line(0.16f, 0.60f, 0.84f, 0.60f);
            line(0.16f, 0.78f, 0.84f, 0.78f);
            break;
        case FluentGlyph::Sort:
            line(0.28f, 0.18f, 0.28f, 0.82f);
            line(0.16f, 0.30f, 0.28f, 0.18f);
            line(0.40f, 0.30f, 0.28f, 0.18f);
            line(0.50f, 0.26f, 0.84f, 0.26f);
            line(0.50f, 0.50f, 0.74f, 0.50f);
            line(0.50f, 0.74f, 0.64f, 0.74f);
            break;
    }
}

namespace {

ID2D1DeviceContext* g_icon_cache_dc = nullptr;
std::unordered_map<std::wstring, ComPtr<ID2D1Bitmap1>> g_sys_icon_cache;
ComPtr<IWICImagingFactory> g_icon_wic;

ComPtr<ID2D1Bitmap1> HIconToD2DBitmap(ID2D1DeviceContext* dc, HICON hicon) {
    if (!dc || !hicon) return nullptr;
    if (!g_icon_wic) {
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                    IID_PPV_ARGS(&g_icon_wic)))) {
            return nullptr;
        }
    }
    ComPtr<IWICBitmap> wic_bmp;
    if (FAILED(g_icon_wic->CreateBitmapFromHICON(hicon, &wic_bmp))) return nullptr;
    ComPtr<IWICFormatConverter> conv;
    if (FAILED(g_icon_wic->CreateFormatConverter(&conv))) return nullptr;
    if (FAILED(conv->Initialize(wic_bmp.Get(), GUID_WICPixelFormat32bppPBGRA,
                                WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
        return nullptr;
    }
    ComPtr<ID2D1Bitmap1> out;
    dc->CreateBitmapFromWicBitmap(conv.Get(), nullptr, &out);
    return out;
}

} // namespace

GlobalIconStyle g_global_icon_style;
std::unordered_map<std::wstring, std::wstring> g_folder_ini_cache;
std::unordered_map<std::wstring, ComPtr<ID2D1Bitmap1>> g_custom_img_cache;
ID2D1Device* g_icon_cache_device = nullptr;

struct AsyncIconJob {
    std::wstring key;
    std::wstring full_path;
    bool large = false;
    bool is_lnk = false;
    bool is_remote = false;
};
RemoteIconFetcherFn g_remote_icon_fetcher;
SlowPathCheckerFn g_slow_path_checker;
std::mutex g_async_icon_mu;
std::condition_variable g_async_icon_cv;
std::deque<AsyncIconJob> g_async_icon_queue;
std::unordered_set<std::wstring> g_async_icon_inflight;
std::unordered_map<std::wstring, HICON> g_async_icon_ready;
std::vector<std::pair<HWND, UINT>> g_icon_notify_hwnds;
bool g_async_icon_worker_started = false;
bool g_async_icon_stop = false;
std::thread g_async_icon_thread;

void EnsureAsyncIconWorkerLocked() {
    if (g_async_icon_worker_started) return;
    g_async_icon_worker_started = true;
    g_async_icon_stop = false;
    g_async_icon_thread = std::thread([]() {
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        for (;;) {
            AsyncIconJob job;
            {
                std::unique_lock<std::mutex> lk(g_async_icon_mu);
                g_async_icon_cv.wait(lk, []() { return g_async_icon_stop || !g_async_icon_queue.empty(); });
                if (g_async_icon_stop) break;
                job = std::move(g_async_icon_queue.front());
                g_async_icon_queue.pop_front();
            }
            HICON hico = nullptr;
            if (job.is_remote) {
                RemoteIconFetcherFn fn;
                {
                    std::lock_guard<std::mutex> lk(g_async_icon_mu);
                    fn = g_remote_icon_fetcher;
                }
                if (fn) hico = fn(job.full_path, job.large);
            } else {
                SHFILEINFOW sfi{};
                UINT flags = SHGFI_ICON | (job.large ? SHGFI_LARGEICON : SHGFI_SMALLICON);
                if (job.is_lnk) flags |= SHGFI_LINKOVERLAY;
                if (SHGetFileInfoW(job.full_path.c_str(), 0, &sfi, sizeof(sfi), flags) && sfi.hIcon) {
                    hico = sfi.hIcon;
                }
            }
            std::vector<std::pair<HWND, UINT>> targets;
            {
                std::lock_guard<std::mutex> lk(g_async_icon_mu);
                g_async_icon_inflight.erase(job.key);
                auto old = g_async_icon_ready.find(job.key);
                if (old != g_async_icon_ready.end() && old->second) DestroyIcon(old->second);
                g_async_icon_ready[job.key] = hico;
                targets = g_icon_notify_hwnds;
            }
            for (const auto& t : targets) {
                if (t.first && IsWindow(t.first)) PostMessageW(t.first, t.second, 0, 0);
            }
        }
        CoUninitialize();
    });
    g_async_icon_thread.detach();
}

void RegisterIconNotifyWindow(HWND hwnd, UINT msg) {
    if (!hwnd) return;
    std::lock_guard<std::mutex> lk(g_async_icon_mu);
    for (const auto& t : g_icon_notify_hwnds) {
        if (t.first == hwnd) return;
    }
    g_icon_notify_hwnds.push_back({hwnd, msg});
}

void RegisterRemoteIconFetcher(RemoteIconFetcherFn fn) {
    std::lock_guard<std::mutex> lk(g_async_icon_mu);
    g_remote_icon_fetcher = std::move(fn);
}

void RegisterSlowPathChecker(SlowPathCheckerFn fn) {
    std::lock_guard<std::mutex> lk(g_async_icon_mu);
    g_slow_path_checker = std::move(fn);
}

void UnregisterIconNotifyWindow(HWND hwnd) {
    std::lock_guard<std::mutex> lk(g_async_icon_mu);
    g_icon_notify_hwnds.erase(
        std::remove_if(g_icon_notify_hwnds.begin(), g_icon_notify_hwnds.end(),
                       [hwnd](const auto& p) { return p.first == hwnd; }),
        g_icon_notify_hwnds.end());
}

void ClearSystemIconCache() {
    g_sys_icon_cache.clear();
    g_folder_ini_cache.clear();
    g_custom_img_cache.clear();
    g_icon_cache_dc = nullptr;
    g_icon_cache_device = nullptr;
    g_icon_wic.Reset();
    std::lock_guard<std::mutex> lk(g_async_icon_mu);
    for (auto& kv : g_async_icon_ready) {
        if (kv.second) DestroyIcon(kv.second);
    }
    g_async_icon_ready.clear();
    g_async_icon_inflight.clear();
    g_async_icon_queue.clear();
}

void SetGlobalIconStyle(const GlobalIconStyle& style) {
    g_global_icon_style = style;
    g_custom_img_cache.clear();
}

const GlobalIconStyle& GetGlobalIconStyle() {
    return g_global_icon_style;
}

namespace {

bool EncodeImageToPngInIco(const std::wstring& src_img, const std::wstring& dst_ico) {
    ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) || !wic) {
        return false;
    }
    ComPtr<IWICBitmapDecoder> dec;
    if (FAILED(wic->CreateDecoderFromFilename(src_img.c_str(), nullptr, GENERIC_READ,
                                              WICDecodeMetadataCacheOnLoad, &dec)) || !dec) {
        return false;
    }
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(dec->GetFrame(0, &frame)) || !frame) return false;

    ComPtr<IWICBitmapScaler> scaler;
    if (FAILED(wic->CreateBitmapScaler(&scaler)) || !scaler) return false;
    if (FAILED(scaler->Initialize(frame.Get(), 256, 256, WICBitmapInterpolationModeFant))) return false;

    ComPtr<IWICFormatConverter> conv;
    if (FAILED(wic->CreateFormatConverter(&conv)) || !conv) return false;
    if (FAILED(conv->Initialize(scaler.Get(), GUID_WICPixelFormat32bppBGRA,
                                WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
        return false;
    }

    ComPtr<IStream> mem_stream;
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &mem_stream)) || !mem_stream) return false;

    ComPtr<IWICBitmapEncoder> enc;
    if (FAILED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) || !enc) return false;
    if (FAILED(enc->Initialize(mem_stream.Get(), WICBitmapEncoderNoCache))) return false;

    ComPtr<IWICBitmapFrameEncode> out_frame;
    if (FAILED(enc->CreateNewFrame(&out_frame, nullptr)) || !out_frame) return false;
    if (FAILED(out_frame->Initialize(nullptr))) return false;
    if (FAILED(out_frame->SetSize(256, 256))) return false;
    WICPixelFormatGUID pf = GUID_WICPixelFormat32bppBGRA;
    out_frame->SetPixelFormat(&pf);
    if (FAILED(out_frame->WriteSource(conv.Get(), nullptr))) return false;
    if (FAILED(out_frame->Commit())) return false;
    if (FAILED(enc->Commit())) return false;

    HGLOBAL hmem = nullptr;
    if (FAILED(GetHGlobalFromStream(mem_stream.Get(), &hmem)) || !hmem) return false;
    STATSTG stat{};
    if (FAILED(mem_stream->Stat(&stat, STATFLAG_NONAME))) return false;
    const uint32_t png_bytes = static_cast<uint32_t>(stat.cbSize.QuadPart);
    if (png_bytes == 0 || png_bytes > 4 * 1024 * 1024) return false;

    const void* png_ptr = GlobalLock(hmem);
    if (!png_ptr) return false;

    uint8_t hdr[22]{};
    hdr[2] = 1;  // ICO
    hdr[4] = 1;  // 1 image
    hdr[6] = 0;  // 256px
    hdr[7] = 0;  // 256px
    hdr[10] = 1; // planes
    hdr[12] = 32; // bpp
    const uint32_t data_off = 22;
    memcpy(hdr + 14, &png_bytes, 4);
    memcpy(hdr + 18, &data_off, 4);

    SetFileAttributesW(dst_ico.c_str(), FILE_ATTRIBUTE_NORMAL);
    std::ofstream out(dst_ico, std::ios::binary | std::ios::trunc);
    bool ok = false;
    if (out.is_open()) {
        out.write(reinterpret_cast<const char*>(hdr), sizeof(hdr));
        out.write(static_cast<const char*>(png_ptr), png_bytes);
        ok = out.good();
    }
    GlobalUnlock(hmem);
    if (ok) {
        SetFileAttributesW(dst_ico.c_str(), FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM);
    }
    return ok;
}

ID2D1Bitmap1* LoadCachedCustomIcon(ID2D1DeviceContext* dc, const std::wstring& spec) {
    if (!dc || spec.empty()) return nullptr;
    const std::wstring key = core::ToLowerFast(spec);
    auto it = g_custom_img_cache.find(key);
    if (it != g_custom_img_cache.end()) return it->second.Get();

    std::wstring path = spec;
    int icon_idx = 0;
    const size_t comma = path.find_last_of(L',');
    if (comma != std::wstring::npos && comma + 1 < path.size()) {
        icon_idx = _wtoi(path.substr(comma + 1).c_str());
        path = path.substr(0, comma);
    }
    wchar_t expanded[MAX_PATH * 2]{};
    const DWORD en = ExpandEnvironmentStringsW(path.c_str(), expanded, static_cast<DWORD>(std::size(expanded)));
    if (en > 0 && en < std::size(expanded)) path = expanded;

    ComPtr<ID2D1Bitmap1> bmp;
    const std::wstring low = core::ToLowerFast(path);
    if (low.ends_with(L".exe") || low.ends_with(L".dll") || low.ends_with(L".icl")) {
        HICON hico = nullptr;
        if (ExtractIconExW(path.c_str(), icon_idx, &hico, nullptr, 1) > 0 && hico) {
            bmp = HIconToD2DBitmap(dc, hico);
            DestroyIcon(hico);
        }
    } else if (low.ends_with(L".ico")) {
        bmp = LoadBitmapFromFile(dc, path);
        if (!bmp) {
            HICON hico = static_cast<HICON>(LoadImageW(nullptr, path.c_str(), IMAGE_ICON, 64, 64, LR_LOADFROMFILE));
            if (hico) {
                bmp = HIconToD2DBitmap(dc, hico);
                DestroyIcon(hico);
            }
        }
    } else {
        bmp = LoadBitmapFromFile(dc, path);
    }

    if (g_custom_img_cache.size() > 256) g_custom_img_cache.clear();
    ID2D1Bitmap1* raw = bmp.Get();
    g_custom_img_cache[key] = std::move(bmp);
    return raw;
}

void DrawBitmapFit(ID2D1DeviceContext* dc, ID2D1Bitmap1* bmp, const RectF& bounds) {
    if (!dc || !bmp) return;
    const D2D1_SIZE_F bsz = bmp->GetSize();
    if (bsz.width <= 0.0f || bsz.height <= 0.0f) return;
    const float s = std::min(bounds.Width() / bsz.width, bounds.Height() / bsz.height);
    const float dw = bsz.width * s;
    const float dh = bsz.height * s;
    const float dx = bounds.left + (bounds.Width() - dw) * 0.5f;
    const float dy = bounds.top + (bounds.Height() - dh) * 0.5f;
    dc->DrawBitmap(bmp, D2D1::RectF(dx, dy, dx + dw, dy + dh), 1.0f,
                   D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
}

void DrawSandwichFolder(ID2D1DeviceContext* dc, const RectF& bounds,
                        ID2D1Bitmap1* cover_bmp,
                        ID2D1Bitmap1* custom_back_bmp,
                        ID2D1Bitmap1* custom_front_bmp,
                        const std::wstring& color_preset,
                        bool is_dark) {
    const float s = std::min(bounds.Width(), bounds.Height());
    const float ox = bounds.left + (bounds.Width() - s) * 0.5f;
    const float oy = bounds.top + (bounds.Height() - s) * 0.5f;
    const RectF sq{ox, oy, ox + s, oy + s};

    const core::ColorRgba base = !color_preset.empty()
        ? ResolveFolderColor(color_preset)
        : core::ColorRgba{0.99f, 0.78f, 0.27f, 1.0f};
    const core::ColorRgba back_col = Darken(base, is_dark ? 0.78f : 0.84f);

    // Layer 1: Back Plate
    if (custom_back_bmp) {
        DrawBitmapFit(dc, custom_back_bmp, sq);
    } else {
        ComPtr<ID2D1SolidColorBrush> br_back;
        dc->CreateSolidColorBrush(ToColorF(back_col), &br_back);
        const D2D1_RECT_F tab_r = D2D1::RectF(ox + s * 0.06f, oy + s * 0.12f, ox + s * 0.46f, oy + s * 0.34f);
        const D2D1_RECT_F body_r = D2D1::RectF(ox + s * 0.06f, oy + s * 0.22f, ox + s * 0.94f, oy + s * 0.88f);
        dc->FillRoundedRectangle(D2D1::RoundedRect(tab_r, s * 0.07f, s * 0.07f), br_back.Get());
        dc->FillRoundedRectangle(D2D1::RoundedRect(body_r, s * 0.08f, s * 0.08f), br_back.Get());
    }

    // Layer 2: Middle Media Thumbnail peeking out
    if (cover_bmp) {
        const D2D1_RECT_F thumb_r = D2D1::RectF(ox + s * 0.12f, oy + s * 0.21f, ox + s * 0.88f, oy + s * 0.78f);
        const D2D1_SIZE_F bsz = cover_bmp->GetSize();
        if (bsz.width > 0.0f && bsz.height > 0.0f) {
            const float tw = thumb_r.right - thumb_r.left;
            const float th = thumb_r.bottom - thumb_r.top;
            const float sc = std::max(tw / bsz.width, th / bsz.height);
            const float dw = bsz.width * sc;
            const float dh = bsz.height * sc;
            const float tx = thumb_r.left + (tw - dw) * 0.5f;
            const float ty = thumb_r.top + (th - dh) * 0.5f;

            D2D1_BITMAP_BRUSH_PROPERTIES1 bp = D2D1::BitmapBrushProperties1(
                D2D1_EXTEND_MODE_CLAMP, D2D1_EXTEND_MODE_CLAMP, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
            ComPtr<ID2D1BitmapBrush1> bb;
            if (SUCCEEDED(dc->CreateBitmapBrush(cover_bmp, &bp, nullptr, &bb)) && bb) {
                bb->SetTransform(D2D1::Matrix3x2F::Scale(sc, sc) * D2D1::Matrix3x2F::Translation(tx, ty));
                dc->FillRoundedRectangle(D2D1::RoundedRect(thumb_r, s * 0.06f, s * 0.06f), bb.Get());
            }
            ComPtr<ID2D1SolidColorBrush> br_rim;
            dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.45f), &br_rim);
            dc->DrawRoundedRectangle(D2D1::RoundedRect(thumb_r, s * 0.06f, s * 0.06f), br_rim.Get(), 1.0f);
        }
    }

    // Layer 3: Front Flap Overlay
    if (custom_front_bmp) {
        DrawBitmapFit(dc, custom_front_bmp, sq);
    } else if (!custom_back_bmp || cover_bmp) {
        ComPtr<ID2D1SolidColorBrush> br_sh;
        dc->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.22f), &br_sh);
        dc->FillRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(ox + s * 0.06f, oy + s * 0.44f, ox + s * 0.94f, oy + s * 0.89f),
                              s * 0.08f, s * 0.08f),
            br_sh.Get());

        const D2D1_RECT_F front_r = D2D1::RectF(ox + s * 0.06f, oy + s * 0.47f, ox + s * 0.94f, oy + s * 0.88f);
        ComPtr<ID2D1SolidColorBrush> br_front;
        dc->CreateSolidColorBrush(ToColorF(base), &br_front);
        dc->FillRoundedRectangle(D2D1::RoundedRect(front_r, s * 0.08f, s * 0.08f), br_front.Get());

        ComPtr<ID2D1SolidColorBrush> br_hi;
        dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, is_dark ? 0.32f : 0.48f), &br_hi);
        dc->DrawLine({front_r.left + s * 0.06f, front_r.top + 0.8f},
                     {front_r.right - s * 0.06f, front_r.top + 0.8f}, br_hi.Get(), 1.2f);
    }
}

} // namespace

std::wstring GetFolderDesktopIniIconPath(const std::wstring& folder_path) {
    if (folder_path.empty()) return {};
    const std::wstring key = core::ToLowerFast(folder_path);
    auto it = g_folder_ini_cache.find(key);
    if (it != g_folder_ini_cache.end()) return it->second;

    std::wstring resolved;
    const std::wstring ini = folder_path.ends_with(L"\\")
        ? (folder_path + L"desktop.ini")
        : (folder_path + L"\\desktop.ini");
    if (GetFileAttributesW(ini.c_str()) != INVALID_FILE_ATTRIBUTES) {
        wchar_t buf[MAX_PATH * 2]{};
        DWORD n = GetPrivateProfileStringW(L".ShellClassInfo", L"IconResource", L"",
                                           buf, static_cast<DWORD>(std::size(buf)), ini.c_str());
        if (n == 0) {
            n = GetPrivateProfileStringW(L".ShellClassInfo", L"IconFile", L"",
                                         buf, static_cast<DWORD>(std::size(buf)), ini.c_str());
        }
        if (n > 0) {
            resolved = buf;
            if (resolved.find(L':') == std::wstring::npos && !resolved.starts_with(L"\\") &&
                !resolved.starts_with(L"%")) {
                resolved = folder_path.ends_with(L"\\") ? (folder_path + resolved) : (folder_path + L"\\" + resolved);
            }
        }
    }

    if (g_folder_ini_cache.size() > 1024) g_folder_ini_cache.clear();
    g_folder_ini_cache[key] = resolved;
    return resolved;
}

bool SetFolderDesktopIniIcon(const std::wstring& folder_path, const std::wstring& icon_or_image_path,
                             std::wstring* err_out) {
    if (folder_path.empty() || icon_or_image_path.empty()) {
        if (err_out) *err_out = L"路径不能为空";
        return false;
    }

    std::wstring icon_resource = icon_or_image_path;
    const std::wstring low = core::ToLowerFast(icon_or_image_path);
    if (low.ends_with(L".png") || low.ends_with(L".jpg") || low.ends_with(L".jpeg") ||
        low.ends_with(L".bmp") || low.ends_with(L".webp")) {
        const std::wstring local_ico = folder_path.ends_with(L"\\")
            ? (folder_path + L".blink_folder_icon.ico")
            : (folder_path + L"\\.blink_folder_icon.ico");
        if (!EncodeImageToPngInIco(icon_or_image_path, local_ico)) {
            if (err_out) *err_out = L"图片转换为 ICO 图标失败";
            return false;
        }
        icon_resource = L".blink_folder_icon.ico,0";
    } else if (icon_resource.find(L',') == std::wstring::npos) {
        icon_resource += L",0";
    }

    const std::wstring ini = folder_path.ends_with(L"\\")
        ? (folder_path + L"desktop.ini")
        : (folder_path + L"\\desktop.ini");
    SetFileAttributesW(ini.c_str(), FILE_ATTRIBUTE_NORMAL);
    if (!WritePrivateProfileStringW(L".ShellClassInfo", L"IconResource", icon_resource.c_str(), ini.c_str())) {
        if (err_out) *err_out = L"写入 desktop.ini 失败（可能缺少写入权限）";
        return false;
    }
    WritePrivateProfileStringW(nullptr, nullptr, nullptr, ini.c_str());
    SetFileAttributesW(ini.c_str(), FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM);

    const DWORD dir_attr = GetFileAttributesW(folder_path.c_str());
    if (dir_attr != INVALID_FILE_ATTRIBUTES) {
        SetFileAttributesW(folder_path.c_str(), dir_attr | FILE_ATTRIBUTE_READONLY);
    }

    SHChangeNotify(SHCNE_UPDATEDIR, SHCNF_PATHW | SHCNF_FLUSHNOWAIT, folder_path.c_str(), nullptr);
    ClearSystemIconCache();
    return true;
}

bool ClearFolderDesktopIniIcon(const std::wstring& folder_path) {
    if (folder_path.empty()) return false;
    const std::wstring ini = folder_path.ends_with(L"\\")
        ? (folder_path + L"desktop.ini")
        : (folder_path + L"\\desktop.ini");
    const std::wstring local_ico = folder_path.ends_with(L"\\")
        ? (folder_path + L".blink_folder_icon.ico")
        : (folder_path + L"\\.blink_folder_icon.ico");

    SetFileAttributesW(ini.c_str(), FILE_ATTRIBUTE_NORMAL);
    DeleteFileW(ini.c_str());
    SetFileAttributesW(local_ico.c_str(), FILE_ATTRIBUTE_NORMAL);
    DeleteFileW(local_ico.c_str());

    const DWORD dir_attr = GetFileAttributesW(folder_path.c_str());
    if (dir_attr != INVALID_FILE_ATTRIBUTES) {
        SetFileAttributesW(folder_path.c_str(), dir_attr & ~FILE_ATTRIBUTE_READONLY);
    }
    SHChangeNotify(SHCNE_UPDATEDIR, SHCNF_PATHW | SHCNF_FLUSHNOWAIT, folder_path.c_str(), nullptr);
    ClearSystemIconCache();
    return true;
}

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
    const std::wstring& custom_folder_preset) {
    if (!dc) return;

    ComPtr<ID2D1Device> cur_dev;
    dc->GetDevice(&cur_dev);
    if (g_icon_cache_device != cur_dev.Get()) {
        g_sys_icon_cache.clear();
        g_custom_img_cache.clear();
        g_icon_cache_device = cur_dev.Get();
        g_icon_cache_dc = dc;
    }

    if (is_directory) {
        bool is_slow_net = is_remote || is_cloud_offline || full_path.starts_with(L"\\\\");
        if (!is_slow_net && !full_path.empty()) {
            SlowPathCheckerFn chk;
            {
                std::lock_guard<std::mutex> lk(g_async_icon_mu);
                chk = g_slow_path_checker;
            }
            if (chk && chk(full_path)) is_slow_net = true;
        }
        const std::wstring ini_icon = !is_slow_net
            ? GetFolderDesktopIniIconPath(full_path)
            : std::wstring{};
        const bool has_global_folder = !g_global_icon_style.global_folder_icon.empty();
        const bool force_global = g_global_icon_style.global_icon_override_custom && has_global_folder;
        const bool allow_sandwich = g_global_icon_style.folder_content_preview &&
                                    bounds.Width() >= 30.0f && !is_slow_net && !full_path.empty();

        if (!force_global && !ini_icon.empty()) {
            if (ID2D1Bitmap1* bmp = LoadCachedCustomIcon(dc, ini_icon)) {
                DrawBitmapFit(dc, bmp, bounds);
                return;
            }
        }

        ID2D1Bitmap1* back_bmp = nullptr;
        ID2D1Bitmap1* front_bmp = nullptr;
        const bool use_global = force_global || (custom_folder_preset.empty() && has_global_folder);
        if (use_global) {
            back_bmp = LoadCachedCustomIcon(dc, g_global_icon_style.global_folder_icon);
            if (!g_global_icon_style.global_folder_front_icon.empty()) {
                front_bmp = LoadCachedCustomIcon(dc, g_global_icon_style.global_folder_front_icon);
            }
        } else if (!g_global_icon_style.global_folder_front_icon.empty()) {
            front_bmp = LoadCachedCustomIcon(dc, g_global_icon_style.global_folder_front_icon);
        }

        if (allow_sandwich) {
            ComPtr<ID2D1Bitmap1> cover;
            if (TryGetFolderCoverBitmap(dc, full_path, cover) && cover) {
                DrawSandwichFolder(dc, bounds, cover.Get(), back_bmp, front_bmp,
                                   use_global ? std::wstring{} : custom_folder_preset, is_dark);
                return;
            }
        }

        if (back_bmp) {
            DrawBitmapFit(dc, back_bmp, bounds);
            if (front_bmp) DrawBitmapFit(dc, front_bmp, bounds);
            return;
        }

        DrawFileIcon(dc, bounds, category, is_reparse, is_cloud_offline, is_dark, custom_folder_preset);
        return;
    }

    std::wstring ext_clean = extension_lower;
    if (!ext_clean.empty() && ext_clean.front() == L'.') ext_clean.erase(ext_clean.begin());

    // Native vector Android .apk package icon fallback when Windows has no registered .apk shell icon
    if (ext_clean == L"apk" && g_global_icon_style.global_file_icon.empty()) {
        static std::once_flag s_apk_assoc_once;
        static bool s_has_custom_apk_assoc = false;
        std::call_once(s_apk_assoc_once, []() {
            wchar_t icon_spec[MAX_PATH]{};
            DWORD cch = static_cast<DWORD>(std::size(icon_spec));
            if (SUCCEEDED(AssocQueryStringW(ASSOCF_NONE, ASSOCSTR_DEFAULTICON, L".apk", nullptr, icon_spec, &cch)) &&
                icon_spec[0] != L'\0') {
                const std::wstring low = core::ToLowerFast(icon_spec);
                if (low.find(L"shell32.dll,0") == std::wstring::npos &&
                    low.find(L"imageres.dll,2") == std::wstring::npos) {
                    s_has_custom_apk_assoc = true;
                }
            }
        });
        if (!s_has_custom_apk_assoc) {
            const float s = std::min(bounds.Width(), bounds.Height());
            const float ox = bounds.left + (bounds.Width() - s) * 0.5f;
            const float oy = bounds.top + (bounds.Height() - s) * 0.5f;
            ComPtr<ID2D1SolidColorBrush> br_card, br_bot, br_fg, br_eye;
            dc->CreateSolidColorBrush(D2D1::ColorF(0.18f, 0.78f, 0.47f, 0.98f), &br_card);
            dc->CreateSolidColorBrush(D2D1::ColorF(0.11f, 0.58f, 0.34f, 0.98f), &br_bot);
            dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.96f), &br_fg);
            dc->CreateSolidColorBrush(D2D1::ColorF(0.13f, 0.66f, 0.39f, 1.0f), &br_eye);
            if (br_card && br_bot && br_fg && br_eye) {
                const D2D1_ROUNDED_RECT box = D2D1::RoundedRect(
                    D2D1::RectF(ox + s * 0.12f, oy + s * 0.10f, ox + s * 0.88f, oy + s * 0.90f),
                    s * 0.18f, s * 0.18f);
                dc->FillRoundedRectangle(box, br_card.Get());
                dc->DrawRoundedRectangle(box, br_bot.Get(), std::max(1.0f, s * 0.035f));
                const float st_w = std::max(1.2f, s * 0.055f);
                dc->DrawLine(D2D1::Point2F(ox + s * 0.36f, oy + s * 0.42f),
                             D2D1::Point2F(ox + s * 0.28f, oy + s * 0.28f), br_fg.Get(), st_w);
                dc->DrawLine(D2D1::Point2F(ox + s * 0.64f, oy + s * 0.42f),
                             D2D1::Point2F(ox + s * 0.72f, oy + s * 0.28f), br_fg.Get(), st_w);
                const D2D1_RECT_F clip_dome = D2D1::RectF(ox + s * 0.22f, oy + s * 0.30f, ox + s * 0.78f, oy + s * 0.68f);
                dc->PushAxisAlignedClip(clip_dome, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
                dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(ox + s * 0.50f, oy + s * 0.66f), s * 0.25f, s * 0.24f), br_fg.Get());
                dc->PopAxisAlignedClip();
                const float er = std::max(0.9f, s * 0.032f);
                dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(ox + s * 0.40f, oy + s * 0.54f), er, er), br_eye.Get());
                dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(ox + s * 0.60f, oy + s * 0.54f), er, er), br_eye.Get());
                dc->FillRoundedRectangle(
                    D2D1::RoundedRect(D2D1::RectF(ox + s * 0.32f, oy + s * 0.73f, ox + s * 0.68f, oy + s * 0.79f),
                                      s * 0.03f, s * 0.03f), br_fg.Get());
                return;
            }
        }
    }

    const bool large = (bounds.Width() >= 30.0f);
    const bool remote_per_file_icon = is_remote && !full_path.empty() &&
                                      (ext_clean == L"exe" || ext_clean == L"ico");
    const bool per_file_icon = remote_per_file_icon ||
                               (!is_remote && !is_cloud_offline && !full_path.empty() &&
                                (ext_clean == L"lnk" || ext_clean == L"exe" ||
                                 ext_clean == L"ico" || ext_clean == L"url" ||
                                 ext_clean == L"msc" || ext_clean == L"appref-ms"));

    if (!g_global_icon_style.global_file_icon.empty() &&
        (g_global_icon_style.global_icon_override_custom || !per_file_icon)) {
        if (ID2D1Bitmap1* gfbmp = LoadCachedCustomIcon(dc, g_global_icon_style.global_file_icon)) {
            DrawBitmapFit(dc, gfbmp, bounds);
            return;
        }
    }

    std::wstring key = large ? L"L|" : L"S|";
    if (per_file_icon) {
        key += L"P|" + core::ToLowerFast(full_path);
    } else {
        key += L"E|" + ext_clean;
    }

    ID2D1Bitmap1* bmp = nullptr;
    auto it = g_sys_icon_cache.find(key);
    if (it != g_sys_icon_cache.end()) {
        bmp = it->second.Get();
    } else if (per_file_icon) {
        bool has_ready = false;
        HICON ready_hico = nullptr;
        {
            std::lock_guard<std::mutex> lk(g_async_icon_mu);
            auto rit = g_async_icon_ready.find(key);
            if (rit != g_async_icon_ready.end()) {
                ready_hico = rit->second;
                g_async_icon_ready.erase(rit);
                has_ready = true;
            } else if (g_async_icon_inflight.find(key) == g_async_icon_inflight.end() &&
                       g_async_icon_queue.size() < 256) {
                g_async_icon_inflight.insert(key);
                g_async_icon_queue.push_back({key, full_path, large, ext_clean == L"lnk", remote_per_file_icon});
                EnsureAsyncIconWorkerLocked();
                g_async_icon_cv.notify_one();
            }
        }
        if (has_ready) {
            ComPtr<ID2D1Bitmap1> loaded;
            if (ready_hico) {
                loaded = HIconToD2DBitmap(dc, ready_hico);
                DestroyIcon(ready_hico);
            }
            if (g_sys_icon_cache.size() > 512) g_sys_icon_cache.clear();
            bmp = loaded.Get();
            g_sys_icon_cache[key] = std::move(loaded);
        } else {
            // Zero-I/O instant fallback on Frame 0: use cached extension icon while real icon loads
            const std::wstring fb_key = (large ? L"L|E|" : L"S|E|") + ext_clean;
            auto fbit = g_sys_icon_cache.find(fb_key);
            if (fbit != g_sys_icon_cache.end()) {
                bmp = fbit->second.Get();
            }
        }
    } else {
        SHFILEINFOW sfi{};
        const UINT flags = SHGFI_ICON | (large ? SHGFI_LARGEICON : SHGFI_SMALLICON) | SHGFI_USEFILEATTRIBUTES;
        const std::wstring probe = ext_clean.empty() ? L"file" : (L"file." + ext_clean);
        ComPtr<ID2D1Bitmap1> loaded;
        if (SHGetFileInfoW(probe.c_str(), FILE_ATTRIBUTE_NORMAL, &sfi, sizeof(sfi), flags) && sfi.hIcon) {
            loaded = HIconToD2DBitmap(dc, sfi.hIcon);
            DestroyIcon(sfi.hIcon);
        }
        if (g_sys_icon_cache.size() > 512) g_sys_icon_cache.clear();
        bmp = loaded.Get();
        g_sys_icon_cache[key] = std::move(loaded);
    }

    if (bmp) {
        const float s = std::min(bounds.Width(), bounds.Height());
        const float dx = bounds.left + (bounds.Width() - s) * 0.5f;
        const float dy = bounds.top + (bounds.Height() - s) * 0.5f;
        dc->DrawBitmap(bmp, D2D1::RectF(dx, dy, dx + s, dy + s), 1.0f,
                       D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
        if (is_cloud_offline && s >= 16.0f) {
            ComPtr<ID2D1SolidColorBrush> br_bg, br_fg;
            dc->CreateSolidColorBrush(D2D1::ColorF(0.06f, 0.09f, 0.14f, 0.78f), &br_bg);
            dc->CreateSolidColorBrush(D2D1::ColorF(0.45f, 0.82f, 1.0f, 0.98f), &br_fg);
            if (br_bg && br_fg) {
                const float r = std::clamp(s * 0.14f, 2.4f, 6.2f);
                const float cx = dx + s * 0.82f;
                const float cy = dy + s * 0.82f;
                dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), br_bg.Get());
                dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r * 0.58f, r * 0.58f), br_fg.Get());
            }
        }
    } else {
        DrawFileIcon(dc, bounds, category, is_reparse, is_cloud_offline, is_dark, custom_folder_preset);
    }
}

} // namespace blink::ui

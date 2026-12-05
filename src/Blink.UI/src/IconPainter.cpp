#include "Blink/UI/IconPainter.h"

#include <algorithm>
#include <d2d1effects.h>
#include <shellapi.h>
#include <unordered_map>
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

    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(wic->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
                                              WICDecodeMetadataCacheOnDemand, &decoder))) {
        return nullptr;
    }

    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, &frame))) return nullptr;

    ComPtr<IWICFormatConverter> converter;
    if (FAILED(wic->CreateFormatConverter(&converter))) return nullptr;
    if (FAILED(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppPBGRA,
                                     WICBitmapDitherTypeNone, nullptr, 0.0,
                                     WICBitmapPaletteTypeMedianCut))) {
        return nullptr;
    }

    ComPtr<ID2D1Bitmap1> bmp;
    D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_NONE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f, 96.0f);
    if (FAILED(dc->CreateBitmapFromWicBitmap(converter.Get(), &props, &bmp))) {
        return nullptr;
    }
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

    // Unified transform + single GaussianBlur pipeline (0.0f = exact sharp pass-through):
    // avoids CLSID_D2D1Scale DPI mismatch and guarantees zero size jump from 0% to 100%!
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
        case FluentGlyph::ViewCompact:
            line(0.16f, 0.24f, 0.84f, 0.24f);
            line(0.16f, 0.42f, 0.84f, 0.42f);
            line(0.16f, 0.60f, 0.84f, 0.60f);
            line(0.16f, 0.78f, 0.84f, 0.78f);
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

void ClearSystemIconCache() {
    g_sys_icon_cache.clear();
    g_icon_cache_dc = nullptr;
    g_icon_wic.Reset();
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

    // Folders keep Blink's Fluent vector icon (supports custom folder colors!)
    if (is_directory) {
        DrawFileIcon(dc, bounds, category, is_reparse, is_cloud_offline, is_dark, custom_folder_preset);
        return;
    }

    if (g_icon_cache_dc != dc) {
        g_sys_icon_cache.clear();
        g_icon_cache_dc = dc;
    }

    std::wstring ext_clean = extension_lower;
    if (!ext_clean.empty() && ext_clean.front() == L'.') ext_clean.erase(ext_clean.begin());

    const bool large = (bounds.Width() >= 30.0f);
    const bool per_file_icon = !is_remote && !is_cloud_offline && !full_path.empty() &&
                               (ext_clean == L"lnk" || ext_clean == L"exe" ||
                                ext_clean == L"ico" || ext_clean == L"url" ||
                                ext_clean == L"msc" || ext_clean == L"appref-ms");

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
    } else {
        SHFILEINFOW sfi{};
        UINT flags = SHGFI_ICON | (large ? SHGFI_LARGEICON : SHGFI_SMALLICON);
        DWORD_PTR ok = 0;
        if (per_file_icon) {
            if (ext_clean == L"lnk") flags |= SHGFI_LINKOVERLAY;
            ok = SHGetFileInfoW(full_path.c_str(), 0, &sfi, sizeof(sfi), flags);
        } else {
            const std::wstring probe = ext_clean.empty() ? L"file" : (L"file." + ext_clean);
            ok = SHGetFileInfoW(probe.c_str(), FILE_ATTRIBUTE_NORMAL, &sfi, sizeof(sfi),
                                flags | SHGFI_USEFILEATTRIBUTES);
        }

        ComPtr<ID2D1Bitmap1> loaded;
        if (ok && sfi.hIcon) {
            loaded = HIconToD2DBitmap(dc, sfi.hIcon);
            DestroyIcon(sfi.hIcon);
        }
        if (g_sys_icon_cache.size() > 512) {
            g_sys_icon_cache.clear();
        }
        bmp = loaded.Get();
        g_sys_icon_cache[key] = std::move(loaded);
    }

    if (bmp) {
        const float s = std::min(bounds.Width(), bounds.Height());
        const float dx = bounds.left + (bounds.Width() - s) * 0.5f;
        const float dy = bounds.top + (bounds.Height() - s) * 0.5f;
        dc->DrawBitmap(bmp, D2D1::RectF(dx, dy, dx + s, dy + s), 1.0f,
                       D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
    } else {
        DrawFileIcon(dc, bounds, category, is_reparse, is_cloud_offline, is_dark, custom_folder_preset);
    }
}

} // namespace blink::ui

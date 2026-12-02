#include "Blink/UI/IconPainter.h"

#include <algorithm>
#include <d2d1effects.h>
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
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    if (FAILED(dc->CreateBitmapFromWicBitmap(converter.Get(), &props, &bmp))) {
        return nullptr;
    }
    return bmp;
}

void DrawWallpaperCover(ID2D1DeviceContext* dc, ID2D1Bitmap1* bmp,
                        float width, float height, float opacity, float blur_sigma) {
    if (!dc || !bmp || width <= 1.0f || height <= 1.0f || opacity <= 0.0f) return;

    const D2D1_SIZE_F sz = bmp->GetSize();
    if (sz.width <= 0.0f || sz.height <= 0.0f) return;

    const float scale = std::max(width / sz.width, height / sz.height);
    const float draw_w = sz.width * scale;
    const float draw_h = sz.height * scale;
    const float x = (width - draw_w) * 0.5f;
    const float y = (height - draw_h) * 0.5f;
    const float clamped_op = std::clamp(opacity, 0.0f, 1.0f);

    if (blur_sigma > 0.5f) {
        ComPtr<ID2D1Effect> blur;
        ComPtr<ID2D1Effect> scale_fx;
        if (SUCCEEDED(dc->CreateEffect(CLSID_D2D1Scale, &scale_fx)) &&
            SUCCEEDED(dc->CreateEffect(CLSID_D2D1GaussianBlur, &blur))) {
            scale_fx->SetInput(0, bmp);
            scale_fx->SetValue(D2D1_SCALE_PROP_SCALE, D2D1::Vector2F(scale, scale));
            blur->SetInputEffect(0, scale_fx.Get());
            blur->SetValue(D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION, std::clamp(blur_sigma, 0.0f, 24.0f));
            blur->SetValue(D2D1_GAUSSIANBLUR_PROP_BORDER_MODE, D2D1_BORDER_MODE_HARD);
            dc->PushLayer(D2D1::LayerParameters1(
                D2D1::RectF(0, 0, width, height), nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                D2D1::IdentityMatrix(), clamped_op), nullptr);
            dc->DrawImage(blur.Get(), D2D1::Point2F(x, y));
            dc->PopLayer();
            return;
        }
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

} // namespace blink::ui

#include "BlinkWindow.h"

#include "Blink/UI/IconPainter.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace blink::app {

namespace {

constexpr core::ColorRgba kAccentSwatches[] = {
    {0.29f, 0.62f, 1.00f, 1.0f}, // Fluent Sky
    {0.56f, 0.44f, 0.98f, 1.0f}, // Iris Violet
    {0.16f, 0.76f, 0.62f, 1.0f}, // Mint Teal
    {0.96f, 0.56f, 0.24f, 1.0f}, // Warm Amber
    {0.93f, 0.36f, 0.54f, 1.0f}, // Rose Coral
};

const wchar_t* kFolderColorKeys[] = {
    L"gold", L"blue", L"violet", L"mint", L"rose", L"slate"
};

D2D1_RECT_F ToD2D(const ui::RectF& r) {
    return D2D1::RectF(r.left, r.top, r.right, r.bottom);
}

D2D1_ROUNDED_RECT ToRounded(const ui::RectF& r, float radius) {
    return D2D1::RoundedRect(ToD2D(r), radius, radius);
}

ui::FluentGlyph GlyphForPlace(const std::wstring& name) {
    if (name.find(L"主页") != std::wstring::npos) return ui::FluentGlyph::Home;
    if (name.find(L"桌面") != std::wstring::npos) return ui::FluentGlyph::Desktop;
    if (name.find(L"下载") != std::wstring::npos) return ui::FluentGlyph::Downloads;
    if (name.find(L"文档") != std::wstring::npos) return ui::FluentGlyph::Documents;
    if (name.find(L"图片") != std::wstring::npos) return ui::FluentGlyph::Pictures;
    if (name.find(L"音乐") != std::wstring::npos) return ui::FluentGlyph::Music;
    if (name.find(L"视频") != std::wstring::npos) return ui::FluentGlyph::Videos;
    if (name.find(L"OneDrive") != std::wstring::npos) return ui::FluentGlyph::Cloud;
    if (name.find(L"回收站") != std::wstring::npos) return ui::FluentGlyph::Trash;
    return ui::FluentGlyph::Home;
}

ui::FluentGlyph GlyphForViewMode(core::ViewMode m) {
    switch (m) {
        case core::ViewMode::Details: return ui::FluentGlyph::ViewDetails;
        case core::ViewMode::Grid:    return ui::FluentGlyph::ViewGrid;
        case core::ViewMode::Compact:   return ui::FluentGlyph::ViewCompact;
        case core::ViewMode::PhotoWall: return ui::FluentGlyph::Pictures;
    }
    return ui::FluentGlyph::ViewDetails;
}

const wchar_t* ViewModeName(core::ViewMode m) {
    switch (m) {
        case core::ViewMode::Details:   return L"详细";
        case core::ViewMode::Grid:      return L"网格";
        case core::ViewMode::Compact:   return L"紧凑";
        case core::ViewMode::PhotoWall: return L"照片墙";
    }
    return L"详细";
}

bool SameColor(const core::ColorRgba& a, const core::ColorRgba& b) {
    return std::abs(a.r - b.r) < 0.05f && std::abs(a.g - b.g) < 0.05f && std::abs(a.b - b.b) < 0.05f;
}

} // namespace

void BlinkWindow::InitTextFormats() {
    // Strict 3-size body discipline (16px heading, 13px primary body, 11.5px secondary metadata)
    const wchar_t* font = L"Segoe UI Variable Text";
    fmt_title_ = host_.CreateTextFormat(font, 16.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    fmt_body_ = host_.CreateTextFormat(font, 13.0f, DWRITE_FONT_WEIGHT_NORMAL);
    fmt_body_bold_ = host_.CreateTextFormat(font, 13.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    fmt_small_ = host_.CreateTextFormat(font, 11.5f, DWRITE_FONT_WEIGHT_NORMAL);
    fmt_right_ = host_.CreateTextFormat(
        font, 12.0f, DWRITE_FONT_WEIGHT_NORMAL,
        DWRITE_TEXT_ALIGNMENT_TRAILING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    fmt_center_ = host_.CreateTextFormat(
        font, 12.0f, DWRITE_FONT_WEIGHT_NORMAL,
        DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
}

void BlinkWindow::Render() {
    LARGE_INTEGER frame_start{};
    QueryPerformanceCounter(&frame_start);
    if (IsInlineItemEditMode(edit_mode_)) {
        inline_edit_rect_ = {};
    }

    auto* dc = host_.BeginDraw();
    if (!dc) return;

    const float W = host_.WidthDip();
    const float H = host_.HeightDip();
    hits_.clear();

    auto br_tint = host_.CreateBrush(palette_.window_tint);
    auto br_sidebar = host_.CreateBrush(palette_.sidebar_bg);
    auto br_card = host_.CreateBrush(palette_.card_bg);
    auto br_hover = host_.CreateBrush(palette_.card_hover);
    auto br_active = host_.CreateBrush(palette_.card_active);
    auto br_border = host_.CreateBrush(palette_.border);
    auto br_text = host_.CreateBrush(palette_.text_primary);
    auto br_muted = host_.CreateBrush(palette_.text_secondary);
    auto br_accent = host_.CreateBrush(palette_.accent);
    auto br_accent_sub = host_.CreateBrush(palette_.accent_subtle);
    auto br_danger = host_.CreateBrush(palette_.danger);
    auto br_white = host_.CreateBrush({1.0f, 1.0f, 1.0f, 1.0f});
    auto br_rim = host_.CreateBrush(palette_.is_dark
        ? core::ColorRgba{1.0f, 1.0f, 1.0f, 0.14f}
        : core::ColorRgba{1.0f, 1.0f, 1.0f, 0.70f});

    auto push_hit = [&](const ui::RectF& r, HitKind k, int p = 0, int p2 = 0) -> bool {
        const int idx = static_cast<int>(hits_.size());
        hits_.push_back({r, k, p, p2});
        return idx == hovered_hit_;
    };

    auto draw_text = [&](const std::wstring& s, const ui::RectF& r,
                         IDWriteTextFormat* fmt, ID2D1Brush* br) {
        dc->DrawTextW(s.c_str(), static_cast<UINT32>(s.size()), fmt, ToD2D(r), br,
                      D2D1_DRAW_TEXT_OPTIONS_CLIP);
    };

    // 1. Backdrop tint + optional custom wallpaper with GPU Gaussian blur
    dc->Clear(D2D1::ColorF(0, 0.0f));
    if (host_.HasVideoLayer()) {
        // Let the underlying DirectComposition hardware video layer shine through cleanly in all backdrop modes
        core::ColorRgba vt = palette_.window_tint;
        vt.a *= (1.0f - std::clamp(settings_.wallpaper_opacity, 0.10f, 1.0f) * 0.88f);
        auto br_vt = host_.CreateBrush(vt);
        dc->FillRectangle(D2D1::RectF(0, 0, W, H), br_vt.Get());
    } else {
        dc->FillRectangle(D2D1::RectF(0, 0, W, H), br_tint.Get());
    }
    if (wallpaper_bmp_) {
        // Wallpaper blur is controlled exclusively by wallpaper_clarity (100% = crisp 0px blur),
        // completely decoupled from window backdrop glass_intensity!
        const float blur_sigma = (1.0f - std::clamp(settings_.wallpaper_clarity, 0.0f, 1.0f)) * 18.0f;
        ui::DrawWallpaperCover(dc, wallpaper_bmp_.Get(), W, H,
                               settings_.wallpaper_opacity, blur_sigma);
    }

    // 1b. Windows 7 Aero Glass signature 45° diagonal reflection streaks & glossy titlebar sheen
    if (settings_.theme.backdrop == core::BackdropMode::AeroGlass) {
        const float sheen_mul = palette_.is_dark ? 1.0f : 1.35f;
        const D2D1_GRADIENT_STOP aero_stops[] = {
            {0.00f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.00f)},
            {0.14f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.13f * sheen_mul)},
            {0.21f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.03f * sheen_mul)},
            {0.30f, D2D1::ColorF(0.88f, 0.96f, 1.0f, 0.17f * sheen_mul)},
            {0.37f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.02f * sheen_mul)},
            {0.58f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.09f * sheen_mul)},
            {0.66f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.00f)},
            {1.00f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.00f)},
        };
        ui::ComPtr<ID2D1GradientStopCollection> gsc;
        if (SUCCEEDED(dc->CreateGradientStopCollection(aero_stops, static_cast<UINT32>(std::size(aero_stops)), &gsc))) {
            ui::ComPtr<ID2D1LinearGradientBrush> aero_br;
            if (SUCCEEDED(dc->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(D2D1::Point2F(0.0f, 0.0f), D2D1::Point2F(W * 0.78f, H * 0.62f)),
                    gsc.Get(), &aero_br))) {
                dc->FillRectangle(D2D1::RectF(0.0f, 0.0f, W, H), aero_br.Get());
            }
        }
        const D2D1_GRADIENT_STOP top_stops[] = {
            {0.00f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.24f * sheen_mul)},
            {0.48f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.08f * sheen_mul)},
            {0.52f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.02f * sheen_mul)},
            {1.00f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.00f)},
        };
        ui::ComPtr<ID2D1GradientStopCollection> tgsc;
        if (SUCCEEDED(dc->CreateGradientStopCollection(top_stops, static_cast<UINT32>(std::size(top_stops)), &tgsc))) {
            ui::ComPtr<ID2D1LinearGradientBrush> top_br;
            if (SUCCEEDED(dc->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(D2D1::Point2F(0.0f, 0.0f), D2D1::Point2F(0.0f, kTitleBarHeight + 12.0f)),
                    tgsc.Get(), &top_br))) {
                dc->FillRectangle(D2D1::RectF(0.0f, 0.0f, W, kTitleBarHeight + 12.0f), top_br.Get());
            }
        }
    }

    // 2. Top Titlebar (Integrated Tabs + Crisp 1px Vector Caption Icons)
    const float btn_w = 46.0f;
    const ui::RectF r_close{W - btn_w, 0.0f, W, kTitleBarHeight};
    const ui::RectF r_max{W - btn_w * 2.0f, 0.0f, W - btn_w, kTitleBarHeight};
    const ui::RectF r_min{W - btn_w * 3.0f, 0.0f, W - btn_w * 2.0f, kTitleBarHeight};
    max_button_rect_ = r_max;

    const bool hov_min = push_hit(r_min, HitKind::CaptionMin);
    const bool hov_max = push_hit(r_max, HitKind::CaptionMax);
    const bool hov_close = push_hit(r_close, HitKind::CaptionClose);
    if (hov_min) dc->FillRectangle(ToD2D(r_min), br_hover.Get());
    if (hov_max) dc->FillRectangle(ToD2D(r_max), br_hover.Get());
    if (hov_close) dc->FillRectangle(ToD2D(r_close), br_danger.Get());

    {
        const float cy_c = kTitleBarHeight * 0.5f;
        const float mx = (r_min.left + r_min.right) * 0.5f;
        dc->DrawLine(D2D1::Point2F(mx - 5.0f, cy_c), D2D1::Point2F(mx + 5.0f, cy_c), br_text.Get(), 1.15f);

        const float xx = (r_max.left + r_max.right) * 0.5f;
        if (IsZoomed(hwnd_)) {
            dc->DrawRectangle(D2D1::RectF(xx - 4.5f, cy_c - 2.5f, xx + 2.5f, cy_c + 4.5f), br_text.Get(), 1.15f);
            dc->DrawLine(D2D1::Point2F(xx - 2.5f, cy_c - 4.5f), D2D1::Point2F(xx + 4.5f, cy_c - 4.5f), br_text.Get(), 1.15f);
            dc->DrawLine(D2D1::Point2F(xx + 4.5f, cy_c - 4.5f), D2D1::Point2F(xx + 4.5f, cy_c + 2.5f), br_text.Get(), 1.15f);
        } else {
            dc->DrawRectangle(D2D1::RectF(xx - 4.5f, cy_c - 4.5f, xx + 4.5f, cy_c + 4.5f), br_text.Get(), 1.15f);
        }

        const float cx = (r_close.left + r_close.right) * 0.5f;
        ID2D1Brush* close_br = hov_close ? br_white.Get() : br_text.Get();
        dc->DrawLine(D2D1::Point2F(cx - 4.5f, cy_c - 4.5f), D2D1::Point2F(cx + 4.5f, cy_c + 4.5f), close_br, 1.25f);
        dc->DrawLine(D2D1::Point2F(cx + 4.5f, cy_c - 4.5f), D2D1::Point2F(cx - 4.5f, cy_c + 4.5f), close_br, 1.25f);
    }

    // Refined Brand Wordmark (embedded sakura silhouette logo + Blink title; right-click opens Preferences)
    const ui::RectF brand_r{6.0f, 3.0f, 92.0f, kTitleBarHeight - 3.0f};
    const bool hov_brand = push_hit(brand_r, HitKind::BrandLogo);
    if (hov_brand) dc->FillRoundedRectangle(ToRounded(brand_r, 7.0f), br_hover.Get());
    if (app_logo_bmp_) {
        const float logo_s = 24.0f;
        const float ly = (kTitleBarHeight - logo_s) * 0.5f;
        if (!palette_.is_dark) {
            auto br_badge = host_.CreateBrush({0.09f, 0.11f, 0.16f, 0.90f});
            dc->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(11.0f, ly - 1.0f, 13.0f + logo_s, ly + logo_s + 1.0f), 6.0f, 6.0f),
                br_badge.Get());
        }
        dc->DrawBitmap(app_logo_bmp_.Get(),
                       D2D1::RectF(12.0f, ly, 12.0f + logo_s, ly + logo_s),
                       1.0f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
    } else {
        dc->FillRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(14.0f, kTitleBarHeight * 0.5f - 7.0f, 28.0f, kTitleBarHeight * 0.5f + 7.0f),
                              4.0f, 4.0f),
            br_accent.Get());
    }
    draw_text(L"Blink", {39.0f, 0.0f, 92.0f, kTitleBarHeight}, fmt_title_.Get(), br_text.Get());

    // Tabs strip (with 1:1 hand-following dragged tab rendered on top)
    const float tabs_start_x = 96.0f;
    float tx = tabs_start_x;
    const float tabs_avail = std::max(120.0f, r_min.left - tx - 44.0f);
    const float tab_w = std::clamp(tabs_avail / static_cast<float>(std::max<size_t>(1, tabs_.size())),
                                   112.0f, 196.0f);
    auto draw_one_tab = [&](int i, const ui::RectF& tr, bool is_lifted) {
        const bool active = (i == active_tab_);
        const bool hov = is_lifted ? true : push_hit(tr, HitKind::TabSelect, i);
        if (active || is_lifted) {
            dc->FillRoundedRectangle(ToRounded(tr, 8.0f), br_active.Get());
            dc->DrawRoundedRectangle(ToRounded(tr, 8.0f), is_lifted ? br_accent.Get() : br_border.Get(), is_lifted ? 1.6f : 0.8f);
            dc->DrawLine(D2D1::Point2F(tr.left + 8.0f, tr.top + 0.5f),
                         D2D1::Point2F(tr.right - 8.0f, tr.top + 0.5f), br_rim.Get(), 1.0f);
            if (active) {
                if (!tab_ind_initialized_ || is_lifted) {
                    tab_ind_x_.Snap(tr.left + 14.0f);
                    tab_ind_w_.Snap(tr.Width() - 28.0f);
                    tab_ind_initialized_ = true;
                } else {
                    tab_ind_x_.target = tr.left + 14.0f;
                    tab_ind_w_.target = tr.Width() - 28.0f;
                }
            }
        } else if (hov) {
            dc->FillRoundedRectangle(ToRounded(tr, 8.0f), br_hover.Get());
        }
        const std::wstring title = tabs_[static_cast<size_t>(i)].Active().DisplayTitle();
        draw_text(title, {tr.left + 12.0f, tr.top, tr.right - 24.0f, tr.bottom},
                  (active || is_lifted) ? fmt_body_bold_.Get() : fmt_body_.Get(),
                  (active || is_lifted) ? br_text.Get() : br_muted.Get());
        if (tabs_.size() > 1 && !is_lifted) {
            const ui::RectF cr{tr.right - 22.0f, tr.top + 6.0f, tr.right - 4.0f, tr.bottom - 6.0f};
            if (push_hit(cr, HitKind::TabClose, i)) {
                dc->FillRoundedRectangle(ToRounded(cr, 5.0f), br_hover.Get());
            }
            draw_text(L"×", cr, fmt_center_.Get(), br_muted.Get());
        }
    };
    const bool draw_floating_in_bar = (dragging_tab_ >= 0 && dragging_tab_ < static_cast<int>(tabs_.size()) &&
                                       tab_drag_moved_ && !tab_ghost_active_);
    for (int i = 0; i < static_cast<int>(tabs_.size()); ++i) {
        const ui::RectF tr{tx, 5.0f, tx + tab_w - 6.0f, kTitleBarHeight - 2.0f};
        if (draw_floating_in_bar && i == dragging_tab_) {
            // Register hit slot for swap math, draw lifted tab on top after loop
            push_hit(tr, HitKind::TabSelect, i);
        } else if (tab_ghost_active_ && i == dragging_tab_) {
            // Ghost pill is outside the tab bar; show subtle dashed/dim slot placeholder
            dc->DrawRoundedRectangle(ToRounded(tr, 8.0f), br_border.Get(), 1.0f);
        } else {
            draw_one_tab(i, tr, false);
        }
        tx += tab_w;
    }
    if (draw_floating_in_bar) {
        const float max_left = std::max(tabs_start_x, tx - tab_w);
        const float fl = std::clamp(drag_cur_x_ - drag_grab_offset_x_, tabs_start_x - 8.0f, max_left + 8.0f);
        const ui::RectF fr{fl, 4.0f, fl + tab_w - 6.0f, kTitleBarHeight - 2.0f};
        draw_one_tab(dragging_tab_, fr, true);
    }

    if (tab_ind_initialized_) {
        dc->FillRoundedRectangle(
            ToRounded({tab_ind_x_.value, kTitleBarHeight - 4.5f,
                       tab_ind_x_.value + tab_ind_w_.value, kTitleBarHeight - 2.0f}, 1.25f),
            br_accent.Get());
    }

    const ui::RectF add_r{tx + 2.0f, 7.0f, tx + 30.0f, kTitleBarHeight - 5.0f};
    if (push_hit(add_r, HitKind::TabAdd)) {
        dc->FillRoundedRectangle(ToRounded(add_r, 6.0f), br_hover.Get());
    }
    draw_text(L"+", add_r, fmt_center_.Get(), br_muted.Get());

    // 3. Whisper-Quiet Command & Breadcrumb Toolbar (No noisy button walls!)
    const float tb_y = kTitleBarHeight + 2.0f;
    const auto& ws = tabs_[static_cast<size_t>(active_tab_)];
    const auto& active_pane = ws.Active();

    float bx = 12.0f;
    auto nav_icon_btn = [&](ui::FluentGlyph g, HitKind kind, bool enabled) {
        const ui::RectF r{bx, tb_y + 5.0f, bx + 30.0f, tb_y + 35.0f};
        const bool hov = enabled && push_hit(r, kind);
        if (hov) dc->FillRoundedRectangle(ToRounded(r, 7.0f), br_hover.Get());
        const core::ColorRgba col = enabled
            ? palette_.text_primary
            : core::ColorRgba{palette_.text_secondary.r, palette_.text_secondary.g, palette_.text_secondary.b, 0.40f};
        ui::DrawFluentGlyph(dc, {r.left + 7.0f, r.top + 7.0f, r.right - 7.0f, r.bottom - 7.0f}, g, col, 1.4f);
        bx += 32.0f;
    };
    const bool active_is_remote = IsPaneRemote(active_pane);
    const bool remote_can_up = (active_is_remote && active_pane.remote_dir.size() > 1);
    nav_icon_btn(ui::FluentGlyph::Back, HitKind::NavBack, active_pane.CanGoBack() || remote_can_up);
    nav_icon_btn(ui::FluentGlyph::Forward, HitKind::NavForward, active_pane.CanGoForward());
    nav_icon_btn(ui::FluentGlyph::Up, HitKind::NavUp, active_pane.CanGoUp() || remote_can_up);
    nav_icon_btn(ui::FluentGlyph::Refresh, HitKind::NavRefresh, true);
    bx += 8.0f;

    // Right-anchored quiet action cluster (exact layout from W - 12 going left -> zero clipping!)
    const float right_cluster_w = ws.split_mode ? 500.0f : 444.0f;
    const float filter_w = std::clamp((W - bx - right_cluster_w) * 0.30f, 160.0f, 240.0f);
    const float addr_right = std::max(bx + 110.0f, W - right_cluster_w - filter_w - 22.0f);

    // Interactive Breadcrumb Address Bar
    addr_bar_rect_ = {bx, tb_y + 5.0f, addr_right, tb_y + 35.0f};
    const bool addr_editing = (edit_mode_ == EditOverlayMode::AddressBar);
    dc->FillRoundedRectangle(ToRounded(addr_bar_rect_, 8.0f), br_card.Get());
    dc->DrawRoundedRectangle(ToRounded(addr_bar_rect_, 8.0f),
                             addr_editing ? br_accent.Get() : br_border.Get(),
                             addr_editing ? 1.5f : 0.8f);
    push_hit(addr_bar_rect_, HitKind::AddressEdit);

    if (active_is_remote) {
        active_crumbs_.clear();
        active_crumbs_.push_back({L"主页", L""});
        const auto& rp = remotes_[static_cast<size_t>(active_pane.remote_idx)];
        const std::wstring root_lbl = rp.name.empty() ? rp.endpoint : rp.name;
        active_crumbs_.push_back({root_lbl, L"/"});
        const std::wstring norm_r = remote::NormalizeRemotePath(active_pane.remote_dir);
        size_t pos = 1;
        while (pos < norm_r.size()) {
            const size_t next = norm_r.find(L'/', pos);
            const size_t end = (next == std::wstring::npos) ? norm_r.size() : next;
            if (end > pos) {
                active_crumbs_.push_back({norm_r.substr(pos, end - pos), norm_r.substr(0, end)});
            }
            if (next == std::wstring::npos) break;
            pos = next + 1;
        }
    } else {
        active_crumbs_ = active_pane.BuildBreadcrumbs();
    }

    if (addr_editing) {
        RenderActiveEditOverlay(dc, addr_bar_rect_);
    } else {
        auto measure_crumb = [](const std::wstring& lbl) -> float {
            float w = 16.0f;
            for (wchar_t ch : lbl) w += (ch > 127) ? 13.5f : 7.4f;
            return std::clamp(w, 28.0f, 148.0f);
        };
        std::vector<float> widths(active_crumbs_.size(), 0.0f);
        float total_w = 0.0f;
        for (size_t i = 0; i < active_crumbs_.size(); ++i) {
            widths[i] = measure_crumb(active_crumbs_[i].label);
            total_w += widths[i] + (i + 1 < active_crumbs_.size() ? 12.0f : 0.0f);
        }
        const float avail_w = std::max(40.0f, addr_bar_rect_.Width() - 20.0f);
        size_t start_idx = 0;
        while (start_idx + 1 < active_crumbs_.size() && total_w > avail_w) {
            total_w -= (widths[start_idx] + 12.0f);
            ++start_idx;
        }

        float cx_crumb = addr_bar_rect_.left + 8.0f;
        if (start_idx > 0) {
            draw_text(L"…", {cx_crumb, addr_bar_rect_.top + 3.0f, cx_crumb + 16.0f, addr_bar_rect_.bottom - 3.0f},
                      fmt_center_.Get(), br_muted.Get());
            cx_crumb += 16.0f;
        }
        for (size_t i = start_idx; i < active_crumbs_.size(); ++i) {
            const auto& c = active_crumbs_[i];
            const float est_w = std::min(widths[i], std::max(28.0f, addr_bar_rect_.right - 12.0f - cx_crumb));
            if (cx_crumb + 20.0f > addr_bar_rect_.right - 8.0f) break;
            const ui::RectF cr{cx_crumb, addr_bar_rect_.top + 3.0f, cx_crumb + est_w, addr_bar_rect_.bottom - 3.0f};
            if (push_hit(cr, HitKind::CrumbClick, static_cast<int>(i))) {
                dc->FillRoundedRectangle(ToRounded(cr, 5.0f), br_hover.Get());
            }
            const bool is_last = (i + 1 == active_crumbs_.size());
            draw_text(c.label, cr, is_last ? fmt_body_bold_.Get() : fmt_center_.Get(),
                      is_last ? br_text.Get() : br_muted.Get());
            cx_crumb += est_w;
            if (!is_last && cx_crumb + 12.0f < addr_bar_rect_.right - 8.0f) {
                draw_text(L"›", {cx_crumb, cr.top, cx_crumb + 12.0f, cr.bottom}, fmt_center_.Get(), br_muted.Get());
                cx_crumb += 12.0f;
            }
        }
    }

    // Unified Search / Global Instant Search Input
    filter_box_rect_ = {addr_right + 8.0f, tb_y + 5.0f, addr_right + 8.0f + filter_w, tb_y + 35.0f};
    dc->FillRoundedRectangle(ToRounded(filter_box_rect_, 8.0f), br_card.Get());
    dc->DrawRoundedRectangle(ToRounded(filter_box_rect_, 8.0f),
                             (edit_mode_ == EditOverlayMode::FilterBox || !active_pane.filter_text.empty() || global_search_mode_)
                                 ? br_accent.Get() : br_border.Get(),
                             edit_mode_ == EditOverlayMode::FilterBox ? 1.5f : 0.8f);
    push_hit(filter_box_rect_, HitKind::FilterEdit);

    if (edit_mode_ == EditOverlayMode::FilterBox) {
        RenderActiveEditOverlay(dc, filter_box_rect_);
    } else {
        ui::DrawFluentGlyph(dc,
                            {filter_box_rect_.left + 9.0f, filter_box_rect_.top + 8.0f,
                             filter_box_rect_.left + 23.0f, filter_box_rect_.top + 22.0f},
                            ui::FluentGlyph::Search,
                            global_search_mode_ ? palette_.accent : palette_.text_secondary, 1.35f);
        const std::wstring ftxt = active_pane.filter_text.empty()
            ? (global_search_mode_ ? L"全盘秒搜 / 拼音 (Ctrl+K)" : L"筛选当前目录 (Ctrl+F)")
            : active_pane.filter_text;
        draw_text(ftxt, {filter_box_rect_.left + 28.0f, filter_box_rect_.top,
                         filter_box_rect_.right - 24.0f, filter_box_rect_.bottom},
                  fmt_small_.Get(),
                  active_pane.filter_text.empty() ? br_muted.Get() : br_text.Get());
        if (!active_pane.filter_text.empty()) {
            const ui::RectF clr{filter_box_rect_.right - 22.0f, filter_box_rect_.top + 4.0f,
                                filter_box_rect_.right - 4.0f, filter_box_rect_.bottom - 4.0f};
            if (push_hit(clr, HitKind::FilterClear)) {
                dc->FillRoundedRectangle(ToRounded(clr, 5.0f), br_hover.Get());
            }
            draw_text(L"×", clr, fmt_center_.Get(), br_muted.Get());
        }
    }

    // Quiet Borderless Toolbar Items (zero visual noise at rest, crisp hover/active highlight)
    float rx = filter_box_rect_.right + 10.0f;
    auto quiet_tool = [&](ui::FluentGlyph g, const wchar_t* label, float w, HitKind k, bool active) {
        const ui::RectF r{rx, tb_y + 5.0f, rx + w, tb_y + 35.0f};
        const bool hov = push_hit(r, k);
        if (active) {
            dc->FillRoundedRectangle(ToRounded(r, 7.0f), br_accent_sub.Get());
        } else if (hov) {
            dc->FillRoundedRectangle(ToRounded(r, 7.0f), br_hover.Get());
        }
        const core::ColorRgba gcol = active ? palette_.accent : palette_.text_primary;
        ui::DrawFluentGlyph(dc, {r.left + 8.0f, r.top + 8.0f, r.left + 22.0f, r.top + 22.0f}, g, gcol, 1.35f);
        draw_text(label, {r.left + 24.0f, r.top, r.right - 4.0f, r.bottom},
                  fmt_small_.Get(), active ? br_accent.Get() : br_text.Get());
        rx += w + 4.0f;
    };

    quiet_tool(ui::FluentGlyph::Search, global_search_mode_ ? L"全盘" : L"搜盘", 54.0f, HitKind::GlobalSearchToggle, global_search_mode_);
    // Subtle vertical divider
    dc->DrawLine(D2D1::Point2F(rx + 2.0f, tb_y + 10.0f), D2D1::Point2F(rx + 2.0f, tb_y + 30.0f), br_border.Get(), 1.0f);
    rx += 7.0f;
    const std::wstring view_lbl = std::wstring(ViewModeName(active_pane.view_mode)) + L" ▾";
    quiet_tool(GlyphForViewMode(active_pane.view_mode), view_lbl.c_str(), 66.0f, HitKind::ViewModeToggle, false);
    const std::wstring sort_lbl = std::wstring(core::SortFieldShortLabel(active_pane.sort_field)) +
                                  (active_pane.sort_asc ? L" ▲" : L" ▼");
    const bool has_pane_view_ov = (!active_pane.is_search_view) &&
                                  core::HasCustomFolderViewOverride(settings_, ScopeKeyForPane(active_pane));
    quiet_tool(ui::FluentGlyph::Sort, sort_lbl.c_str(), 60.0f, HitKind::SortModeToggle, has_pane_view_ov);
    quiet_tool(ui::FluentGlyph::SplitPane, L"分屏", 54.0f, HitKind::SplitToggle, ws.split_mode);
    if (ws.split_mode) {
        quiet_tool(ui::FluentGlyph::Refresh, L"对比", 52.0f, HitKind::CompareToggle, compare_mode_);
    }
    quiet_tool(ui::FluentGlyph::PreviewPane, L"预览", 54.0f, HitKind::PreviewToggle, show_preview_pane_);
    quiet_tool(ui::FluentGlyph::Eye, L"隐藏", 52.0f, HitKind::HiddenToggle, settings_.show_hidden);
    quiet_tool(ui::FluentGlyph::Palette, L"外观", 54.0f, HitKind::ThemeDrawerToggle, show_theme_drawer_);

    // Subtle full-width hairline separating header chrome from workspace
    const float body_top = kTitleBarHeight + kToolbarHeight + 4.0f;
    const float body_bottom = H - kStatusBarHeight - 2.0f;
    dc->DrawLine(D2D1::Point2F(0.0f, body_top - 2.0f), D2D1::Point2F(W, body_top - 2.0f), br_border.Get(), 1.0f);

    // 4. Borderless Integrated Frosted Left Sidebar (Resizable + Lazy Expandable Subdirectory Tree!)
    const float max_side_w = std::max(180.0f, std::min(460.0f, W - 360.0f));
    const float side_w = std::clamp(settings_.sidebar_width, 180.0f, max_side_w);
    const ui::RectF side_r{0.0f, body_top - 1.0f, side_w, body_bottom + 1.0f};
    sidebar_rect_ = side_r;
    dc->FillRectangle(ToD2D(side_r), br_sidebar.Get());
    dc->DrawLine(D2D1::Point2F(side_w, body_top - 1.0f),
                 D2D1::Point2F(side_w, body_bottom + 1.0f), br_border.Get(), 1.0f);

    std::vector<core::KnownPlace> local_places;
    std::vector<core::DriveInfo> local_drives;
    {
        std::lock_guard<std::mutex> lock(data_mutex_);
        local_places = places_;
        local_drives = drives_;
    }

    sidebar_toggle_targets_.clear();
    sidebar_tree_rows_.clear();

    auto br_tree_guide = host_.CreateBrush({palette_.border.r, palette_.border.g, palette_.border.b,
                                            palette_.is_dark ? 0.50f : 0.62f});

    auto lookup_folder_preset = [&](const std::wstring& local_dir) -> std::wstring {
        if (local_dir.empty() || settings_.theme.folder_icons.empty()) return {};
        const std::wstring key = core::ToLowerFast(core::NormalizeDirectoryPath(local_dir));
        auto it = settings_.theme.folder_icons.find(key);
        return (it != settings_.theme.folder_icons.end()) ? it->second : std::wstring{};
    };

    auto resolve_remote_idx_by_name = [&](const std::wstring& rname) -> int {
        for (int k = 0; k < static_cast<int>(remotes_.size()); ++k) {
            if (_wcsicmp(remotes_[static_cast<size_t>(k)].name.c_str(), rname.c_str()) == 0) {
                return k;
            }
        }
        return -1;
    };

    auto draw_tree_chevron = [&](const ui::RectF& cr, bool expanded, bool loading, bool hov_chev, bool sel_row) {
        if (hov_chev) {
            dc->FillRoundedRectangle(ToRounded(cr, 4.5f), br_active.Get());
        }
        const float cx = (cr.left + cr.right) * 0.5f;
        const float cy = (cr.top + cr.bottom) * 0.5f;
        ID2D1Brush* cbr = (hov_chev || loading || sel_row) ? br_accent.Get() : br_muted.Get();
        if (loading) {
            dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 2.7f, 2.7f), br_accent.Get(), 1.35f);
        } else if (expanded) {
            dc->DrawLine(D2D1::Point2F(cx - 3.3f, cy - 1.3f), D2D1::Point2F(cx, cy + 2.1f), cbr, 1.45f);
            dc->DrawLine(D2D1::Point2F(cx, cy + 2.1f), D2D1::Point2F(cx + 3.3f, cy - 1.3f), cbr, 1.45f);
        } else {
            dc->DrawLine(D2D1::Point2F(cx - 1.3f, cy - 3.3f), D2D1::Point2F(cx + 2.1f, cy), cbr, 1.45f);
            dc->DrawLine(D2D1::Point2F(cx + 2.1f, cy), D2D1::Point2F(cx - 1.3f, cy + 3.3f), cbr, 1.45f);
        }
    };

    // Clip every scrollable Left Sidebar hit target strictly against `side_r` so partially scrolled
    // sidebar rows never leak hover/click interception into the Toolbar above or Status Bar below!
    auto push_side_hit = [&](const ui::RectF& r, HitKind k, int p = 0, int p2 = 0) -> bool {
        ui::RectF clipped{};
        if (!ui::ClipRectToViewport(r, side_r, clipped)) return false;
        const int idx = static_cast<int>(hits_.size());
        hits_.push_back({clipped, k, p, p2});
        return idx == hovered_hit_;
    };

    auto push_root_tree_toggle = [&](const ui::RectF& cr, const std::wstring& scope_id,
                                     const std::wstring& path, int remote_idx, bool sel_row) {
        const std::wstring nkey = core::SidebarTreeState::MakeNodeKey(scope_id, path, remote_idx >= 0);
        if (sidebar_tree_.IsKnownEmpty(nkey)) return;
        const int tidx = static_cast<int>(sidebar_toggle_targets_.size());
        sidebar_toggle_targets_.push_back({scope_id, nkey, path, remote_idx});
        const bool hov_c = push_side_hit(cr, HitKind::SidebarTreeToggle, tidx);
        draw_tree_chevron(cr, sidebar_tree_.IsExpanded(nkey), sidebar_tree_.IsLoading(nkey), hov_c, sel_row);
    };

    dc->PushAxisAlignedClip(ToD2D(side_r), D2D1_ANTIALIAS_MODE_ALIASED);
    auto in_side = [&](float top, float bottom) {
        return bottom >= side_r.top && top <= side_r.bottom;
    };

    float sy = side_r.top + 10.0f - sidebar_scroll_y_;
    const std::wstring cur_lower = core::ToLowerFast(active_pane.current_path);
    const std::wstring cur_exp_lower = (!active_is_remote && !active_pane.current_path.empty())
        ? core::ToLowerFast(core::ExpandLocalShortPath(active_pane.current_path))
        : std::wstring{};

    auto render_expanded_subtree = [&](const std::wstring& scope_id,
                                       const std::wstring& root_path,
                                       int remote_idx) {
        const size_t start_idx = sidebar_tree_rows_.size();
        sidebar_tree_.AppendFlattenedChildren(scope_id, root_path, remote_idx, sidebar_tree_rows_);
        if (sidebar_tree_rows_.size() == start_idx) return;

        bool active_ancestors[12]{};
        for (size_t ri = start_idx; ri < sidebar_tree_rows_.size(); ++ri) {
            const auto& row = sidebar_tree_rows_[ri];
            const int d_clamped = std::clamp(row.depth, 1, 10);
            const float indent = static_cast<float>(d_clamped) * 12.0f;
            const ui::RectF tr{6.0f, sy, side_w - 8.0f, sy + 25.0f};
            if (in_side(tr.top, tr.bottom)) {
                bool sel = false;
                if (row.remote_idx >= 0 && active_is_remote && active_pane.remote_idx == row.remote_idx) {
                    sel = (remote::NormalizeRemotePath(active_pane.remote_dir) ==
                           remote::NormalizeRemotePath(row.full_path));
                } else if (row.remote_idx < 0 && !active_is_remote && !cur_exp_lower.empty()) {
                    sel = (core::ToLowerFast(core::ExpandLocalShortPath(row.full_path)) == cur_exp_lower);
                }

                const bool hov_row = push_side_hit(tr, HitKind::SidebarTreeItem, static_cast<int>(ri));
                bool hov_chev = false;
                const ui::RectF chev_r{7.0f + indent, tr.top + 1.0f, 23.0f + indent, tr.bottom - 1.0f};
                if (!row.known_empty) {
                    const int tidx = static_cast<int>(sidebar_toggle_targets_.size());
                    sidebar_toggle_targets_.push_back({row.scope_id, row.node_key, row.full_path, row.remote_idx});
                    hov_chev = push_side_hit(chev_r, HitKind::SidebarTreeToggle, tidx);
                }

                if (sel) {
                    dc->FillRoundedRectangle(ToRounded(tr, 6.5f), br_accent_sub.Get());
                    dc->FillRoundedRectangle(
                        ToRounded({tr.left + 2.0f, tr.top + 5.5f, tr.left + 5.0f, tr.bottom - 5.5f}, 1.5f),
                        br_accent.Get());
                } else if (hov_row || hov_chev) {
                    dc->FillRoundedRectangle(ToRounded(tr, 6.5f), br_hover.Get());
                }

                // Crisp vertical & elbow hierarchy guide lines
                for (int lv = 1; lv < d_clamped; ++lv) {
                    if (!active_ancestors[lv]) continue;
                    const float gx = 15.0f + static_cast<float>(lv - 1) * 12.0f;
                    dc->DrawLine(D2D1::Point2F(gx, tr.top), D2D1::Point2F(gx, tr.bottom + 1.0f),
                                 br_tree_guide.Get(), 1.0f);
                }
                const float cur_gx = 15.0f + static_cast<float>(d_clamped - 1) * 12.0f;
                const float mid_y = tr.top + 12.5f;
                dc->DrawLine(D2D1::Point2F(cur_gx, tr.top),
                             D2D1::Point2F(cur_gx, row.is_last_sibling ? mid_y : (tr.bottom + 1.0f)),
                             br_tree_guide.Get(), 1.0f);
                dc->DrawLine(D2D1::Point2F(cur_gx, mid_y),
                             D2D1::Point2F(cur_gx + (row.known_empty ? 7.0f : 3.5f), mid_y),
                             br_tree_guide.Get(), 1.0f);

                if (!row.known_empty) {
                    draw_tree_chevron(chev_r, row.expanded, row.loading, hov_chev, sel);
                }

                const ui::RectF icon_r{24.0f + indent, tr.top + 4.5f, 39.0f + indent, tr.top + 19.5f};
                ui::DrawFileIcon(dc, icon_r, core::FileCategory::Folder, row.is_reparse, false,
                                 palette_.is_dark,
                                 (row.remote_idx < 0) ? lookup_folder_preset(row.full_path) : std::wstring{});

                draw_text(row.name, {43.0f + indent, tr.top, tr.right - 6.0f, tr.bottom},
                          sel ? fmt_body_bold_.Get() : fmt_small_.Get(),
                          row.is_hidden ? br_muted.Get() : br_text.Get());
            }
            active_ancestors[d_clamped] = !row.is_last_sibling;
            sy += 26.0f;
        }
    };

    for (int i = 0; i < static_cast<int>(local_places.size()); ++i) {
        const auto& pl = local_places[static_cast<size_t>(i)];
        if (i > 0 && core::IsSidebarPlaceHidden(settings_, pl.name)) continue;
        const bool expandable_place = (!pl.path.empty() && !core::IsRecycleBinPath(pl.path));
        const std::wstring q_scope = expandable_place ? (L"Q:" + core::ToLowerFast(pl.path)) : std::wstring{};
        const ui::RectF nr{6.0f, sy, side_w - 8.0f, sy + 30.0f};
        if (in_side(nr.top, nr.bottom)) {
            const bool sel = (!active_is_remote && core::ToLowerFast(pl.path) == cur_lower);
            const bool hov = push_side_hit(nr, HitKind::SidebarPlace, i);
            if (sel) {
                dc->FillRoundedRectangle(ToRounded(nr, 7.0f), br_accent_sub.Get());
                dc->FillRoundedRectangle(
                    ToRounded({nr.left + 2.0f, nr.top + 7.0f, nr.left + 5.0f, nr.bottom - 7.0f}, 1.5f),
                    br_accent.Get());
            } else if (hov) {
                dc->FillRoundedRectangle(ToRounded(nr, 7.0f), br_hover.Get());
            }
            if (expandable_place) {
                push_root_tree_toggle({7.0f, nr.top + 3.0f, 23.0f, nr.bottom - 3.0f}, q_scope, pl.path, -1, sel);
            }
            ui::DrawFluentGlyph(dc, {24.0f, nr.top + 7.5f, 39.0f, nr.top + 22.5f},
                                GlyphForPlace(pl.name), sel ? palette_.accent : palette_.text_secondary, 1.35f);
            draw_text(pl.name, {45.0f, nr.top, nr.right - 8.0f, nr.bottom},
                      sel ? fmt_body_bold_.Get() : fmt_body_.Get(), br_text.Get());
        }
        sy += 32.0f;
        if (expandable_place) {
            render_expanded_subtree(q_scope, pl.path, -1);
        }
    }

    // Pinned Favorites section (supports both local folders and remote storage locations!)
    const bool can_pin_cur = active_is_remote || (!active_pane.current_path.empty() && !active_pane.is_search_view && !active_pane.IsRecycleBin());
    if (!settings_.pinned_folders.empty() || can_pin_cur) {
        sy += 6.0f;
        if (in_side(sy - 4.0f, sy + 22.0f)) {
            dc->DrawLine(D2D1::Point2F(16.0f, sy - 3.0f), D2D1::Point2F(side_w - 16.0f, sy - 3.0f), br_border.Get(), 1.0f);
            draw_text(L"已固定收藏", {18.0f, sy + 2.0f, side_w - 52.0f, sy + 20.0f},
                      fmt_small_.Get(), br_muted.Get());
            if (can_pin_cur) {
                const ui::RectF pin_btn{side_w - 54.0f, sy + 1.0f, side_w - 12.0f, sy + 20.0f};
                if (push_side_hit(pin_btn, HitKind::SidebarPinAdd)) {
                    dc->FillRoundedRectangle(ToRounded(pin_btn, 5.0f), br_hover.Get());
                }
                draw_text(L"+ 固定", pin_btn, fmt_center_.Get(), br_accent.Get());
            }
        }
        sy += 23.0f;
        for (int i = 0; i < static_cast<int>(settings_.pinned_folders.size()); ++i) {
            const std::wstring& pf = settings_.pinned_folders[static_cast<size_t>(i)];
            std::wstring rname, rdir;
            const bool is_rpin = DecodeRemotePin(pf, rname, rdir);
            const int pin_ridx = is_rpin ? resolve_remote_idx_by_name(rname) : -1;
            const bool pin_expandable = (!is_rpin && !pf.empty()) || (is_rpin && pin_ridx >= 0);
            const std::wstring p_scope = (is_rpin ? L"PR:" : L"P:") + core::ToLowerFast(pf);
            const std::wstring p_path = is_rpin ? rdir : pf;

            const ui::RectF pr{6.0f, sy, side_w - 8.0f, sy + 27.0f};
            if (in_side(pr.top, pr.bottom)) {
                const ui::RectF rm_r{pr.right - 22.0f, pr.top + 4.0f, pr.right - 4.0f, pr.bottom - 4.0f};
                bool sel = false;
                if (is_rpin && active_is_remote && active_pane.remote_idx >= 0 &&
                    active_pane.remote_idx < static_cast<int>(remotes_.size())) {
                    sel = (_wcsicmp(remotes_[static_cast<size_t>(active_pane.remote_idx)].name.c_str(), rname.c_str()) == 0 &&
                           remote::NormalizeRemotePath(active_pane.remote_dir) == remote::NormalizeRemotePath(rdir));
                } else if (!is_rpin && !active_is_remote && !cur_exp_lower.empty()) {
                    sel = (core::ToLowerFast(core::ExpandLocalShortPath(pf)) == cur_exp_lower);
                }
                const bool hov = push_side_hit(pr, HitKind::SidebarPinnedItem, i);
                const bool hov_rm = push_side_hit(rm_r, HitKind::SidebarPinnedRemove, i);
                if (sel) dc->FillRoundedRectangle(ToRounded(pr, 7.0f), br_accent_sub.Get());
                else if (hov || hov_rm) dc->FillRoundedRectangle(ToRounded(pr, 7.0f), br_hover.Get());

                if (pin_expandable) {
                    push_root_tree_toggle({7.0f, pr.top + 2.0f, 23.0f, pr.bottom - 2.0f}, p_scope, p_path, pin_ridx, sel);
                }

                std::wstring disp;
                if (is_rpin) {
                    disp = (rdir == L"/") ? rname : (rname + L" · " + rdir);
                    ui::DrawFluentGlyph(dc, {24.0f, pr.top + 6.0f, 39.0f, pr.top + 21.0f},
                                        ui::FluentGlyph::Cloud, palette_.accent);
                } else {
                    const size_t sep = pf.find_last_of(L"\\/");
                    disp = (sep != std::wstring::npos && sep + 1 < pf.size()) ? pf.substr(sep + 1) : pf;
                    ui::DrawFileIcon(dc, {24.0f, pr.top + 5.5f, 40.0f, pr.top + 21.5f},
                                     core::FileCategory::Folder, false, false, palette_.is_dark,
                                     lookup_folder_preset(pf));
                }
                draw_text(disp, {44.0f, pr.top, pr.right - 24.0f, pr.bottom},
                          sel ? fmt_body_bold_.Get() : fmt_small_.Get(), br_text.Get());
                if (hov || hov_rm) {
                    draw_text(L"×", rm_r, fmt_center_.Get(), hov_rm ? br_danger.Get() : br_muted.Get());
                }
            }
            sy += 28.0f;
            if (pin_expandable) {
                render_expanded_subtree(p_scope, p_path, pin_ridx);
            }
        }
    }

    // Drives section
    sy += 8.0f;
    if (in_side(sy - 4.0f, sy + 22.0f)) {
        dc->DrawLine(D2D1::Point2F(16.0f, sy - 4.0f), D2D1::Point2F(side_w - 16.0f, sy - 4.0f), br_border.Get(), 1.0f);
        draw_text(L"此电脑与磁盘", {18.0f, sy + 2.0f, side_w - 12.0f, sy + 20.0f},
                  fmt_small_.Get(), br_muted.Get());
    }
    sy += 24.0f;
    constexpr uint64_t kMaxSaneDrive = 100ULL * 1024ULL * 1024ULL * 1024ULL * 1024ULL;
    for (int i = 0; i < static_cast<int>(local_drives.size()); ++i) {
        const auto& d = local_drives[static_cast<size_t>(i)];
        const std::wstring d_scope = L"D:" + core::ToLowerFast(d.root);
        const ui::RectF dr{6.0f, sy, side_w - 8.0f, sy + 33.0f};
        if (in_side(dr.top, dr.bottom)) {
            const bool sel = (!active_is_remote && core::ToLowerFast(d.root) == cur_lower);
            const bool hov = push_side_hit(dr, HitKind::SidebarDrive, i);
            if (sel) dc->FillRoundedRectangle(ToRounded(dr, 7.0f), br_accent_sub.Get());
            else if (hov) dc->FillRoundedRectangle(ToRounded(dr, 7.0f), br_hover.Get());

            push_root_tree_toggle({7.0f, dr.top + 3.0f, 23.0f, dr.bottom - 3.0f}, d_scope, d.root, -1, sel);

            ui::DrawFluentGlyph(dc, {24.0f, dr.top + 5.0f, 38.0f, dr.top + 19.0f},
                                ui::FluentGlyph::Drive, sel ? palette_.accent : palette_.text_secondary, 1.3f);
            draw_text(d.label + L" (" + d.root.substr(0, 2) + L")",
                      {44.0f, dr.top + 2.0f, dr.right - 8.0f, dr.top + 20.0f},
                      fmt_small_.Get(), br_text.Get());
            if (d.total_bytes > 0 && d.total_bytes < kMaxSaneDrive) {
                const float ratio = std::clamp(
                    static_cast<float>(d.total_bytes - d.free_bytes) / static_cast<float>(d.total_bytes),
                    0.02f, 1.0f);
                const ui::RectF bg{44.0f, dr.bottom - 7.0f, dr.right - 12.0f, dr.bottom - 4.0f};
                dc->FillRoundedRectangle(ToRounded(bg, 1.5f), br_active.Get());
                dc->FillRoundedRectangle(
                    ToRounded({bg.left, bg.top, bg.left + bg.Width() * ratio, bg.bottom}, 1.5f),
                    br_accent.Get());
            }
        }
        sy += 36.0f;
        render_expanded_subtree(d_scope, d.root, -1);
    }

    // Remote Storage section
    sy += 8.0f;
    if (in_side(sy - 4.0f, sy + 22.0f)) {
        dc->DrawLine(D2D1::Point2F(16.0f, sy - 4.0f), D2D1::Point2F(side_w - 16.0f, sy - 4.0f), br_border.Get(), 1.0f);
        draw_text(L"远端存储", {18.0f, sy + 2.0f, side_w - 12.0f, sy + 20.0f},
                  fmt_small_.Get(), br_muted.Get());
    }
    sy += 24.0f;

    const ui::RectF add_rem{6.0f, sy, side_w - 8.0f, sy + 28.0f};
    if (in_side(add_rem.top, add_rem.bottom)) {
        if (push_side_hit(add_rem, HitKind::SidebarRemoteAdd)) {
            dc->FillRoundedRectangle(ToRounded(add_rem, 7.0f), br_hover.Get());
        }
        ui::DrawFluentGlyph(dc, {24.0f, add_rem.top + 7.0f, 38.0f, add_rem.top + 21.0f},
                            ui::FluentGlyph::Remote, palette_.accent, 1.3f);
        draw_text(L"添加 SFTP / WebDAV / SMB", {44.0f, add_rem.top, add_rem.right - 6.0f, add_rem.bottom},
                  fmt_small_.Get(), br_accent.Get());
    }
    sy += 30.0f;

    for (int i = 0; i < static_cast<int>(remotes_.size()); ++i) {
        const auto& rprof = remotes_[static_cast<size_t>(i)];
        const std::wstring r_root = rprof.remote_root.empty() ? L"/" : remote::NormalizeRemotePath(rprof.remote_root);
        const std::wstring r_scope = L"R:" + core::ToLowerFast(rprof.name);
        const ui::RectF rr{6.0f, sy, side_w - 8.0f, sy + 26.0f};
        if (in_side(rr.top, rr.bottom)) {
            const ui::RectF rm_r{rr.right - 22.0f, rr.top + 3.0f, rr.right - 4.0f, rr.bottom - 3.0f};
            const bool sel = (active_is_remote && i == active_pane.remote_idx &&
                              remote::NormalizeRemotePath(active_pane.remote_dir) == r_root);
            const bool hov = push_side_hit(rr, HitKind::SidebarRemoteItem, i);
            const bool hov_rm = push_side_hit(rm_r, HitKind::SidebarRemoteRemove, i);
            if (sel) dc->FillRoundedRectangle(ToRounded(rr, 7.0f), br_accent_sub.Get());
            else if (hov || hov_rm) dc->FillRoundedRectangle(ToRounded(rr, 7.0f), br_hover.Get());

            push_root_tree_toggle({7.0f, rr.top + 2.0f, 23.0f, rr.bottom - 2.0f}, r_scope, r_root, i, sel);

            ui::DrawFluentGlyph(dc, {24.0f, rr.top + 6.0f, 38.0f, rr.top + 20.0f},
                                ui::FluentGlyph::Cloud, sel ? palette_.accent : palette_.text_secondary, 1.3f);
            // Connection status indicator dot (Connected / Syncing / OfflineCached / Error)
            auto st_it = remote_states_.find(i);
            if (st_it != remote_states_.end() && st_it->second != remote::RemoteConnState::Idle) {
                core::ColorRgba dot_col{0.25f, 0.78f, 0.45f, 1.0f}; // Connected green
                if (st_it->second == remote::RemoteConnState::Syncing) {
                    dot_col = palette_.accent;
                } else if (st_it->second == remote::RemoteConnState::OfflineCached) {
                    dot_col = {0.95f, 0.70f, 0.20f, 1.0f}; // Amber cached
                } else if (st_it->second == remote::RemoteConnState::Error ||
                           st_it->second == remote::RemoteConnState::NotFound) {
                    dot_col = {0.92f, 0.30f, 0.30f, 1.0f}; // Red error
                }
                auto br_dot = host_.CreateBrush(dot_col);
                dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(36.5f, rr.bottom - 6.0f), 3.0f, 3.0f),
                                br_dot.Get());
            }
            const std::wstring mdrv = remote::GetMountedRemoteDriveLetter(rprof.name);
            const float badge_space = (!mdrv.empty() && !hov && !hov_rm) ? 34.0f : 24.0f;
            draw_text(rprof.name,
                      {44.0f, rr.top, rr.right - badge_space, rr.bottom},
                      fmt_small_.Get(), br_text.Get());
            if (!mdrv.empty() && !hov && !hov_rm) {
                const ui::RectF mb{rr.right - 30.0f, rr.top + 4.0f, rr.right - 4.0f, rr.bottom - 4.0f};
                dc->FillRoundedRectangle(ToRounded(mb, 4.0f), br_accent_sub.Get());
                draw_text(mdrv, mb, fmt_center_.Get(), br_accent.Get());
            }
            if (hov || hov_rm) {
                draw_text(L"×", rm_r, fmt_center_.Get(), hov_rm ? br_danger.Get() : br_muted.Get());
            }
        }
        sy += 28.0f;
        render_expanded_subtree(r_scope, r_root, i);
    }

    // LAN File Sharing & Discovery section
    sy += 8.0f;
    if (in_side(sy - 4.0f, sy + 22.0f)) {
        dc->DrawLine(D2D1::Point2F(16.0f, sy - 4.0f), D2D1::Point2F(side_w - 16.0f, sy - 4.0f), br_border.Get(), 1.0f);
        draw_text(L"局域网共享与发现", {18.0f, sy + 2.0f, side_w - 12.0f, sy + 20.0f},
                  fmt_small_.Get(), br_muted.Get());
    }
    sy += 24.0f;

    const ui::RectF share_btn{6.0f, sy, side_w - 8.0f, sy + 26.0f};
    if (in_side(share_btn.top, share_btn.bottom)) {
        if (push_side_hit(share_btn, HitKind::SidebarShareManager)) {
            dc->FillRoundedRectangle(ToRounded(share_btn, 7.0f), br_hover.Get());
        }
        const bool srv_on = remote::IsShareServerRunning();
        auto br_sdot = host_.CreateBrush(srv_on ? core::ColorRgba{0.25f, 0.78f, 0.45f, 1.0f} : palette_.text_secondary);
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(30.0f, share_btn.top + 13.0f), 3.8f, 3.8f),
                        br_sdot.Get());
        draw_text(srv_on ? (L"共享中心 · :" + std::to_wstring(remote::ActiveShareServerPort())) : L"共享管理中心（未开启）",
                  {44.0f, share_btn.top, share_btn.right - 6.0f, share_btn.bottom},
                  fmt_small_.Get(), srv_on ? br_text.Get() : br_muted.Get());
    }
    sy += 28.0f;

    const ui::RectF scan_btn{6.0f, sy, side_w - 8.0f, sy + 26.0f};
    if (in_side(scan_btn.top, scan_btn.bottom)) {
        if (push_side_hit(scan_btn, HitKind::SidebarLanScan)) {
            dc->FillRoundedRectangle(ToRounded(scan_btn, 7.0f), br_hover.Get());
        }
        ui::DrawFluentGlyph(dc, {24.0f, scan_btn.top + 6.0f, 38.0f, scan_btn.top + 20.0f},
                            ui::FluentGlyph::Search, palette_.accent, 1.3f);
        draw_text(lan_scanning_ ? L"正在搜索局域网设备…" : L"搜索局域网 Blink 设备",
                  {44.0f, scan_btn.top, scan_btn.right - 6.0f, scan_btn.bottom},
                  fmt_small_.Get(), br_accent.Get());
    }
    sy += 28.0f;

    std::vector<remote::LanPeerInfo> local_peers;
    {
        std::lock_guard<std::mutex> lock(data_mutex_);
        local_peers = lan_peers_;
    }
    for (int i = 0; i < static_cast<int>(local_peers.size()); ++i) {
        const ui::RectF pr{6.0f, sy, side_w - 8.0f, sy + 26.0f};
        if (in_side(pr.top, pr.bottom)) {
            if (push_side_hit(pr, HitKind::SidebarLanPeer, i)) {
                dc->FillRoundedRectangle(ToRounded(pr, 7.0f), br_hover.Get());
            }
            ui::DrawFluentGlyph(dc, {24.0f, pr.top + 6.0f, 38.0f, pr.top + 20.0f},
                                ui::FluentGlyph::Remote, palette_.accent, 1.25f);
            const std::wstring lbl = local_peers[static_cast<size_t>(i)].device_name + L" (" +
                                     local_peers[static_cast<size_t>(i)].ip + L")";
            draw_text(lbl, {44.0f, pr.top, pr.right - 6.0f, pr.bottom}, fmt_small_.Get(), br_text.Get());
        }
        sy += 28.0f;
    }

    const float side_content_h = (sy + sidebar_scroll_y_) - side_r.top + 10.0f;
    sidebar_max_scroll_ = std::max(0.0f, side_content_h - side_r.Height());
    if (sidebar_scroll_y_ > sidebar_max_scroll_) sidebar_scroll_y_ = sidebar_max_scroll_;
    if (sidebar_max_scroll_ > 0.5f && side_content_h > 1.0f) {
        const float track_h = std::max(24.0f, side_r.Height() - 12.0f);
        const float thumb_h = std::max(24.0f, track_h * (side_r.Height() / side_content_h));
        const float thumb_y = side_r.top + 6.0f + (track_h - thumb_h) * (sidebar_scroll_y_ / sidebar_max_scroll_);
        dc->FillRoundedRectangle(
            ToRounded({side_r.right - 5.5f, thumb_y, side_r.right - 2.0f, thumb_y + thumb_h}, 1.75f),
            br_muted.Get());
    }
    dc->PopAxisAlignedClip();

    // Draggable sidebar width splitter (double-click resets to default 224 DIPs)
    const ui::RectF side_grip{side_w - 4.0f, body_top - 1.0f, side_w + 5.0f, body_bottom + 1.0f};
    const bool hov_side_grip = push_hit(side_grip, HitKind::SidebarResizeGrip);
    if (resizing_sidebar_ || hov_side_grip) {
        dc->DrawLine(D2D1::Point2F(side_w, body_top - 1.0f),
                     D2D1::Point2F(side_w, body_bottom + 1.0f),
                     br_accent.Get(), resizing_sidebar_ ? 2.2f : 1.6f);
    }

    // 5. Main Workspace: Single Pane / Dual Split Pane + Spring-Animated Preview Pane
    const float pane_left = side_w + 10.0f;
    const float preview_t = std::clamp(preview_anim_.value, 0.0f, 1.0f);
    const float preview_w = (W > 960.0f && preview_t > 0.01f) ? (290.0f * preview_t) : 0.0f;
    const float pane_right = W - 10.0f - (preview_w > 0.0f ? (preview_w + 8.0f) : 0.0f);
    auto render_pane_gliding = [&](int pidx, const ui::RectF& pb, bool focused) {
        const float dy = (1.0f - std::clamp(pane_enter_anim_[pidx].value, 0.0f, 1.0f)) * 10.0f;
        if (dy > 0.1f) {
            dc->PushAxisAlignedClip(ToD2D(pb), D2D1_ANTIALIAS_MODE_ALIASED);
            dc->SetTransform(D2D1::Matrix3x2F::Translation(0.0f, dy));
            RenderPane(dc, pidx, pb, focused);
            dc->SetTransform(D2D1::Matrix3x2F::Identity());
            dc->PopAxisAlignedClip();
        } else {
            RenderPane(dc, pidx, pb, focused);
        }
    };
    if (ws.split_mode) {
        const float mid = pane_left + (pane_right - pane_left - 8.0f) * 0.5f;
        render_pane_gliding(0, {pane_left, body_top + 6.0f, mid, body_bottom - 6.0f}, ws.active_pane == 0);
        render_pane_gliding(1, {mid + 8.0f, body_top + 6.0f, pane_right, body_bottom - 6.0f}, ws.active_pane == 1);
    } else {
        ui::InvalidateThumbnailViewportOwner(ThumbnailViewportOwnerId(1));
        render_pane_gliding(0, {pane_left, body_top + 6.0f, pane_right, body_bottom - 6.0f}, true);
    }
    if (preview_w > 4.0f) {
        const ui::RectF prev_clip{pane_right + 8.0f, body_top + 6.0f, W - 10.0f, body_bottom - 6.0f};
        const ui::RectF prev_full{pane_right + 8.0f, body_top + 6.0f, pane_right + 8.0f + 290.0f, body_bottom - 6.0f};
        dc->PushAxisAlignedClip(ToD2D(prev_clip), D2D1_ANTIALIAS_MODE_ALIASED);
        const size_t prev_hit_start = hits_.size();
        RenderPreviewPane(dc, prev_full);
        for (size_t hi = prev_hit_start; hi < hits_.size(); ++hi) {
            ui::RectF clipped{};
            if (ui::ClipRectToViewport(hits_[hi].rect, prev_clip, clipped)) {
                hits_[hi].rect = clipped;
            } else {
                hits_[hi].rect = {};
            }
        }
        dc->PopAxisAlignedClip();
    }

    // 6. Slide-Over Appearance Studio Drawer (Spring Slide-In / Slide-Out)
    const float drawer_t = std::clamp(drawer_anim_.value, 0.0f, 1.0f);
    if (show_theme_drawer_ || drawer_t > 0.01f) {
        const float dx = (1.0f - drawer_t) * 340.0f;
        if (dx > 0.1f) dc->SetTransform(D2D1::Matrix3x2F::Translation(dx, 0.0f));
        RenderThemeDrawer(dc, W, H);
        if (dx > 0.1f) dc->SetTransform(D2D1::Matrix3x2F::Identity());
    }

    if (edit_mode_ == EditOverlayMode::CommandPalette) {
        RenderCommandPalette(dc, W, H);
    }

    // 6b. Instant Win11-Replica Fluent Context Menu (Smooth Downward Open Glide)
    if (ctx_menu_.open) {
        const float dy = (1.0f - std::clamp(ctx_anim_.value, 0.0f, 1.0f)) * -8.0f;
        if (std::abs(dy) > 0.1f) dc->SetTransform(D2D1::Matrix3x2F::Translation(0.0f, dy));
        ctx_menu_.Render(dc, host_, palette_, fmt_body_.Get(), fmt_small_.Get(), fmt_center_.Get());
        if (std::abs(dy) > 0.1f) dc->SetTransform(D2D1::Matrix3x2F::Identity());
    }

    // 7. Clean Bottom Status Bar
    dc->DrawLine(D2D1::Point2F(0.0f, H - kStatusBarHeight - 2.0f),
                 D2D1::Point2F(W, H - kStatusBarHeight - 2.0f), br_border.Get(), 1.0f);
    const ui::RectF stat_r{12.0f, H - kStatusBarHeight - 1.0f, W - 12.0f, H - 2.0f};
    const size_t sel_cnt = active_pane.SelectedCount();
    wchar_t stat_left[256]{};
    if (active_pane.is_search_view && !active_is_remote) {
        std::swprintf(stat_left, std::size(stat_left), L"全盘秒搜命中 %u 项（展示 %zu 项 · %.2f ms）",
                      active_pane.total_search_matches, active_pane.visible_indices.size(), active_pane.last_load_ms);
    } else if (active_pane.IsRecycleBin()) {
        if (sel_cnt > 0) {
            const std::wstring sel_sz = core::FormatFileSize(active_pane.SelectedTotalBytes());
            std::swprintf(stat_left, std::size(stat_left), L"回收站 %zu 项（已选 %zu 项 · %ls）",
                          active_pane.visible_indices.size(), sel_cnt, sel_sz.c_str());
        } else {
            std::swprintf(stat_left, std::size(stat_left), L"回收站 · %zu 项 · %.1f ms",
                          active_pane.visible_indices.size(), active_pane.last_load_ms);
        }
    } else if (active_pane.current_path.empty()) {
        std::swprintf(stat_left, std::size(stat_left), L"主页 · %zu 个驱动器", local_drives.size());
    } else {
        size_t total_matched = active_pane.visible_indices.size();
        if (!active_pane.groups.empty()) {
            size_t sum_grp = 0;
            for (const auto& g : active_pane.groups) sum_grp += g.total_count;
            total_matched = sum_grp;
        }
        if (sel_cnt > 0) {
            const std::wstring sel_sz = core::FormatFileSize(active_pane.SelectedTotalBytes());
            std::swprintf(stat_left, std::size(stat_left), L"%zu 项（已选 %zu 项 · %ls）",
                          total_matched, sel_cnt, sel_sz.c_str());
        } else if (!active_pane.groups.empty() && active_pane.AnyGroupCollapsed()) {
            std::swprintf(stat_left, std::size(stat_left), L"共 %zu 项（展开 %zu 项 · 按%ls分组）",
                          total_matched, active_pane.visible_indices.size(),
                          core::GroupByModeLabel(active_pane.group_by));
        } else if (active_pane.group_by != core::GroupByMode::None) {
            std::swprintf(stat_left, std::size(stat_left), L"%zu 项 · 按%ls分组 · %.1f ms",
                          total_matched, core::GroupByModeLabel(active_pane.group_by), active_pane.last_load_ms);
        } else {
            std::swprintf(stat_left, std::size(stat_left), L"%zu 项 · %.1f ms",
                          total_matched, active_pane.last_load_ms);
        }
    }
    std::wstring left_status(stat_left);
    if (!status_toast_.empty()) left_status += L"   ·   " + status_toast_;
    draw_text(left_status, {stat_r.left, stat_r.top, stat_r.right - 360.0f, stat_r.bottom},
              fmt_small_.Get(), br_muted.Get());

    const ui::RectF idx_pill{stat_r.right - 340.0f, stat_r.top + 3.0f, stat_r.right - 180.0f, stat_r.bottom - 3.0f};
    if (push_hit(idx_pill, HitKind::IndexRebuildClick)) {
        dc->FillRoundedRectangle(ToRounded(idx_pill, 5.0f), br_hover.Get());
    }
    draw_text(index_status_text_, idx_pill, fmt_center_.Get(), br_accent.Get());

    wchar_t stat_right[160]{};
    std::swprintf(stat_right, std::size(stat_right), L"%.1f ms · %ls",
                  last_frame_ms_, core::BackdropModeLabel(settings_.theme.backdrop));
    draw_text(stat_right, {stat_r.right - 176.0f, stat_r.top, stat_r.right, stat_r.bottom},
              fmt_right_.Get(), br_muted.Get());

    // 6.5 Rubber-band Marquee Selection Box & OLE Drag-Drop Target Halo
    if (marquee_active_) {
        const float ml = std::min(marquee_start_x_, marquee_cur_x_);
        const float mr = std::max(marquee_start_x_, marquee_cur_x_);
        const float mt = std::min(marquee_start_y_, marquee_cur_y_);
        const float mb = std::max(marquee_start_y_, marquee_cur_y_);
        if (mr - ml >= 3.0f || mb - mt >= 3.0f) {
            const D2D1_ROUNDED_RECT mrr = D2D1::RoundedRect(D2D1::RectF(ml, mt, mr, mb), 4.0f, 4.0f);
            dc->FillRoundedRectangle(mrr, br_accent_sub.Get());
            dc->DrawRoundedRectangle(mrr, br_accent.Get(), 1.25f);
        }
    }
    if (drop_hover_active_ && drop_hover_rect_.Width() > 4.0f && drop_hover_rect_.Height() > 4.0f) {
        const D2D1_ROUNDED_RECT drr = ToRounded(drop_hover_rect_, 8.0f);
        dc->FillRoundedRectangle(drr, br_accent_sub.Get());
        dc->DrawRoundedRectangle(drr, br_accent.Get(), 2.0f);
        if (!drop_hover_label_.empty()) {
            const float pw = std::min(240.0f, std::max(120.0f, static_cast<float>(drop_hover_label_.size()) * 13.0f + 24.0f));
            const float px = std::clamp((drop_hover_rect_.left + drop_hover_rect_.right - pw) * 0.5f, 12.0f, W - pw - 12.0f);
            const float py = std::max(kTitleBarHeight + kToolbarHeight + 8.0f, drop_hover_rect_.top + 8.0f);
            const ui::RectF pill{px, py, px + pw, py + 26.0f};
            dc->FillRoundedRectangle(ToRounded(pill, 13.0f), br_accent.Get());
            draw_text(drop_hover_label_, pill, fmt_center_.Get(), br_white.Get());
        }
    }

    // 6.6 Non-blocking Background Transfer Progress Card (bottom-right above status bar)
    if (transfer_active_) {
        const float cw = 312.0f;
        const float ch = 64.0f;
        const ui::RectF card{W - cw - 16.0f, H - kStatusBarHeight - ch - 12.0f,
                             W - 16.0f, H - kStatusBarHeight - 12.0f};
        auto br_prog_bg = host_.CreateBrush(palette_.is_dark
            ? core::ColorRgba{0.12f, 0.13f, 0.17f, 0.94f}
            : core::ColorRgba{0.98f, 0.99f, 1.00f, 0.96f});
        dc->FillRoundedRectangle(ToRounded(card, 10.0f), br_prog_bg.Get());
        dc->DrawRoundedRectangle(ToRounded(card, 10.0f), br_border.Get(), 1.0f);

        // Cancel button (top-right inside transfer card)
        const ui::RectF cancel_r{card.right - 28.0f, card.top + 6.0f, card.right - 6.0f, card.top + 28.0f};
        const bool hov_cancel = push_hit(cancel_r, HitKind::TransferCancelBtn);
        if (hov_cancel) {
            dc->FillRoundedRectangle(ToRounded(cancel_r, 5.0f), br_hover.Get());
        }
        draw_text(L"×", cancel_r, fmt_center_.Get(), hov_cancel ? br_danger.Get() : br_muted.Get());

        draw_text(transfer_label_, {card.left + 12.0f, card.top + 7.0f, cancel_r.left - 4.0f, card.top + 25.0f},
                  fmt_small_.Get(), br_text.Get());

        const uint64_t done_b = transfer_done_bytes_.load();
        const uint64_t total_b = transfer_total_bytes_.load();
        const ui::RectF trk{card.left + 12.0f, card.bottom - 14.0f, card.right - 12.0f, card.bottom - 9.0f};
        dc->FillRoundedRectangle(ToRounded(trk, 2.5f), br_active.Get());

        if (total_b > 0) {
            const float ratio = std::clamp(static_cast<float>(done_b) / static_cast<float>(total_b), 0.0f, 1.0f);
            const int pct = static_cast<int>(ratio * 100.0f + 0.5f);
            LARGE_INTEGER now_qpc{};
            QueryPerformanceCounter(&now_qpc);
            const double sec = std::max(0.05, static_cast<double>(now_qpc.QuadPart - transfer_start_qpc_) /
                                              static_cast<double>(std::max<int64_t>(1, opts_.qpc_freq)));
            const double mb_s = (static_cast<double>(done_b) / (1024.0 * 1024.0)) / sec;
            wchar_t sub[128]{};
            std::swprintf(sub, std::size(sub), L"%d%% · %.1f MB/s · %ls / %ls",
                          pct, mb_s, core::FormatFileSize(done_b).c_str(), core::FormatFileSize(total_b).c_str());
            draw_text(sub, {card.left + 12.0f, card.top + 26.0f, card.right - 12.0f, card.top + 44.0f},
                      fmt_small_.Get(), br_muted.Get());
            dc->FillRoundedRectangle(
                ToRounded({trk.left, trk.top, trk.left + std::max(4.0f, trk.Width() * ratio), trk.bottom}, 2.5f),
                br_accent.Get());
        } else {
            draw_text(L"后台安全传输中…（可点击右上角 × 取消）",
                      {card.left + 12.0f, card.top + 26.0f, card.right - 12.0f, card.top + 44.0f},
                      fmt_small_.Get(), br_muted.Get());
            const float seg_w = trk.Width() * 0.34f;
            const float seg_x = trk.left + (trk.Width() - seg_w) * transfer_phase_;
            dc->FillRoundedRectangle(ToRounded({seg_x, trk.top, seg_x + seg_w, trk.bottom}, 2.5f), br_accent.Get());
        }
    }

    // Outer crystal double-rim frame for Win7 Aero Glass & Hollow Glass
    if (settings_.theme.backdrop == core::BackdropMode::AeroGlass ||
        settings_.theme.backdrop == core::BackdropMode::HollowGlass) {
        auto br_outer_dark = host_.CreateBrush({0.0f, 0.0f, 0.0f, palette_.is_dark ? 0.36f : 0.18f});
        auto br_inner_glow = host_.CreateBrush({1.0f, 1.0f, 1.0f, palette_.is_dark ? 0.42f : 0.72f});
        dc->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(0.5f, 0.5f, W - 0.5f, H - 0.5f), 8.0f, 8.0f), br_outer_dark.Get(), 1.0f);
        dc->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(1.5f, 1.5f, W - 1.5f, H - 1.5f), 7.0f, 7.0f), br_inner_glow.Get(), 1.0f);
    }

    host_.EndDraw(true);
    if (IsInlineItemEditMode(edit_mode_)) {
        SyncInlineEditHwndBounds();
    }

    LARGE_INTEGER frame_end{};
    QueryPerformanceCounter(&frame_end);
    last_frame_ms_ = core::ComputeElapsedMillisFromQpc(frame_start.QuadPart, frame_end.QuadPart, opts_.qpc_freq);
    RecordMetricsAndMaybeExit();
}

void BlinkWindow::RenderThemeDrawer(ID2D1DeviceContext* dc, float W, float H) {
    const float dw = 316.0f;
    const ui::RectF dr{W - dw - 12.0f, kTitleBarHeight + kToolbarHeight + 8.0f,
                       W - 12.0f, H - kStatusBarHeight - 10.0f};
    drawer_rect_ = dr;

    const float drawer_alpha = std::clamp(settings_.theme.surface_opacity * 0.85f, 0.42f, 0.78f);
    auto br_bg = host_.CreateBrush(palette_.is_dark
        ? core::ColorRgba{palette_.window_tint.r, palette_.window_tint.g, palette_.window_tint.b, drawer_alpha}
        : core::ColorRgba{palette_.window_tint.r, palette_.window_tint.g, palette_.window_tint.b, std::min(0.84f, drawer_alpha + 0.08f)});
    auto br_track = host_.CreateBrush(palette_.is_dark
        ? core::ColorRgba{0.06f, 0.07f, 0.09f, 0.72f}
        : core::ColorRgba{0.90f, 0.92f, 0.95f, 0.85f});
    auto br_border = host_.CreateBrush(palette_.border);
    auto br_rim = host_.CreateBrush(palette_.is_dark
        ? core::ColorRgba{1.0f, 1.0f, 1.0f, 0.16f}
        : core::ColorRgba{1.0f, 1.0f, 1.0f, 0.85f});
    auto br_card = host_.CreateBrush(palette_.card_active);
    auto br_hover = host_.CreateBrush(palette_.card_hover);
    auto br_accent = host_.CreateBrush(palette_.accent);
    auto br_text = host_.CreateBrush(palette_.text_primary);
    auto br_muted = host_.CreateBrush(palette_.text_secondary);
    auto br_white = host_.CreateBrush({1.0f, 1.0f, 1.0f, 1.0f});

    dc->FillRoundedRectangle(ToRounded(dr, 12.0f), br_bg.Get());
    dc->DrawRoundedRectangle(ToRounded(dr, 12.0f), br_border.Get(), 1.0f);
    dc->DrawLine(D2D1::Point2F(dr.left + 12.0f, dr.top + 0.5f),
                 D2D1::Point2F(dr.right - 12.0f, dr.top + 0.5f), br_rim.Get(), 1.0f);
    hits_.push_back({dr, HitKind::None, 0, 0});

    auto push_hit = [&](const ui::RectF& r, HitKind k, int p = 0) -> bool {
        const int idx = static_cast<int>(hits_.size());
        hits_.push_back({r, k, p, 0});
        return idx == hovered_hit_;
    };
    auto label = [&](const std::wstring& s, float x, float y, float w, IDWriteTextFormat* f, ID2D1Brush* b) {
        dc->DrawTextW(s.c_str(), static_cast<UINT32>(s.size()), f,
                      D2D1::RectF(x, y, x + w, y + 20.0f), b, D2D1_DRAW_TEXT_OPTIONS_CLIP);
    };

    const float x = dr.left + 16.0f;
    const float cw = dw - 36.0f;
    label(L"外观与个性化", x, dr.top + 14.0f, cw, fmt_title_.Get(), br_text.Get());

    const ui::RectF clip_rc{dr.left + 1.0f, dr.top + 46.0f, dr.right - 1.0f, dr.bottom - 8.0f};
    const float start_y = clip_rc.top - std::clamp(drawer_scroll_y_, 0.0f, std::max(0.0f, drawer_max_scroll_));
    float y = start_y;

    const ui::RectF drawer_hit_vp{clip_rc.left, clip_rc.top, clip_rc.right - 10.0f, clip_rc.bottom};
    auto push_hit_clipped = [&](const ui::RectF& r, HitKind k, int p = 0) -> bool {
        ui::RectF cr{};
        if (!ui::ClipRectToViewport(r, drawer_hit_vp, cr)) return false;
        const int idx = static_cast<int>(hits_.size());
        hits_.push_back({cr, k, p, 0});
        return idx == hovered_hit_;
    };
    (void)push_hit;
    dc->PushAxisAlignedClip(ToD2D(clip_rc), D2D1_ANTIALIAS_MODE_ALIASED);

    // Connected Segmented Control helper (gemini-frontend-design: no clusters of separate bordered buttons!)
    auto draw_segmented = [&](const wchar_t* const* titles, int count, int active_idx, HitKind kind) {
        const ui::RectF track{x, y, x + cw, y + 30.0f};
        dc->FillRoundedRectangle(ToRounded(track, 8.0f), br_track.Get());
        const float seg_w = (cw - 6.0f) / static_cast<float>(count);
        for (int i = 0; i < count; ++i) {
            const ui::RectF sr{x + 3.0f + i * seg_w, y + 3.0f, x + 3.0f + (i + 1) * seg_w, y + 27.0f};
            const bool sel = (i == active_idx);
            const bool hov = push_hit_clipped(sr, kind, i);
            if (sel) {
                dc->FillRoundedRectangle(ToRounded(sr, 6.0f), br_accent.Get());
            } else if (hov) {
                dc->FillRoundedRectangle(ToRounded(sr, 6.0f), br_hover.Get());
            }
            dc->DrawTextW(titles[i], static_cast<UINT32>(wcslen(titles[i])),
                          fmt_center_.Get(), ToD2D(sr), sel ? br_white.Get() : br_text.Get());
        }
        y += 38.0f;
    };

    // 1. Backdrop Material (2x3 connected glass studio selector including Win7 Aero & 镂空玻璃)
    label(L"窗口材质", x, y, cw, fmt_small_.Get(), br_muted.Get());
    y += 20.0f;
    {
        auto draw_mat_row = [&](const wchar_t* const* titles, const int* vals, int count) {
            const ui::RectF track{x, y, x + cw, y + 30.0f};
            dc->FillRoundedRectangle(ToRounded(track, 8.0f), br_track.Get());
            const float seg_w = (cw - 6.0f) / static_cast<float>(count);
            for (int i = 0; i < count; ++i) {
                const ui::RectF sr{x + 3.0f + i * seg_w, y + 3.0f, x + 3.0f + (i + 1) * seg_w, y + 27.0f};
                const bool sel = (static_cast<int>(settings_.theme.backdrop) == vals[i]);
                const bool hov = push_hit_clipped(sr, HitKind::DrawerBackdrop, vals[i]);
                if (sel) dc->FillRoundedRectangle(ToRounded(sr, 6.0f), br_accent.Get());
                else if (hov) dc->FillRoundedRectangle(ToRounded(sr, 6.0f), br_hover.Get());
                dc->DrawTextW(titles[i], static_cast<UINT32>(wcslen(titles[i])),
                              fmt_center_.Get(), ToD2D(sr), sel ? br_white.Get() : br_text.Get());
            }
            y += 34.0f;
        };
        static const wchar_t* kRow1[] = {L"Mica", L"Mica Alt", L"Acrylic"};
        static constexpr int kVal1[] = {0, 1, 2};
        static const wchar_t* kRow2[] = {L"Win7 Aero", L"镂空玻璃", L"纯色"};
        static constexpr int kVal2[] = {4, 5, 3};
        draw_mat_row(kRow1, kVal1, 3);
        draw_mat_row(kRow2, kVal2, 3);
        y += 4.0f;
    }

    // Sliders directly below backdrop
    auto draw_slider = [&](const wchar_t* title, float norm_val, int pct_display,
                           HitKind kind, ui::RectF& out_track) {
        wchar_t val_buf[16]{};
        std::swprintf(val_buf, std::size(val_buf), L"%d%%", pct_display);
        label(title, x, y, cw - 52.0f, fmt_small_.Get(), br_muted.Get());
        dc->DrawTextW(val_buf, static_cast<UINT32>(wcslen(val_buf)), fmt_right_.Get(),
                      D2D1::RectF(x + cw - 52.0f, y, x + cw, y + 20.0f), br_text.Get());
        y += 20.0f;

        out_track = {x + 2.0f, y - 5.0f, x + cw - 2.0f, y + 15.0f};
        push_hit_clipped(out_track, kind);
        const ui::RectF bar{out_track.left, y + 3.0f, out_track.right, y + 7.0f};
        dc->FillRoundedRectangle(ToRounded(bar, 2.0f), br_track.Get());
        const float fill_x = bar.left + bar.Width() * std::clamp(norm_val, 0.0f, 1.0f);
        dc->FillRoundedRectangle(ToRounded({bar.left, bar.top, fill_x, bar.bottom}, 2.0f), br_accent.Get());
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(fill_x, y + 5.0f), 7.5f, 7.5f), br_accent.Get());
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(fill_x, y + 5.0f), 3.6f, 3.6f), br_white.Get());
        y += 22.0f;
    };

    const bool is_solid = (settings_.theme.backdrop == core::BackdropMode::Solid);
    if (!is_solid) {
        const float glass_clamped = std::clamp(settings_.theme.glass_intensity, 0.10f, 1.0f);
        const float glass_t = std::clamp((glass_clamped - 0.10f) / 0.90f, 0.0f, 1.0f);
        draw_slider(L"毛玻璃强度", glass_t, static_cast<int>(glass_clamped * 100.0f + 0.5f),
                    HitKind::DrawerGlassSlider, glass_slider_rect_);
    } else {
        glass_slider_rect_ = {};
    }
    const float op_t = std::clamp((settings_.theme.surface_opacity - 0.10f) / 0.90f, 0.0f, 1.0f);
    draw_slider(is_solid ? L"不透明强度（低值呈透明玻璃）" : L"不透明强度",
                op_t, static_cast<int>(settings_.theme.surface_opacity * 100.0f + 0.5f),
                HitKind::DrawerOpacitySlider, opacity_slider_rect_);

    dc->DrawLine(D2D1::Point2F(x, y + 2.0f), D2D1::Point2F(x + cw, y + 2.0f), br_border.Get(), 1.0f);
    y += 12.0f;

    // 2. Color Mode (Connected 3-way segmented track)
    label(L"色彩模式", x, y, cw, fmt_small_.Get(), br_muted.Get());
    y += 20.0f;
    static const wchar_t* kModes[] = {L"跟随系统", L"深色", L"浅色"};
    draw_segmented(kModes, 3, static_cast<int>(settings_.theme.color_mode), HitKind::DrawerColorMode);

    // 3. Accent Swatches with crisp active selection ring
    label(L"主题强调色", x, y, cw, fmt_small_.Get(), br_muted.Get());
    y += 22.0f;
    for (int s = 0; s < static_cast<int>(std::size(kAccentSwatches)); ++s) {
        const ui::RectF r{x + s * 36.0f, y, x + s * 36.0f + 26.0f, y + 26.0f};
        push_hit_clipped(r, HitKind::DrawerAccent, s);
        const D2D1_POINT_2F c = D2D1::Point2F(r.left + 13.0f, r.top + 13.0f);
        if (SameColor(settings_.theme.accent, kAccentSwatches[s])) {
            dc->DrawEllipse(D2D1::Ellipse(c, 12.5f, 12.5f), br_text.Get(), 1.6f);
        }
        auto br_sw = host_.CreateBrush(kAccentSwatches[s]);
        dc->FillEllipse(D2D1::Ellipse(c, 9.5f, 9.5f), br_sw.Get());
    }
    y += 38.0f;

    // 4. Animation Preset (Connected 3-way segmented track)
    label(L"动效档位", x, y, cw, fmt_small_.Get(), br_muted.Get());
    y += 20.0f;
    static const wchar_t* kAnims[] = {L"无动效", L"轻快", L"丝滑弹簧"};
    draw_segmented(kAnims, 3, static_cast<int>(settings_.theme.animation), HitKind::DrawerAnim);

    dc->DrawLine(D2D1::Point2F(x, y + 2.0f), D2D1::Point2F(x + cw, y + 2.0f), br_border.Get(), 1.0f);
    y += 12.0f;

    // 5. Custom Background Wallpaper (Static Image / GIF / Video) + Video Settings + Sliders
    label(L"自定义背景壁纸（支持图片 / GIF / 视频）", x, y, cw, fmt_small_.Get(), br_muted.Get());
    y += 22.0f;
    const ui::RectF pick_r{x, y, x + cw * 0.62f, y + 26.0f};
    const ui::RectF clr_r{x + cw * 0.62f + 8.0f, y, x + cw, y + 26.0f};
    dc->FillRoundedRectangle(ToRounded(pick_r, 6.0f), push_hit_clipped(pick_r, HitKind::DrawerWallpaperPick) ? br_hover.Get() : br_card.Get());
    dc->FillRoundedRectangle(ToRounded(clr_r, 6.0f), push_hit_clipped(clr_r, HitKind::DrawerWallpaperClear) ? br_hover.Get() : br_card.Get());
    dc->DrawTextW(L"选择图片/视频", 7, fmt_center_.Get(), ToD2D(pick_r), br_text.Get());
    dc->DrawTextW(L"清除壁纸", 4, fmt_center_.Get(), ToD2D(clr_r), br_text.Get());
    y += 34.0f;

    const bool is_video_wp = ui::IsVideoWallpaperPath(settings_.theme.background_image_path);
    auto br_accent_sub_wp = host_.CreateBrush(palette_.accent_subtle);
    if (is_video_wp) {
        const ui::RectF vs_btn{x, y, x + cw, y + 26.0f};
        const bool vs_hov = push_hit_clipped(vs_btn, HitKind::DrawerVideoSettingsToggle);
        dc->FillRoundedRectangle(ToRounded(vs_btn, 6.0f),
            show_video_settings_ ? br_accent_sub_wp.Get() : (vs_hov ? br_hover.Get() : br_card.Get()));
        dc->DrawRoundedRectangle(ToRounded(vs_btn, 6.0f), br_border.Get(), 0.8f);
        const wchar_t* vs_lbl = show_video_settings_ ? L"视频设置 ▴" : L"视频设置 ▾";
        dc->DrawTextW(vs_lbl, static_cast<UINT32>(wcslen(vs_lbl)), fmt_center_.Get(), ToD2D(vs_btn),
                      show_video_settings_ ? br_accent.Get() : br_text.Get());
        y += 32.0f;

        if (show_video_settings_) {
            const float card_top = y;
            const float pad = 8.0f;
            const float ix = x + pad;
            const float icw = cw - pad * 2.0f;
            const float card_h = 224.0f;
            const ui::RectF card_r{x, card_top, x + cw, card_top + card_h};
            dc->FillRoundedRectangle(ToRounded(card_r, 8.0f), br_card.Get());
            dc->DrawRoundedRectangle(ToRounded(card_r, 8.0f), br_border.Get(), 0.9f);
            float cy = card_top + 8.0f;

            // (a) Audio toggle (default OFF)
            const ui::RectF aud_r{ix, cy, ix + icw, cy + 26.0f};
            const bool aud_hov = push_hit_clipped(aud_r, HitKind::DrawerVideoAudioToggle);
            dc->FillRoundedRectangle(ToRounded(aud_r, 6.0f),
                settings_.wallpaper_video_audio ? br_accent_sub_wp.Get() : (aud_hov ? br_hover.Get() : br_track.Get()));
            dc->DrawTextW(L"播放视频声音", 6, fmt_small_.Get(),
                          D2D1::RectF(aud_r.left + 8.0f, aud_r.top + 3.0f, aud_r.right - 34.0f, aud_r.bottom), br_text.Get());
            const wchar_t* aud_st = settings_.wallpaper_video_audio ? L"开" : L"关";
            dc->DrawTextW(aud_st, 1, fmt_center_.Get(),
                          D2D1::RectF(aud_r.right - 30.0f, aud_r.top, aud_r.right - 4.0f, aud_r.bottom),
                          settings_.wallpaper_video_audio ? br_accent.Get() : br_muted.Get());
            cy += 32.0f;

            // (b) Pause policy (4 explicit options)
            label(L"失焦 / 后台播放策略", ix, cy, icw, fmt_small_.Get(), br_muted.Get());
            cy += 19.0f;
            static const wchar_t* kPauseOpts[4] = {
                L"不播放",
                L"继续播放",
                L"其他窗口全屏或最大化停止播放",
                L"焦点失去停止播放"
            };
            const int cur_pm = static_cast<int>(settings_.wallpaper_pause_mode);
            for (int pi = 0; pi < 4; ++pi) {
                const ui::RectF pr{ix, cy, ix + icw, cy + 24.0f};
                const bool sel = (cur_pm == pi);
                const bool hov = push_hit_clipped(pr, HitKind::DrawerVideoPauseMode, pi);
                if (sel) dc->FillRoundedRectangle(ToRounded(pr, 5.0f), br_accent.Get());
                else if (hov) dc->FillRoundedRectangle(ToRounded(pr, 5.0f), br_hover.Get());
                else dc->FillRoundedRectangle(ToRounded(pr, 5.0f), br_track.Get());
                dc->DrawTextW(kPauseOpts[pi], static_cast<UINT32>(wcslen(kPauseOpts[pi])),
                              fmt_small_.Get(),
                              D2D1::RectF(pr.left + 8.0f, pr.top + 2.0f, pr.right - 6.0f, pr.bottom),
                              sel ? br_white.Get() : br_text.Get());
                cy += 27.0f;
            }
            cy += 4.0f;

            // (c) Background render FPS slider (10..native_fps):
            //     At max (native_fps) -> DComp zero-redraw hardware direct-out!
            //     Below native_fps    -> Hardware Frame-Server exact N FPS sampling (still 0 UI redraws!)
            const int max_fps = std::clamp(animated_wallpaper_.NativeFps(), 10, 120);
            const int cur_fps = std::clamp(settings_.wallpaper_fps, 10, max_fps);
            wchar_t fps_buf[36]{};
            if (cur_fps >= max_fps) {
                std::swprintf(fps_buf, std::size(fps_buf), L"硬件直出 (%d)", max_fps);
            } else {
                std::swprintf(fps_buf, std::size(fps_buf), L"抽帧 %d / %d", cur_fps, max_fps);
            }
            label(L"背景帧数（满帧直出）", ix, cy, icw - 92.0f, fmt_small_.Get(), br_muted.Get());
            dc->DrawTextW(fps_buf, static_cast<UINT32>(wcslen(fps_buf)), fmt_right_.Get(),
                          D2D1::RectF(ix + icw - 92.0f, cy, ix + icw, cy + 20.0f), br_text.Get());
            cy += 20.0f;

            wp_fps_slider_rect_ = {ix + 2.0f, cy - 5.0f, ix + icw - 2.0f, cy + 15.0f};
            push_hit_clipped(wp_fps_slider_rect_, HitKind::DrawerWallpaperFpsSlider);
            const ui::RectF fbar{wp_fps_slider_rect_.left, cy + 3.0f, wp_fps_slider_rect_.right, cy + 7.0f};
            dc->FillRoundedRectangle(ToRounded(fbar, 2.0f), br_track.Get());
            const float fps_t = (max_fps > 10)
                ? std::clamp(static_cast<float>(cur_fps - 10) / static_cast<float>(max_fps - 10), 0.0f, 1.0f)
                : 1.0f;
            const float ffill_x = fbar.left + fbar.Width() * fps_t;
            dc->FillRoundedRectangle(ToRounded({fbar.left, fbar.top, ffill_x, fbar.bottom}, 2.0f), br_accent.Get());
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(ffill_x, cy + 5.0f), 7.5f, 7.5f), br_accent.Get());
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(ffill_x, cy + 5.0f), 3.6f, 3.6f), br_white.Get());

            y = card_top + card_h + 10.0f;
        } else {
            wp_fps_slider_rect_ = {};
        }
    } else {
        wp_fps_slider_rect_ = {};
    }

    if (wallpaper_bmp_ || animated_wallpaper_.IsRunning() || host_.HasVideoLayer()) {
        const float cl = std::clamp(settings_.wallpaper_clarity, 0.0f, 1.0f);
        draw_slider(L"壁纸清晰度（100% 原图无模糊）", cl, static_cast<int>(cl * 100.0f + 0.5f),
                    HitKind::DrawerWallpaperClaritySlider, wp_clarity_slider_rect_);
        const float wop = std::clamp(settings_.wallpaper_opacity, 0.10f, 1.0f);
        const float wop_t = std::clamp((wop - 0.10f) / 0.90f, 0.0f, 1.0f);
        draw_slider(L"壁纸不透明度", wop_t, static_cast<int>(wop * 100.0f + 0.5f),
                    HitKind::DrawerWallpaperOpacitySlider, wp_opacity_slider_rect_);
    } else {
        wp_clarity_slider_rect_ = {};
        wp_opacity_slider_rect_ = {};
    }

    // 6. Custom Folder Color
    label(L"自定义选中文件夹颜色", x, y, cw, fmt_small_.Get(), br_muted.Get());
    y += 22.0f;
    for (int f = 0; f < static_cast<int>(std::size(kFolderColorKeys)); ++f) {
        const ui::RectF r{x + f * 40.0f, y, x + f * 40.0f + 26.0f, y + 26.0f};
        push_hit_clipped(r, HitKind::DrawerFolderColor, f);
        ui::DrawFileIcon(dc, r, core::FileCategory::Folder, false, false, palette_.is_dark, kFolderColorKeys[f]);
    }
    y += 36.0f;

    // 6.5 Global Folder / File Icons & Win11 Two-Layer Sandwich Preview
    dc->DrawLine(D2D1::Point2F(x, y), D2D1::Point2F(x + cw, y), br_border.Get(), 1.0f);
    y += 10.0f;
    label(L"全局文件夹与文件图标", x, y, cw, fmt_small_.Get(), br_muted.Get());
    y += 22.0f;

    auto br_accent_sub = host_.CreateBrush(palette_.accent_subtle);
    auto draw_drawer_toggle = [&](const wchar_t* caption, bool on, HitKind hk) {
        const ui::RectF tr{x, y, x + cw, y + 26.0f};
        const bool th = push_hit_clipped(tr, hk);
        dc->FillRoundedRectangle(ToRounded(tr, 6.0f), on ? br_accent_sub.Get() : (th ? br_hover.Get() : br_card.Get()));
        dc->DrawTextW(caption, static_cast<UINT32>(wcslen(caption)), fmt_small_.Get(),
                      D2D1::RectF(tr.left + 8.0f, tr.top, tr.right - 34.0f, tr.bottom), br_text.Get());
        const wchar_t* state_txt = on ? L"开" : L"关";
        dc->DrawTextW(state_txt, 1, fmt_center_.Get(),
                      D2D1::RectF(tr.right - 30.0f, tr.top, tr.right - 4.0f, tr.bottom),
                      on ? br_accent.Get() : br_muted.Get());
        y += 32.0f;
    };

    draw_drawer_toggle(L"Win11 双层文件夹缩略图预览", settings_.theme.folder_content_preview, HitKind::DrawerFolderPreviewToggle);
    draw_drawer_toggle(L"覆盖已自定义图标的文件夹/文件", settings_.theme.global_icon_override_custom, HitKind::DrawerGlobalIconOverrideToggle);

    auto draw_icon_pair = [&](const wchar_t* pick_lbl, const wchar_t* clr_lbl, bool has_val, HitKind pick_hk, HitKind clr_hk) {
        const ui::RectF pr{x, y, x + cw * 0.68f, y + 24.0f};
        const ui::RectF cr{x + cw * 0.68f + 6.0f, y, x + cw, y + 24.0f};
        dc->FillRoundedRectangle(ToRounded(pr, 6.0f), push_hit_clipped(pr, pick_hk) ? br_hover.Get() : (has_val ? br_accent_sub.Get() : br_card.Get()));
        dc->FillRoundedRectangle(ToRounded(cr, 6.0f), push_hit_clipped(cr, clr_hk) ? br_hover.Get() : br_card.Get());
        dc->DrawTextW(pick_lbl, static_cast<UINT32>(wcslen(pick_lbl)), fmt_center_.Get(), ToD2D(pr), br_text.Get());
        dc->DrawTextW(clr_lbl, static_cast<UINT32>(wcslen(clr_lbl)), fmt_center_.Get(), ToD2D(cr), br_muted.Get());
        y += 30.0f;
    };

    draw_icon_pair(settings_.theme.global_folder_icon.empty() ? L"全局文件夹图标（背板）" : L"✓ 已设文件夹图标",
                   L"重置", !settings_.theme.global_folder_icon.empty(),
                   HitKind::DrawerGlobalFolderIconPick, HitKind::DrawerGlobalFolderIconClear);
    draw_icon_pair(settings_.theme.global_folder_front_icon.empty() ? L"双层前盖遮罩（可选）" : L"✓ 已设自定义前盖",
                   L"默认", !settings_.theme.global_folder_front_icon.empty(),
                   HitKind::DrawerGlobalFolderFrontPick, HitKind::DrawerGlobalFolderFrontClear);
    draw_icon_pair(settings_.theme.global_file_icon.empty() ? L"全局文件图标（可选）" : L"✓ 已设全局文件图标",
                   L"重置", !settings_.theme.global_file_icon.empty(),
                   HitKind::DrawerGlobalFileIconPick, HitKind::DrawerGlobalFileIconClear);
    draw_icon_pair(settings_.theme.locate_badge_image.empty() ? L"定位提示角标图（右上角）" : L"✓ 已设自定义定位角标",
                   L"默认", !settings_.theme.locate_badge_image.empty(),
                   HitKind::DrawerLocateBadgePick, HitKind::DrawerLocateBadgeClear);
    y += 4.0f;

    // 7. Zero-Admin HKCU Default File Manager Toggle
    dc->DrawLine(D2D1::Point2F(x, y), D2D1::Point2F(x + cw, y), br_border.Get(), 1.0f);
    y += 10.0f;
    const ui::RectF fm_r{x, y, x + cw, y + 28.0f};
    const bool hov = push_hit_clipped(fm_r, HitKind::DrawerDefaultFmToggle);
    dc->FillRoundedRectangle(ToRounded(fm_r, 6.0f),
                             is_default_fm_ ? br_accent.Get() : (hov ? br_hover.Get() : br_card.Get()));
    const std::wstring fm_txt = is_default_fm_
        ? L"已接管默认文件管理器（点此还原）"
        : L"设为默认文件管理器（免安装）";
    dc->DrawTextW(fm_txt.c_str(), static_cast<UINT32>(fm_txt.size()),
                  fmt_center_.Get(), ToD2D(fm_r),
                  is_default_fm_ ? br_white.Get() : br_text.Get());
    y += 34.0f;

    dc->PopAxisAlignedClip();

    // Update scroll metrics & draw slim Fluent scrollbar when drawer content overflows
    const float content_h = y - start_y;
    const float view_h = std::max(1.0f, clip_rc.Height());
    drawer_max_scroll_ = std::max(0.0f, content_h - view_h);
    drawer_scroll_y_ = std::clamp(drawer_scroll_y_, 0.0f, drawer_max_scroll_);

    if (drawer_max_scroll_ > 0.5f) {
        const ui::RectF track{dr.right - 9.0f, clip_rc.top + 2.0f, dr.right - 4.0f, clip_rc.bottom - 2.0f};
        const float ratio = std::clamp(view_h / content_h, 0.12f, 1.0f);
        const float thumb_h = std::max(24.0f, track.Height() * ratio);
        const float thumb_y = track.top + (track.Height() - thumb_h) * (drawer_scroll_y_ / drawer_max_scroll_);
        drawer_scroll_track_ = {track.left - 4.0f, track.top, track.right + 2.0f, track.bottom};
        drawer_scroll_thumb_ = {track.left, thumb_y, track.right, thumb_y + thumb_h};

        dc->FillRoundedRectangle(ToRounded(track, 2.5f), br_track.Get());
        auto br_thumb = host_.CreateBrush(dragging_drawer_scroll_
            ? palette_.accent
            : (palette_.is_dark ? core::ColorRgba{1.0f, 1.0f, 1.0f, 0.34f}
                                : core::ColorRgba{0.0f, 0.0f, 0.0f, 0.28f}));
        dc->FillRoundedRectangle(ToRounded(drawer_scroll_thumb_, 2.5f), br_thumb.Get());
    } else {
        drawer_scroll_track_ = {};
        drawer_scroll_thumb_ = {};
    }
}

void BlinkWindow::RenderCommandPalette(ID2D1DeviceContext* dc, float W, float H) {
    struct PaletteCmd { const wchar_t* title; const wchar_t* hint; const wchar_t* keys; };
    static const PaletteCmd kCmds[] = {
        {L"切换视图：照片墙（原比例瀑布流）", L"Photo Wall", L"photowall 照片墙 瀑布流"},
        {L"切换视图：网格 / 缩略图",           L"Grid",       L"grid 网格 缩略图"},
        {L"切换视图：详细信息",                L"Details",    L"details 详细 列表"},
        {L"切换视图：紧凑列表",                L"Compact",    L"compact 紧凑"},
        {L"开关左右分屏",                      L"F3",         L"split 分屏 双栏"},
        {L"开关双栏目录差异对比",              L"Compare",    L"compare diff 对比 差异"},
        {L"在当前目录打开 Windows Terminal",   L"wt",         L"wt terminal 终端"},
        {L"在当前目录打开命令提示符",          L"cmd",        L"cmd 命令行 终端"},
        {L"在当前目录打开 PowerShell",         L"powershell", L"powershell pwsh 终端"},
        {L"打开外观与毛玻璃抽屉",              L"Theme",      L"theme 外观 玻璃 aero 镂空"},
        {L"打开 Blink 设置中心",               L"Settings",   L"settings 设置 快捷键"},
        {L"打开 Blink 共享中心",               L"Share",      L"share 共享 局域网 webdav"},
        {L"打开远端存储与本地挂载",            L"Remote",     L"remote sftp nas 挂载"},
        {L"新建文件夹",                        L"Ctrl+Shift+N", L"new folder 新建文件夹"},
        {L"开关显示隐藏文件",                  L"Hidden",     L"hidden 隐藏文件"},
        {L"重建全盘秒搜索引 (BLK6)",           L"Index",      L"index 索引 重建"},
        {L"检查软件更新",                      L"Update",     L"update 更新"},
        {L"分组依据：不分组",                  L"Group Off",  L"group none 不分组 取消分组"},
        {L"分组依据：按修改日期",              L"Group Date", L"group date 分组 日期 今天 昨天"},
        {L"分组依据：按文件类型",              L"Group Type", L"group type 分组 类型"},
        {L"分组依据：按文件大小",              L"Group Size", L"group size 分组 大小 体积"},
        {L"分组依据：按名称首字母（支持拼音）",L"Group A-Z",  L"group initial pinyin 分组 首字母 拼音"},
        {L"开关计算并显示文件夹大小",          L"Folder Size",L"folder size 文件夹大小 目录体积 占比"},
        {L"将剪贴板截图粘贴为 PNG 文件",       L"Ctrl+V",     L"paste image png 截图 粘贴图片"},
        {L"将剪贴板文本粘贴为 TXT 文件",       L"Ctrl+Shift+V",L"paste text txt 剪贴板文本 落盘"},
        {L"排序方式：按名称（自然版本号/拼音）",L"Sort Name",  L"sort name 排序 名称 版本 拼音"},
        {L"排序方式：按修改时间",              L"Sort Time",  L"sort time date 排序 修改时间 日期"},
        {L"排序方式：按文件大小",              L"Sort Size",  L"sort size 排序 大小 体积"},
        {L"排序方式：按文件类型",              L"Sort Type",  L"sort type ext 排序 类型 扩展名"},
        {L"视图与排序：套用到当前及子文件夹",  L"Subtree",    L"view scope subtree 子文件夹 视图作用域"},
        {L"视图与排序：设为全局默认",          L"Global",     L"view scope global 全局默认 视图作用域"},
    };

    wchar_t qbuf[256]{};
    if (edit_hwnd_) GetWindowTextW(edit_hwnd_, qbuf, static_cast<int>(std::size(qbuf)));
    const std::wstring qlow = core::ToLowerFast(qbuf);

    std::vector<int> matched;
    for (int i = 0; i < static_cast<int>(std::size(kCmds)); ++i) {
        if (qlow.empty() ||
            core::ToLowerFast(kCmds[i].title).find(qlow) != std::wstring::npos ||
            core::ToLowerFast(kCmds[i].keys).find(qlow) != std::wstring::npos) {
            matched.push_back(i);
        }
    }
    if (!matched.empty()) {
        cmd_palette_sel_ = std::clamp(cmd_palette_sel_, 0, static_cast<int>(matched.size()) - 1);
    } else {
        cmd_palette_sel_ = 0;
    }

    const float pw = std::min(560.0f, W - 40.0f);
    const int vis = std::min<int>(static_cast<int>(matched.size()), 9);
    const float ph = 54.0f + std::max(1, vis) * 36.0f + 12.0f;
    const ui::RectF pr{(W - pw) * 0.5f, 72.0f, (W + pw) * 0.5f, 72.0f + ph};

    auto br_dim = host_.CreateBrush({0.0f, 0.0f, 0.0f, 0.28f});
    dc->FillRectangle(D2D1::RectF(0.0f, 0.0f, W, H), br_dim.Get());

    auto br_bg = host_.CreateBrush(palette_.is_dark
        ? core::ColorRgba{0.10f, 0.11f, 0.14f, 0.94f}
        : core::ColorRgba{0.97f, 0.98f, 1.00f, 0.96f});
    auto br_border = host_.CreateBrush(palette_.border);
    auto br_text = host_.CreateBrush(palette_.text_primary);
    auto br_muted = host_.CreateBrush(palette_.text_secondary);
    auto br_sel = host_.CreateBrush(palette_.accent_subtle);
    auto br_acc = host_.CreateBrush(palette_.accent);

    dc->FillRoundedRectangle(ToRounded(pr, 12.0f), br_bg.Get());
    dc->DrawRoundedRectangle(ToRounded(pr, 12.0f), br_border.Get(), 1.2f);

    const ui::RectF box_r{pr.left + 12.0f, pr.top + 10.0f, pr.right - 12.0f, pr.top + 44.0f};
    dc->DrawRoundedRectangle(ToRounded(box_r, 8.0f), br_acc.Get(), 1.2f);
    if (qlow.empty()) {
        dc->DrawTextW(L"输入命令或关键词（照片墙 / 对比 / wt / 外观…）", 23,
                      fmt_body_.Get(), D2D1::RectF(box_r.left + 10.0f, box_r.top, box_r.right - 10.0f, box_r.bottom),
                      br_muted.Get());
    }
    RenderActiveEditOverlay(dc, box_r);

    float ry = pr.top + 54.0f;
    for (int i = 0; i < vis; ++i) {
        const auto& c = kCmds[matched[static_cast<size_t>(i)]];
        const ui::RectF rr{pr.left + 10.0f, ry, pr.right - 10.0f, ry + 34.0f};
        const int hidx = static_cast<int>(hits_.size());
        hits_.push_back({rr, HitKind::CommandPaletteItem, i, 0});
        if (i == cmd_palette_sel_ || hidx == hovered_hit_) {
            dc->FillRoundedRectangle(ToRounded(rr, 7.0f), br_sel.Get());
        }
        dc->DrawTextW(c.title, static_cast<UINT32>(wcslen(c.title)), fmt_body_.Get(),
                      D2D1::RectF(rr.left + 12.0f, rr.top, rr.right - 96.0f, rr.bottom), br_text.Get());
        dc->DrawTextW(c.hint, static_cast<UINT32>(wcslen(c.hint)), fmt_small_.Get(),
                      D2D1::RectF(rr.right - 92.0f, rr.top, rr.right - 10.0f, rr.bottom), br_muted.Get());
        ry += 36.0f;
    }
}

void BlinkWindow::RenderInlineItemEditBox(ID2D1DeviceContext* dc, const ui::RectF& edit_rc) {
    if (!dc || edit_rc.Width() <= 4.0f || edit_rc.Height() <= 4.0f) return;
    auto br_shadow = host_.CreateBrush({0.0f, 0.0f, 0.0f, palette_.is_dark ? 0.36f : 0.14f});
    auto br_bg = host_.CreateBrush(palette_.is_dark
        ? core::ColorRgba{0.08f, 0.09f, 0.12f, 0.97f}
        : core::ColorRgba{1.00f, 1.00f, 1.00f, 0.98f});
    auto br_accent = host_.CreateBrush(palette_.accent);
    dc->FillRoundedRectangle(ToRounded({edit_rc.left, edit_rc.top + 1.0f, edit_rc.right, edit_rc.bottom + 1.4f}, 5.5f),
                             br_shadow.Get());
    dc->FillRoundedRectangle(ToRounded(edit_rc, 5.0f), br_bg.Get());
    dc->DrawRoundedRectangle(ToRounded(edit_rc, 5.0f), br_accent.Get(), 1.5f);
    RenderActiveEditOverlay(dc, edit_rc);
}

void BlinkWindow::RenderActiveEditOverlay(ID2D1DeviceContext* dc, const ui::RectF& box_rect) {
    if (!dc || !edit_hwnd_ || !host_.DWrite()) return;

    wchar_t buf[1024]{};
    const int len = GetWindowTextW(edit_hwnd_, buf, static_cast<int>(std::size(buf)));
    const std::wstring text(buf, static_cast<size_t>(std::max(0, len)));

    DWORD sel_start = 0, sel_end = 0;
    SendMessageW(edit_hwnd_, EM_GETSEL, reinterpret_cast<WPARAM>(&sel_start),
                 reinterpret_cast<LPARAM>(&sel_end));

    const float hpad = (box_rect.Width() < 130.0f) ? 5.5f : 7.5f;
    const float vpad = (box_rect.Height() < 28.0f) ? 1.0f : 2.5f;
    const ui::RectF inner{box_rect.left + hpad, box_rect.top + vpad,
                          box_rect.right - hpad, box_rect.bottom - vpad};
    const float inner_w = std::max(10.0f, inner.Width());
    const float inner_h = std::max(10.0f, inner.Height());

    auto br_text = host_.CreateBrush(palette_.text_primary);
    auto br_accent = host_.CreateBrush(palette_.accent);
    auto br_sel = host_.CreateBrush(palette_.accent_subtle);

    dc->PushAxisAlignedClip(ToD2D(inner), D2D1_ANTIALIAS_MODE_ALIASED);

    ui::ComPtr<IDWriteTextLayout> layout;
    if (SUCCEEDED(host_.DWrite()->CreateTextLayout(
            text.c_str(), static_cast<UINT32>(text.size()),
            fmt_body_.Get(), 4096.0f, inner_h, &layout))) {
        FLOAT caret_x = 0.0f, caret_y = 0.0f;
        DWRITE_HIT_TEST_METRICS cm{};
        layout->HitTestTextPosition(sel_end, FALSE, &caret_x, &caret_y, &cm);

        const float scroll_x = (caret_x > inner_w - 6.0f) ? (caret_x - (inner_w - 6.0f)) : 0.0f;
        const float origin_x = inner.left - scroll_x;

        if (sel_end > sel_start) {
            FLOAT sx0 = 0.0f, sy0 = 0.0f, sx1 = 0.0f, sy1 = 0.0f;
            DWRITE_HIT_TEST_METRICS m0{}, m1{};
            layout->HitTestTextPosition(sel_start, FALSE, &sx0, &sy0, &m0);
            layout->HitTestTextPosition(sel_end, FALSE, &sx1, &sy1, &m1);
            dc->FillRoundedRectangle(
                D2D1::RoundedRect(
                    D2D1::RectF(origin_x + sx0, inner.top + 2.0f, origin_x + sx1, inner.bottom - 2.0f),
                    3.0f, 3.0f),
                br_sel.Get());
        }

        dc->DrawTextLayout(D2D1::Point2F(origin_x, inner.top), layout.Get(), br_text.Get(),
                           D2D1_DRAW_TEXT_OPTIONS_CLIP);

        const float cx = origin_x + caret_x;
        dc->FillRectangle(D2D1::RectF(cx, inner.top + 3.0f, cx + 1.8f, inner.bottom - 3.0f),
                          br_accent.Get());
    }

    dc->PopAxisAlignedClip();
}

} // namespace blink::app

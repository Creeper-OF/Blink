#include "BlinkWindow.h"

#include "Blink/UI/IconPainter.h"

#include <algorithm>
#include <cstdio>

namespace blink::app {

namespace {

constexpr core::ColorRgba kAccentSwatches[] = {
    {0.29f, 0.62f, 1.00f, 1.0f},
    {0.56f, 0.44f, 0.98f, 1.0f},
    {0.16f, 0.76f, 0.62f, 1.0f},
    {0.96f, 0.56f, 0.24f, 1.0f},
    {0.93f, 0.36f, 0.54f, 1.0f},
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

const wchar_t* ViewModeShortLabel(core::ViewMode m) {
    switch (m) {
        case core::ViewMode::Details: return L"☰ 详细";
        case core::ViewMode::Grid:    return L"⊞ 网格";
        case core::ViewMode::Compact: return L"≡ 紧凑";
    }
    return L"详细";
}

} // namespace

void BlinkWindow::InitTextFormats() {
    const wchar_t* font = L"Segoe UI Variable Text";
    fmt_title_ = host_.CreateTextFormat(font, 16.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    fmt_body_ = host_.CreateTextFormat(font, 12.8f, DWRITE_FONT_WEIGHT_NORMAL);
    fmt_body_bold_ = host_.CreateTextFormat(font, 12.8f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    fmt_small_ = host_.CreateTextFormat(font, 11.2f, DWRITE_FONT_WEIGHT_NORMAL);
    fmt_right_ = host_.CreateTextFormat(
        font, 12.2f, DWRITE_FONT_WEIGHT_NORMAL,
        DWRITE_TEXT_ALIGNMENT_TRAILING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    fmt_center_ = host_.CreateTextFormat(
        font, 12.2f, DWRITE_FONT_WEIGHT_NORMAL,
        DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
}

void BlinkWindow::Render() {
    LARGE_INTEGER frame_start{};
    QueryPerformanceCounter(&frame_start);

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

    // 1. Backdrop tint + optional custom wallpaper cover
    dc->Clear(D2D1::ColorF(0, 0.0f));
    dc->FillRectangle(D2D1::RectF(0, 0, W, H), br_tint.Get());
    if (wallpaper_bmp_) {
        ui::DrawWallpaperCover(dc, wallpaper_bmp_.Get(), W, H,
                               settings_.wallpaper_opacity,
                               settings_.theme.glass_intensity * 18.0f);
    }

    // 2. Top Titlebar (Integrated Tabs + Win11 Caption Buttons)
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

    // Crisp native Win11 1px vector caption icons
    {
        const float cy_c = kTitleBarHeight * 0.5f;
        const float mx = (r_min.left + r_min.right) * 0.5f;
        dc->DrawLine(D2D1::Point2F(mx - 5.0f, cy_c), D2D1::Point2F(mx + 5.0f, cy_c), br_text.Get(), 1.1f);

        const float xx = (r_max.left + r_max.right) * 0.5f;
        if (IsZoomed(hwnd_)) {
            dc->DrawRectangle(D2D1::RectF(xx - 4.5f, cy_c - 2.5f, xx + 2.5f, cy_c + 4.5f), br_text.Get(), 1.1f);
            dc->DrawLine(D2D1::Point2F(xx - 2.5f, cy_c - 4.5f), D2D1::Point2F(xx + 4.5f, cy_c - 4.5f), br_text.Get(), 1.1f);
            dc->DrawLine(D2D1::Point2F(xx + 4.5f, cy_c - 4.5f), D2D1::Point2F(xx + 4.5f, cy_c + 2.5f), br_text.Get(), 1.1f);
        } else {
            dc->DrawRectangle(D2D1::RectF(xx - 4.5f, cy_c - 4.5f, xx + 4.5f, cy_c + 4.5f), br_text.Get(), 1.1f);
        }

        const float cx = (r_close.left + r_close.right) * 0.5f;
        ID2D1Brush* close_br = hov_close ? br_white.Get() : br_text.Get();
        dc->DrawLine(D2D1::Point2F(cx - 4.5f, cy_c - 4.5f), D2D1::Point2F(cx + 4.5f, cy_c + 4.5f), close_br, 1.2f);
        dc->DrawLine(D2D1::Point2F(cx + 4.5f, cy_c - 4.5f), D2D1::Point2F(cx - 4.5f, cy_c + 4.5f), close_br, 1.2f);
    }

    // Brand mark
    dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(20.0f, kTitleBarHeight * 0.5f), 6.5f, 6.5f),
                    br_accent.Get());
    draw_text(L"Blink", {34.0f, 0.0f, 84.0f, kTitleBarHeight}, fmt_body_bold_.Get(), br_text.Get());

    // Tabs strip
    float tx = 86.0f;
    const float tabs_avail = std::max(120.0f, r_min.left - tx - 42.0f);
    const float tab_w = std::clamp(tabs_avail / static_cast<float>(std::max<size_t>(1, tabs_.size())),
                                   108.0f, 184.0f);
    for (int i = 0; i < static_cast<int>(tabs_.size()); ++i) {
        const ui::RectF tr{tx, 5.0f, tx + tab_w - 5.0f, kTitleBarHeight - 3.0f};
        const bool active = (i == active_tab_);
        const bool hov = push_hit(tr, HitKind::TabSelect, i);
        if (active) {
            dc->FillRoundedRectangle(ToRounded(tr, 7.0f), br_active.Get());
            dc->DrawRoundedRectangle(ToRounded(tr, 7.0f), br_border.Get(), 1.0f);
            if (!tab_ind_initialized_) {
                tab_ind_x_.Snap(tr.left + 12.0f);
                tab_ind_w_.Snap(tr.Width() - 24.0f);
                tab_ind_initialized_ = true;
            } else {
                tab_ind_x_.target = tr.left + 12.0f;
                tab_ind_w_.target = tr.Width() - 24.0f;
            }
        } else if (hov) {
            dc->FillRoundedRectangle(ToRounded(tr, 7.0f), br_hover.Get());
        }

        const std::wstring title = tabs_[static_cast<size_t>(i)].Active().DisplayTitle();
        draw_text(title, {tr.left + 10.0f, tr.top, tr.right - 24.0f, tr.bottom},
                  active ? fmt_body_bold_.Get() : fmt_body_.Get(),
                  active ? br_text.Get() : br_muted.Get());

        if (tabs_.size() > 1) {
            const ui::RectF cr{tr.right - 22.0f, tr.top + 5.0f, tr.right - 4.0f, tr.bottom - 5.0f};
            if (push_hit(cr, HitKind::TabClose, i)) {
                dc->FillRoundedRectangle(ToRounded(cr, 4.0f), br_hover.Get());
            }
            draw_text(L"×", cr, fmt_center_.Get(), br_muted.Get());
        }
        tx += tab_w;
    }

    if (tab_ind_initialized_) {
        dc->FillRoundedRectangle(
            ToRounded({tab_ind_x_.value, kTitleBarHeight - 5.5f,
                       tab_ind_x_.value + tab_ind_w_.value, kTitleBarHeight - 3.0f}, 1.5f),
            br_accent.Get());
    }

    const ui::RectF add_r{tx + 2.0f, 7.0f, tx + 30.0f, kTitleBarHeight - 5.0f};
    if (push_hit(add_r, HitKind::TabAdd)) {
        dc->FillRoundedRectangle(ToRounded(add_r, 6.0f), br_hover.Get());
    }
    draw_text(L"+", add_r, fmt_center_.Get(), br_text.Get());

    // 3. Sleek Command & Breadcrumb Toolbar (Win11 + Pulse hybrid)
    const float tb_y = kTitleBarHeight + 2.0f;
    const auto& ws = tabs_[static_cast<size_t>(active_tab_)];
    const auto& active_pane = ws.Active();

    float bx = 12.0f;
    auto nav_btn = [&](const wchar_t* glyph, HitKind kind, bool enabled) {
        const ui::RectF r{bx, tb_y + 4.0f, bx + 30.0f, tb_y + 34.0f};
        const bool hov = enabled && push_hit(r, kind);
        if (hov) dc->FillRoundedRectangle(ToRounded(r, 6.0f), br_hover.Get());
        draw_text(glyph, r, fmt_center_.Get(), enabled ? br_text.Get() : br_muted.Get());
        bx += 32.0f;
    };
    nav_btn(L"←", HitKind::NavBack, active_pane.CanGoBack());
    nav_btn(L"→", HitKind::NavForward, active_pane.CanGoForward());
    nav_btn(L"↑", HitKind::NavUp, active_pane.CanGoUp());
    nav_btn(L"↻", HitKind::NavRefresh, true);
    bx += 6.0f;

    // Right-aligned compact action buttons (exact width = 368px + 12px right margin so nothing EVER clips!)
    const float right_tools_w = 376.0f;
    const float filter_w = std::clamp((W - bx - right_tools_w) * 0.30f, 152.0f, 232.0f);
    const float addr_right = std::max(bx + 100.0f, W - right_tools_w - filter_w - 16.0f);

    // Interactive Breadcrumb Address Bar (doubles as inline RenameBox on F2!)
    addr_bar_rect_ = {bx, tb_y + 4.0f, addr_right, tb_y + 34.0f};
    const bool addr_editing = (edit_mode_ == EditOverlayMode::AddressBar || edit_mode_ == EditOverlayMode::RenameBox);
    dc->FillRoundedRectangle(ToRounded(addr_bar_rect_, 7.0f), br_card.Get());
    dc->DrawRoundedRectangle(ToRounded(addr_bar_rect_, 7.0f),
                             addr_editing ? br_accent.Get() : br_border.Get(),
                             addr_editing ? 1.5f : 1.0f);
    push_hit(addr_bar_rect_, HitKind::AddressEdit);

    active_crumbs_ = active_pane.BuildBreadcrumbs();
    if (addr_editing) {
        RenderActiveEditOverlay(dc, addr_bar_rect_);
    } else {
        float cx_crumb = addr_bar_rect_.left + 8.0f;
        for (int i = 0; i < static_cast<int>(active_crumbs_.size()); ++i) {
            const auto& c = active_crumbs_[static_cast<size_t>(i)];
            const float est_w = std::clamp(static_cast<float>(c.label.size()) * 9.5f + 16.0f, 36.0f, 140.0f);
            if (cx_crumb + est_w > addr_bar_rect_.right - 22.0f) break;
            const ui::RectF cr{cx_crumb, addr_bar_rect_.top + 3.0f, cx_crumb + est_w, addr_bar_rect_.bottom - 3.0f};
            if (push_hit(cr, HitKind::CrumbClick, i)) {
                dc->FillRoundedRectangle(ToRounded(cr, 5.0f), br_hover.Get());
            }
            draw_text(c.label, cr, fmt_center_.Get(),
                      (i + 1 == static_cast<int>(active_crumbs_.size())) ? br_text.Get() : br_muted.Get());
            cx_crumb += est_w;
            if (i + 1 < static_cast<int>(active_crumbs_.size()) && cx_crumb + 12.0f < addr_bar_rect_.right - 16.0f) {
                draw_text(L"›", {cx_crumb, cr.top, cx_crumb + 12.0f, cr.bottom}, fmt_center_.Get(), br_muted.Get());
                cx_crumb += 12.0f;
            }
        }
    }

    // Instant Filter / Global Search Box (Ctrl+F / Ctrl+K)
    filter_box_rect_ = {addr_right + 8.0f, tb_y + 4.0f, addr_right + 8.0f + filter_w, tb_y + 34.0f};
    dc->FillRoundedRectangle(ToRounded(filter_box_rect_, 7.0f), br_card.Get());
    dc->DrawRoundedRectangle(ToRounded(filter_box_rect_, 7.0f),
                             (edit_mode_ == EditOverlayMode::FilterBox || !active_pane.filter_text.empty())
                                 ? br_accent.Get() : br_border.Get(),
                             edit_mode_ == EditOverlayMode::FilterBox ? 1.5f : 1.0f);
    push_hit(filter_box_rect_, HitKind::FilterEdit);

    if (edit_mode_ == EditOverlayMode::FilterBox) {
        RenderActiveEditOverlay(dc, filter_box_rect_);
    } else {
        const std::wstring ftxt = active_pane.filter_text.empty()
            ? (global_search_mode_ ? L"⚡ 全盘秒搜/拼音 (Ctrl+K)" : L"⌕ 筛选当前目录 (Ctrl+F)")
            : ((global_search_mode_ ? L"⚡ " : L"⌕ ") + active_pane.filter_text);
        draw_text(ftxt, {filter_box_rect_.left + 10.0f, filter_box_rect_.top,
                         filter_box_rect_.right - 24.0f, filter_box_rect_.bottom},
                  fmt_small_.Get(),
                  active_pane.filter_text.empty() ? br_muted.Get() : br_text.Get());
        if (!active_pane.filter_text.empty()) {
            const ui::RectF clr{filter_box_rect_.right - 22.0f, filter_box_rect_.top + 4.0f,
                                filter_box_rect_.right - 4.0f, filter_box_rect_.bottom - 4.0f};
            if (push_hit(clr, HitKind::FilterClear)) {
                dc->FillRoundedRectangle(ToRounded(clr, 4.0f), br_hover.Get());
            }
            draw_text(L"×", clr, fmt_center_.Get(), br_muted.Get());
        }
    }

    // Right Action Buttons (total 362px, anchored strictly inside W - 10)
    float rx = filter_box_rect_.right + 8.0f;
    auto pill_btn = [&](const wchar_t* label, float w, HitKind k, bool active) {
        const ui::RectF r{rx, tb_y + 4.0f, rx + w, tb_y + 34.0f};
        const bool hov = push_hit(r, k);
        dc->FillRoundedRectangle(ToRounded(r, 7.0f),
                                 active ? br_accent_sub.Get() : (hov ? br_hover.Get() : br_card.Get()));
        dc->DrawRoundedRectangle(ToRounded(r, 7.0f),
                                 active ? br_accent.Get() : br_border.Get(), 1.0f);
        draw_text(label, r, fmt_center_.Get(), br_text.Get());
        rx += w + 5.0f;
    };
    pill_btn(global_search_mode_ ? L"⚡全盘" : L"⚡搜盘", 54.0f, HitKind::GlobalSearchToggle, global_search_mode_);
    pill_btn(ViewModeShortLabel(active_pane.view_mode), 64.0f, HitKind::ViewModeToggle, false);
    pill_btn(L"◫ 分屏", 54.0f, HitKind::SplitToggle, ws.split_mode);
    pill_btn(L"◧ 预览", 54.0f, HitKind::PreviewToggle, show_preview_pane_);
    pill_btn(L"◉ 隐藏", 54.0f, HitKind::HiddenToggle, settings_.show_hidden);
    pill_btn(L"✦ 外观", 56.0f, HitKind::ThemeDrawerToggle, show_theme_drawer_);

    // 4. Left Frosted Navigation Sidebar
    const float body_top = kTitleBarHeight + kToolbarHeight + 2.0f;
    const float body_bottom = H - kStatusBarHeight - 6.0f;
    const ui::RectF side_r{10.0f, body_top, kSidebarWidth, body_bottom};
    dc->FillRoundedRectangle(ToRounded(side_r, 10.0f), br_sidebar.Get());
    dc->DrawRoundedRectangle(ToRounded(side_r, 10.0f), br_border.Get(), 1.0f);

    std::vector<core::KnownPlace> local_places;
    std::vector<core::DriveInfo> local_drives;
    {
        std::lock_guard<std::mutex> lock(data_mutex_);
        local_places = places_;
        local_drives = drives_;
    }

    float sy = side_r.top + 10.0f;
    const std::wstring cur_lower = core::ToLowerFast(active_pane.current_path);
    for (int i = 0; i < static_cast<int>(local_places.size()); ++i) {
        if (sy + 30.0f > side_r.bottom - 10.0f) break;
        const auto& pl = local_places[static_cast<size_t>(i)];
        const ui::RectF nr{side_r.left + 8.0f, sy, side_r.right - 8.0f, sy + 30.0f};
        const bool sel = (core::ToLowerFast(pl.path) == cur_lower);
        const bool hov = push_hit(nr, HitKind::SidebarPlace, i);
        if (sel) {
            dc->FillRoundedRectangle(ToRounded(nr, 6.0f), br_accent_sub.Get());
            dc->FillRoundedRectangle(
                ToRounded({nr.left + 2.0f, nr.top + 7.0f, nr.left + 5.0f, nr.bottom - 7.0f}, 1.5f),
                br_accent.Get());
        } else if (hov) {
            dc->FillRoundedRectangle(ToRounded(nr, 6.0f), br_hover.Get());
        }
        draw_text(pl.icon_glyph + L"  " + pl.name, {nr.left + 12.0f, nr.top, nr.right - 8.0f, nr.bottom},
                  sel ? fmt_body_bold_.Get() : fmt_body_.Get(), br_text.Get());
        sy += 32.0f;
    }

    // Drives section in sidebar
    sy += 8.0f;
    if (sy + 20.0f < side_r.bottom) {
        draw_text(L"此电脑与磁盘", {side_r.left + 14.0f, sy, side_r.right - 10.0f, sy + 18.0f},
                  fmt_small_.Get(), br_muted.Get());
        sy += 22.0f;
    }
    for (int i = 0; i < static_cast<int>(local_drives.size()); ++i) {
        if (sy + 34.0f > side_r.bottom - 6.0f) break;
        const auto& d = local_drives[static_cast<size_t>(i)];
        const ui::RectF dr{side_r.left + 8.0f, sy, side_r.right - 8.0f, sy + 32.0f};
        const bool sel = (core::ToLowerFast(d.root) == cur_lower);
        const bool hov = push_hit(dr, HitKind::SidebarDrive, i);
        if (sel) dc->FillRoundedRectangle(ToRounded(dr, 6.0f), br_accent_sub.Get());
        else if (hov) dc->FillRoundedRectangle(ToRounded(dr, 6.0f), br_hover.Get());

        draw_text(L"▤  " + d.label + L" (" + d.root.substr(0, 2) + L")",
                  {dr.left + 12.0f, dr.top + 2.0f, dr.right - 8.0f, dr.top + 20.0f},
                  fmt_small_.Get(), br_text.Get());
        if (d.total_bytes > 0) {
            const float ratio = std::clamp(
                static_cast<float>(d.total_bytes - d.free_bytes) / static_cast<float>(d.total_bytes),
                0.02f, 1.0f);
            const ui::RectF bg{dr.left + 14.0f, dr.bottom - 7.0f, dr.right - 12.0f, dr.bottom - 4.0f};
            dc->FillRoundedRectangle(ToRounded(bg, 1.5f), br_active.Get());
            dc->FillRoundedRectangle(
                ToRounded({bg.left, bg.top, bg.left + bg.Width() * ratio, bg.bottom}, 1.5f),
                br_accent.Get());
        }
        sy += 35.0f;
    }

    // Remote Storage section in sidebar (WebDAV / SFTP + Add button)
    sy += 8.0f;
    if (sy + 54.0f < side_r.bottom) {
        draw_text(L"远端存储 (WebDAV / SFTP)", {side_r.left + 14.0f, sy, side_r.right - 10.0f, sy + 18.0f},
                  fmt_small_.Get(), br_muted.Get());
        sy += 22.0f;

        const ui::RectF add_rem{side_r.left + 8.0f, sy, side_r.right - 8.0f, sy + 26.0f};
        if (push_hit(add_rem, HitKind::SidebarRemoteAdd)) {
            dc->FillRoundedRectangle(ToRounded(add_rem, 6.0f), br_hover.Get());
        } else {
            dc->FillRoundedRectangle(ToRounded(add_rem, 6.0f), br_active.Get());
        }
        draw_text(L"＋ 添加 SFTP / WebDAV", add_rem, fmt_center_.Get(), br_accent.Get());
        sy += 30.0f;

        for (int i = 0; i < static_cast<int>(remotes_.size()); ++i) {
            if (sy + 28.0f > side_r.bottom - 6.0f) break;
            const ui::RectF rr{side_r.left + 8.0f, sy, side_r.right - 8.0f, sy + 26.0f};
            const bool sel = (i == active_remote_idx_);
            const bool hov = push_hit(rr, HitKind::SidebarRemoteItem, i);
            if (sel) dc->FillRoundedRectangle(ToRounded(rr, 6.0f), br_accent_sub.Get());
            else if (hov) dc->FillRoundedRectangle(ToRounded(rr, 6.0f), br_hover.Get());
            const std::wstring prefix = (remotes_[static_cast<size_t>(i)].protocol == remote::RemoteProtocol::Sftp)
                ? L"⚡ " : L"☁ ";
            draw_text(prefix + remotes_[static_cast<size_t>(i)].name,
                      {rr.left + 10.0f, rr.top, rr.right - 8.0f, rr.bottom},
                      fmt_small_.Get(), br_text.Get());
            sy += 28.0f;
        }
    }

    // 5. Main Workspace: Single Pane / Dual Split Pane + Optional Quick Look Preview Pane
    const float pane_left = kSidebarWidth + 10.0f;
    const float preview_w = (show_preview_pane_ && W > 960.0f) ? 286.0f : 0.0f;
    const float pane_right = W - 10.0f - (preview_w > 0.0f ? (preview_w + 8.0f) : 0.0f);
    if (ws.split_mode) {
        const float mid = pane_left + (pane_right - pane_left - 8.0f) * 0.5f;
        RenderPane(dc, 0, {pane_left, body_top, mid, body_bottom}, ws.active_pane == 0);
        RenderPane(dc, 1, {mid + 8.0f, body_top, pane_right, body_bottom}, ws.active_pane == 1);
    } else {
        RenderPane(dc, 0, {pane_left, body_top, pane_right, body_bottom}, true);
    }
    if (preview_w > 0.0f) {
        RenderPreviewPane(dc, {pane_right + 8.0f, body_top, W - 10.0f, body_bottom});
    }

    // 6. Slide-Over Theme Studio Drawer (optional overlay)
    if (show_theme_drawer_) {
        RenderThemeDrawer(dc, W, H);
    }

    // 6b. Instant Win11-Replica Fluent Context Menu (always top-most)
    if (ctx_menu_.open) {
        ctx_menu_.Render(dc, host_, palette_, fmt_body_.Get(), fmt_small_.Get(), fmt_center_.Get());
    }

    // 7. Bottom Status Bar
    const ui::RectF stat_r{10.0f, H - kStatusBarHeight - 2.0f, W - 10.0f, H - 4.0f};
    const size_t sel_cnt = active_pane.SelectedCount();
    wchar_t stat_left[256]{};
    if (active_pane.is_search_view) {
        std::swprintf(stat_left, std::size(stat_left), L"⚡ 全盘秒搜命中 %u 项（展示 %zu 项 · %.2f ms）",
                      active_pane.total_search_matches, active_pane.visible_indices.size(), active_pane.last_load_ms);
    } else if (active_pane.current_path.empty()) {
        std::swprintf(stat_left, std::size(stat_left), L"主页 · %zu 个驱动器", local_drives.size());
    } else if (sel_cnt > 0) {
        const std::wstring sel_sz = core::FormatFileSize(active_pane.SelectedTotalBytes());
        std::swprintf(stat_left, std::size(stat_left), L"%zu 项（已选 %zu 项 · %ls）",
                      active_pane.visible_indices.size(), sel_cnt, sel_sz.c_str());
    } else {
        std::swprintf(stat_left, std::size(stat_left), L"%zu 项 · 加载 %.1f ms",
                      active_pane.visible_indices.size(), active_pane.last_load_ms);
    }
    std::wstring left_status(stat_left);
    if (!status_toast_.empty()) {
        left_status += L"  |  " + status_toast_;
    }
    draw_text(left_status, {stat_r.left + 6.0f, stat_r.top, stat_r.right - 396.0f, stat_r.bottom},
              fmt_small_.Get(), br_muted.Get());

    const ui::RectF idx_pill{stat_r.right - 390.0f, stat_r.top + 2.0f, stat_r.right - 220.0f, stat_r.bottom - 2.0f};
    if (push_hit(idx_pill, HitKind::IndexRebuildClick)) {
        dc->FillRoundedRectangle(ToRounded(idx_pill, 5.0f), br_hover.Get());
    }
    draw_text(L"⚡ " + index_status_text_, idx_pill, fmt_center_.Get(), br_accent.Get());

    wchar_t stat_right[160]{};
    std::swprintf(stat_right, std::size(stat_right), L"渲染 %.1f ms · %ls",
                  last_frame_ms_, core::BackdropModeLabel(settings_.theme.backdrop));
    draw_text(stat_right, {stat_r.right - 216.0f, stat_r.top, stat_r.right - 6.0f, stat_r.bottom},
              fmt_right_.Get(), br_muted.Get());

    host_.EndDraw(true);

    LARGE_INTEGER frame_end{};
    QueryPerformanceCounter(&frame_end);
    last_frame_ms_ = static_cast<double>(frame_end.QuadPart - frame_start.QuadPart) * 1000.0 /
                     static_cast<double>(opts_.qpc_freq);
    RecordMetricsAndMaybeExit();
}

void BlinkWindow::RenderThemeDrawer(ID2D1DeviceContext* dc, float W, float H) {
    const float dw = 310.0f;
    const ui::RectF dr{W - dw - 12.0f, kTitleBarHeight + kToolbarHeight + 6.0f,
                       W - 12.0f, H - kStatusBarHeight - 10.0f};

    auto br_bg = host_.CreateBrush(palette_.is_dark
        ? core::ColorRgba{0.12f, 0.13f, 0.16f, 0.94f}
        : core::ColorRgba{0.97f, 0.98f, 1.00f, 0.95f});
    auto br_border = host_.CreateBrush(palette_.border);
    auto br_card = host_.CreateBrush(palette_.card_active);
    auto br_hover = host_.CreateBrush(palette_.card_hover);
    auto br_accent = host_.CreateBrush(palette_.accent);
    auto br_text = host_.CreateBrush(palette_.text_primary);
    auto br_muted = host_.CreateBrush(palette_.text_secondary);
    auto br_white = host_.CreateBrush({1.0f, 1.0f, 1.0f, 1.0f});

    dc->FillRoundedRectangle(ToRounded(dr, 12.0f), br_bg.Get());
    dc->DrawRoundedRectangle(ToRounded(dr, 12.0f), br_border.Get(), 1.2f);
    // Swallow clicks/hovers inside drawer so underlying file list items never bleed through
    hits_.push_back({dr, HitKind::None, 0, 0});

    auto push_hit = [&](const ui::RectF& r, HitKind k, int p = 0) -> bool {
        const int idx = static_cast<int>(hits_.size());
        hits_.push_back({r, k, p, 0});
        return idx == hovered_hit_;
    };
    auto label = [&](const std::wstring& s, float x, float y, float w, IDWriteTextFormat* f, ID2D1Brush* b) {
        dc->DrawTextW(s.c_str(), static_cast<UINT32>(s.size()), f,
                      D2D1::RectF(x, y, x + w, y + 22.0f), b, D2D1_DRAW_TEXT_OPTIONS_CLIP);
    };

    float y = dr.top + 14.0f;
    const float x = dr.left + 16.0f;
    label(L"外观与个性化工作台", x, y, dw - 32.0f, fmt_title_.Get(), br_text.Get());
    y += 32.0f;

    // Backdrop mode
    label(L"窗口材质 (Win11 DWM)", x, y, dw - 32.0f, fmt_small_.Get(), br_muted.Get());
    y += 22.0f;
    for (int m = 0; m < 4; ++m) {
        const float px = x + (m % 2) * 140.0f;
        const float py = y + (m / 2) * 30.0f;
        const ui::RectF r{px, py, px + 132.0f, py + 24.0f};
        const bool sel = (static_cast<int>(settings_.theme.backdrop) == m);
        const bool hov = push_hit(r, HitKind::DrawerBackdrop, m);
        dc->FillRoundedRectangle(ToRounded(r, 6.0f), sel ? br_accent.Get() : (hov ? br_hover.Get() : br_card.Get()));
        dc->DrawTextW(core::BackdropModeLabel(static_cast<core::BackdropMode>(m)),
                      static_cast<UINT32>(wcslen(core::BackdropModeLabel(static_cast<core::BackdropMode>(m)))),
                      fmt_center_.Get(), ToD2D(r), sel ? br_white.Get() : br_text.Get());
    }
    y += 66.0f;

    // Two draggable sliders directly below Backdrop: Glass Intensity & Opacity
    auto draw_slider = [&](const wchar_t* title, float norm_val, int pct_display,
                           HitKind kind, ui::RectF& out_track) {
        wchar_t val_buf[16]{};
        std::swprintf(val_buf, std::size(val_buf), L"%d%%", pct_display);
        label(title, x, y, dw - 84.0f, fmt_small_.Get(), br_muted.Get());
        dc->DrawTextW(val_buf, static_cast<UINT32>(wcslen(val_buf)), fmt_right_.Get(),
                      D2D1::RectF(x + dw - 96.0f, y, x + dw - 32.0f, y + 20.0f), br_text.Get());
        y += 22.0f;

        const float tw = dw - 36.0f;
        out_track = {x + 2.0f, y - 6.0f, x + 2.0f + tw, y + 14.0f};
        push_hit(out_track, kind);
        const ui::RectF bar{out_track.left, y + 2.0f, out_track.right, y + 6.0f};
        dc->FillRoundedRectangle(ToRounded(bar, 2.0f), br_card.Get());
        const float fill_x = bar.left + bar.Width() * std::clamp(norm_val, 0.0f, 1.0f);
        dc->FillRoundedRectangle(ToRounded({bar.left, bar.top, fill_x, bar.bottom}, 2.0f), br_accent.Get());
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(fill_x, y + 4.0f), 7.5f, 7.5f), br_accent.Get());
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(fill_x, y + 4.0f), 3.8f, 3.8f), br_white.Get());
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
    draw_slider(is_solid ? L"不透明强度（低值呈透明玻璃感）" : L"不透明强度",
                op_t, static_cast<int>(settings_.theme.surface_opacity * 100.0f + 0.5f),
                HitKind::DrawerOpacitySlider, opacity_slider_rect_);
    y += 4.0f;

    // Color mode
    label(L"色彩模式", x, y, dw - 32.0f, fmt_small_.Get(), br_muted.Get());
    y += 22.0f;
    static const wchar_t* kModes[] = {L"跟随系统", L"深色", L"浅色"};
    for (int c = 0; c < 3; ++c) {
        const ui::RectF r{x + c * 92.0f, y, x + c * 92.0f + 86.0f, y + 24.0f};
        const bool sel = (static_cast<int>(settings_.theme.color_mode) == c);
        const bool hov = push_hit(r, HitKind::DrawerColorMode, c);
        dc->FillRoundedRectangle(ToRounded(r, 6.0f), sel ? br_accent.Get() : (hov ? br_hover.Get() : br_card.Get()));
        dc->DrawTextW(kModes[c], static_cast<UINT32>(wcslen(kModes[c])), fmt_center_.Get(),
                      ToD2D(r), sel ? br_white.Get() : br_text.Get());
    }
    y += 38.0f;

    // Accent swatches
    label(L"主题强调色", x, y, dw - 32.0f, fmt_small_.Get(), br_muted.Get());
    y += 24.0f;
    for (int s = 0; s < static_cast<int>(std::size(kAccentSwatches)); ++s) {
        const ui::RectF r{x + s * 34.0f, y, x + s * 34.0f + 24.0f, y + 24.0f};
        push_hit(r, HitKind::DrawerAccent, s);
        auto br_sw = host_.CreateBrush(kAccentSwatches[s]);
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(r.left + 12.0f, r.top + 12.0f), 10.0f, 10.0f), br_sw.Get());
    }
    y += 36.0f;

    // Animation preset
    label(L"动效档位 (120Hz 弹簧)", x, y, dw - 32.0f, fmt_small_.Get(), br_muted.Get());
    y += 22.0f;
    for (int a = 0; a < 3; ++a) {
        const ui::RectF r{x + a * 92.0f, y, x + a * 92.0f + 86.0f, y + 24.0f};
        const bool sel = (static_cast<int>(settings_.theme.animation) == a);
        const bool hov = push_hit(r, HitKind::DrawerAnim, a);
        dc->FillRoundedRectangle(ToRounded(r, 6.0f), sel ? br_accent.Get() : (hov ? br_hover.Get() : br_card.Get()));
        const wchar_t* lbl = core::AnimationPresetLabel(static_cast<core::AnimationPreset>(a));
        dc->DrawTextW(lbl, static_cast<UINT32>(wcslen(lbl)), fmt_center_.Get(),
                      ToD2D(r), sel ? br_white.Get() : br_text.Get());
    }
    y += 38.0f;

    // Custom Background Wallpaper
    label(L"自定义背景壁纸", x, y, dw - 32.0f, fmt_small_.Get(), br_muted.Get());
    y += 22.0f;
    const ui::RectF pick_r{x, y, x + 108.0f, y + 26.0f};
    const ui::RectF clr_r{x + 114.0f, y, x + 172.0f, y + 26.0f};
    const ui::RectF dec_r{x + 182.0f, y, x + 222.0f, y + 26.0f};
    const ui::RectF inc_r{x + 228.0f, y, x + 268.0f, y + 26.0f};
    dc->FillRoundedRectangle(ToRounded(pick_r, 6.0f), push_hit(pick_r, HitKind::DrawerWallpaperPick) ? br_hover.Get() : br_card.Get());
    dc->FillRoundedRectangle(ToRounded(clr_r, 6.0f), push_hit(clr_r, HitKind::DrawerWallpaperClear) ? br_hover.Get() : br_card.Get());
    dc->FillRoundedRectangle(ToRounded(dec_r, 6.0f), push_hit(dec_r, HitKind::DrawerWallpaperAlpha, -1) ? br_hover.Get() : br_card.Get());
    dc->FillRoundedRectangle(ToRounded(inc_r, 6.0f), push_hit(inc_r, HitKind::DrawerWallpaperAlpha, 1) ? br_hover.Get() : br_card.Get());
    dc->DrawTextW(L"选择图片", 4, fmt_center_.Get(), ToD2D(pick_r), br_text.Get());
    dc->DrawTextW(L"清除", 2, fmt_center_.Get(), ToD2D(clr_r), br_text.Get());
    dc->DrawTextW(L"淡", 1, fmt_center_.Get(), ToD2D(dec_r), br_text.Get());
    dc->DrawTextW(L"浓", 1, fmt_center_.Get(), ToD2D(inc_r), br_text.Get());
    y += 40.0f;

    // Custom Folder Icon Color for selected/current folder
    label(L"自定义选中文件夹颜色", x, y, dw - 32.0f, fmt_small_.Get(), br_muted.Get());
    y += 24.0f;
    for (int f = 0; f < static_cast<int>(std::size(kFolderColorKeys)); ++f) {
        const ui::RectF r{x + f * 38.0f, y, x + f * 38.0f + 26.0f, y + 26.0f};
        push_hit(r, HitKind::DrawerFolderColor, f);
        ui::DrawFileIcon(dc, r, core::FileCategory::Folder, false, false, palette_.is_dark, kFolderColorKeys[f]);
    }
}

void BlinkWindow::RenderActiveEditOverlay(ID2D1DeviceContext* dc, const ui::RectF& box_rect) {
    if (!dc || !edit_hwnd_ || !host_.DWrite()) return;

    wchar_t buf[1024]{};
    const int len = GetWindowTextW(edit_hwnd_, buf, static_cast<int>(std::size(buf)));
    const std::wstring text(buf, static_cast<size_t>(std::max(0, len)));

    DWORD sel_start = 0, sel_end = 0;
    SendMessageW(edit_hwnd_, EM_GETSEL, reinterpret_cast<WPARAM>(&sel_start),
                 reinterpret_cast<LPARAM>(&sel_end));

    const ui::RectF inner{box_rect.left + 8.0f, box_rect.top + 3.0f,
                          box_rect.right - 8.0f, box_rect.bottom - 3.0f};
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

        // Keep caret inside visible box when text overflows horizontally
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

        // Crisp vertical accent caret
        const float cx = origin_x + caret_x;
        dc->FillRectangle(D2D1::RectF(cx, inner.top + 3.0f, cx + 1.8f, inner.bottom - 3.0f),
                          br_accent.Get());
    }

    dc->PopAxisAlignedClip();
}

} // namespace blink::app

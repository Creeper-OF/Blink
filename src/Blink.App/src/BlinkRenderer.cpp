#include "BlinkWindow.h"

#include <algorithm>
#include <cstdio>
#include <cwchar>

namespace blink::app {

namespace {

constexpr core::ColorRgba kAccentSwatches[] = {
    {0.29f, 0.62f, 1.00f, 1.0f},
    {0.56f, 0.44f, 0.98f, 1.0f},
    {0.16f, 0.76f, 0.62f, 1.0f},
    {0.96f, 0.56f, 0.24f, 1.0f},
    {0.93f, 0.36f, 0.54f, 1.0f},
};

D2D1_RECT_F ToD2D(const ui::RectF& r) {
    return D2D1::RectF(r.left, r.top, r.right, r.bottom);
}

D2D1_ROUNDED_RECT ToRounded(const ui::RectF& r, float radius) {
    return D2D1::RoundedRect(ToD2D(r), radius, radius);
}

std::wstring FormatGb(uint64_t bytes) {
    wchar_t buf[32]{};
    const double gb = static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0);
    std::swprintf(buf, std::size(buf), L"%.1f GB", gb);
    return buf;
}

std::wstring FormatDecimal(double val, const wchar_t* unit) {
    wchar_t buf[32]{};
    std::swprintf(buf, std::size(buf), L"%.1f %s", val, unit);
    return buf;
}

} // namespace

void BlinkWindow::InitTextFormats() {
    const wchar_t* font = L"Segoe UI Variable Text";
    fmt_title_ = host_.CreateTextFormat(font, 18.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    fmt_body_ = host_.CreateTextFormat(font, 13.0f, DWRITE_FONT_WEIGHT_NORMAL);
    fmt_body_bold_ = host_.CreateTextFormat(font, 13.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    fmt_small_ = host_.CreateTextFormat(font, 11.5f, DWRITE_FONT_WEIGHT_NORMAL);
    fmt_metric_ = host_.CreateTextFormat(font, 22.0f, DWRITE_FONT_WEIGHT_BOLD);
    fmt_center_ = host_.CreateTextFormat(
        font, 12.5f, DWRITE_FONT_WEIGHT_NORMAL,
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

    auto push_hit = [&](const ui::RectF& r, HitKind k, int p = 0) -> bool {
        const int idx = static_cast<int>(hits_.size());
        hits_.push_back({r, k, p});
        return idx == hovered_hit_;
    };

    auto draw_text = [&](const std::wstring& s, const ui::RectF& r,
                         IDWriteTextFormat* fmt, ID2D1Brush* br) {
        dc->DrawTextW(s.c_str(), static_cast<UINT32>(s.size()), fmt, ToD2D(r), br,
                      D2D1_DRAW_TEXT_OPTIONS_CLIP);
    };

    // 1. Premultiplied backdrop tint (alpha < 1 lets DWM Mica / Acrylic shine through)
    dc->Clear(D2D1::ColorF(0, 0.0f));
    dc->FillRectangle(D2D1::RectF(0, 0, W, H), br_tint.Get());

    // 2. Top Titlebar: Brand mark + Multi-tab strip + Caption buttons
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

    draw_text(L"—", r_min, fmt_center_.Get(), br_text.Get());
    draw_text(IsZoomed(hwnd_) ? L"❐" : L"☐", r_max, fmt_center_.Get(), br_text.Get());
    draw_text(L"✕", r_close, fmt_center_.Get(), hov_close ? br_white.Get() : br_text.Get());

    // Brand badge on far left of titlebar
    dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(22.0f, kTitleBarHeight * 0.5f), 7.0f, 7.0f),
                    br_accent.Get());
    draw_text(L"Blink", {36.0f, 0.0f, 92.0f, kTitleBarHeight}, fmt_body_bold_.Get(), br_text.Get());

    // Tabs
    float tx = 98.0f;
    const float max_tabs_right = r_min.left - 44.0f;
    const float avail_w = std::max(120.0f, max_tabs_right - tx);
    const float tab_w = std::clamp(avail_w / static_cast<float>(std::max<size_t>(1, tabs_.size())),
                                   110.0f, 188.0f);

    for (int i = 0; i < static_cast<int>(tabs_.size()); ++i) {
        const ui::RectF tr{tx, 6.0f, tx + tab_w - 6.0f, kTitleBarHeight - 4.0f};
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

        draw_text(tabs_[static_cast<size_t>(i)].title,
                  {tr.left + 10.0f, tr.top, tr.right - 26.0f, tr.bottom},
                  active ? fmt_body_bold_.Get() : fmt_body_.Get(),
                  active ? br_text.Get() : br_muted.Get());

        if (tabs_.size() > 1) {
            const ui::RectF cr{tr.right - 24.0f, tr.top + 5.0f, tr.right - 4.0f, tr.bottom - 5.0f};
            if (push_hit(cr, HitKind::TabClose, i)) {
                dc->FillRoundedRectangle(ToRounded(cr, 4.0f), br_hover.Get());
            }
            draw_text(L"×", cr, fmt_center_.Get(), br_muted.Get());
        }
        tx += tab_w;
    }

    // Animated spring indicator beneath active tab
    if (tab_ind_initialized_) {
        const ui::RectF ind{tab_ind_x_.value, kTitleBarHeight - 6.5f,
                            tab_ind_x_.value + tab_ind_w_.value, kTitleBarHeight - 3.5f};
        dc->FillRoundedRectangle(ToRounded(ind, 1.5f), br_accent.Get());
    }

    // "+" Add tab button
    const ui::RectF add_r{tx + 2.0f, 8.0f, tx + 30.0f, kTitleBarHeight - 6.0f};
    if (push_hit(add_r, HitKind::TabAdd)) {
        dc->FillRoundedRectangle(ToRounded(add_r, 6.0f), br_hover.Get());
    }
    draw_text(L"+", add_r, fmt_center_.Get(), br_text.Get());

    // 3. Left Navigation Sidebar
    const ui::RectF side_r{10.0f, kTitleBarHeight + 4.0f, kSidebarWidth, H - 10.0f};
    dc->FillRoundedRectangle(ToRounded(side_r, 10.0f), br_sidebar.Get());
    dc->DrawRoundedRectangle(ToRounded(side_r, 10.0f), br_border.Get(), 1.0f);

    static const wchar_t* kNavItems[] = {
        L"⌂  主页与概览",
        L"★  快速访问",
        L"▤  此电脑与磁盘",
        L"☁  OneDrive / 云盘",
        L"⇄  网络与 WSL",
        L"⚡ 远端 SFTP / WebDAV"
    };
    float ny = side_r.top + 14.0f;
    for (int i = 0; i < static_cast<int>(std::size(kNavItems)); ++i) {
        const ui::RectF nr{side_r.left + 10.0f, ny, side_r.right - 10.0f, ny + 34.0f};
        const bool sel = (i == active_sidebar_);
        const bool hov = push_hit(nr, HitKind::SidebarItem, i);
        if (sel) {
            dc->FillRoundedRectangle(ToRounded(nr, 7.0f), br_accent_sub.Get());
            dc->FillRoundedRectangle(
                ToRounded({nr.left + 2.0f, nr.top + 8.0f, nr.left + 5.0f, nr.bottom - 8.0f}, 1.5f),
                br_accent.Get());
        } else if (hov) {
            dc->FillRoundedRectangle(ToRounded(nr, 7.0f), br_hover.Get());
        }
        draw_text(kNavItems[i], {nr.left + 14.0f, nr.top, nr.right - 8.0f, nr.bottom},
                  sel ? fmt_body_bold_.Get() : fmt_body_.Get(), br_text.Get());
        ny += 38.0f;
    }

    // 4. Main Content Area
    const float cx = kSidebarWidth + 16.0f;
    const float cw = W - cx - 14.0f;
    float cy = kTitleBarHeight + 6.0f;

    // Breadcrumb + Instant Search bar
    const float search_w = std::min(280.0f, cw * 0.34f);
    const ui::RectF addr_r{cx, cy, cx + cw - search_w - 10.0f, cy + 36.0f};
    const ui::RectF search_r{addr_r.right + 10.0f, cy, cx + cw, cy + 36.0f};
    dc->FillRoundedRectangle(ToRounded(addr_r, 8.0f), br_card.Get());
    dc->DrawRoundedRectangle(ToRounded(addr_r, 8.0f), br_border.Get(), 1.0f);
    draw_text(L"  " + tabs_[static_cast<size_t>(active_tab_)].path, addr_r,
              fmt_body_.Get(), br_text.Get());

    dc->FillRoundedRectangle(ToRounded(search_r, 8.0f), br_card.Get());
    dc->DrawRoundedRectangle(ToRounded(search_r, 8.0f), br_border.Get(), 1.0f);
    draw_text(L"  ⌕  秒搜全盘文件 (M2 接入 BLK6)", search_r, fmt_body_.Get(), br_muted.Get());
    cy += 48.0f;

    // Theme & Backdrop Live Studio Card
    const ui::RectF studio_r{cx, cy, cx + cw, cy + 92.0f};
    dc->FillRoundedRectangle(ToRounded(studio_r, 10.0f), br_card.Get());
    dc->DrawRoundedRectangle(ToRounded(studio_r, 10.0f), br_border.Get(), 1.0f);
    draw_text(L"外观与窗口材质实时切换（零第三方框架 · 原生 Win11 DirectComposition）",
              {studio_r.left + 14.0f, studio_r.top + 8.0f, studio_r.right - 14.0f, studio_r.top + 28.0f},
              fmt_body_bold_.Get(), br_text.Get());

    // Row 1: Backdrop + Color Mode pills
    float px = studio_r.left + 14.0f;
    const float py1 = studio_r.top + 34.0f;
    for (int m = 0; m < 4; ++m) {
        const auto mode = static_cast<core::BackdropMode>(m);
        const ui::RectF pr{px, py1, px + 76.0f, py1 + 24.0f};
        const bool sel = (theme_cfg_.backdrop == mode);
        const bool hov = push_hit(pr, HitKind::BackdropMode, m);
        dc->FillRoundedRectangle(ToRounded(pr, 6.0f),
                                 sel ? br_accent.Get() : (hov ? br_hover.Get() : br_active.Get()));
        draw_text(core::BackdropModeLabel(mode), pr, fmt_center_.Get(),
                  sel ? br_white.Get() : br_text.Get());
        px += 82.0f;
    }

    px += 12.0f;
    static const wchar_t* kColorLabels[] = {L"跟随系统", L"深色", L"浅色"};
    for (int c = 0; c < 3; ++c) {
        const ui::RectF pr{px, py1, px + 68.0f, py1 + 24.0f};
        const bool sel = (static_cast<int>(theme_cfg_.color_mode) == c);
        const bool hov = push_hit(pr, HitKind::ColorMode, c);
        dc->FillRoundedRectangle(ToRounded(pr, 6.0f),
                                 sel ? br_accent.Get() : (hov ? br_hover.Get() : br_active.Get()));
        draw_text(kColorLabels[c], pr, fmt_center_.Get(), sel ? br_white.Get() : br_text.Get());
        px += 74.0f;
    }

    // Row 2: Animation Presets + Accent Swatches
    px = studio_r.left + 14.0f;
    const float py2 = studio_r.top + 63.0f;
    for (int a = 0; a < 3; ++a) {
        const auto preset = static_cast<core::AnimationPreset>(a);
        const ui::RectF pr{px, py2, px + 84.0f, py2 + 22.0f};
        const bool sel = (theme_cfg_.animation == preset);
        const bool hov = push_hit(pr, HitKind::AnimPreset, a);
        dc->FillRoundedRectangle(ToRounded(pr, 6.0f),
                                 sel ? br_accent_sub.Get() : (hov ? br_hover.Get() : br_active.Get()));
        draw_text(core::AnimationPresetLabel(preset), pr, fmt_center_.Get(), br_text.Get());
        px += 90.0f;
    }
    px += 14.0f;
    for (int s = 0; s < static_cast<int>(std::size(kAccentSwatches)); ++s) {
        const ui::RectF sr{px, py2 + 1.0f, px + 20.0f, py2 + 21.0f};
        push_hit(sr, HitKind::AccentSwatch, s);
        auto br_sw = host_.CreateBrush(kAccentSwatches[s]);
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(px + 10.0f, py2 + 11.0f), 8.5f, 8.5f),
                        br_sw.Get());
        px += 26.0f;
    }
    cy += 104.0f;

    // 4 Live Telemetry Cards
    const float card_gap = 10.0f;
    const float card_w = (cw - card_gap * 3.0f) / 4.0f;
    const std::wstring metric_titles[4] = {L"冷启动首帧", L"单帧渲染", L"当前内存", L"多核并行池"};
    const std::wstring metric_vals[4] = {
        startup_ms_ > 0.0 ? FormatDecimal(startup_ms_, L"ms") : L"测量中...",
        FormatDecimal(last_frame_ms_, L"ms"),
        FormatDecimal(working_set_mb_, L"MB"),
        std::to_wstring(pool_.WorkerCount()) + L" 线程"
    };
    for (int i = 0; i < 4; ++i) {
        const ui::RectF mr{cx + i * (card_w + card_gap), cy,
                           cx + i * (card_w + card_gap) + card_w, cy + 72.0f};
        dc->FillRoundedRectangle(ToRounded(mr, 10.0f), br_card.Get());
        dc->DrawRoundedRectangle(ToRounded(mr, 10.0f), br_border.Get(), 1.0f);
        draw_text(metric_titles[i], {mr.left + 12.0f, mr.top + 8.0f, mr.right - 12.0f, mr.top + 26.0f},
                  fmt_small_.Get(), br_muted.Get());
        draw_text(metric_vals[i], {mr.left + 12.0f, mr.top + 28.0f, mr.right - 12.0f, mr.bottom - 8.0f},
                  fmt_metric_.Get(), br_accent.Get());
    }
    cy += 86.0f;

    // Live Drives Grid
    draw_text(L"本机与挂载存储卷（后台多核异步读取，不阻塞界面启动）",
              {cx, cy, cx + cw, cy + 24.0f}, fmt_body_bold_.Get(), br_text.Get());
    cy += 30.0f;

    std::vector<DriveSummary> local_drives;
    {
        std::lock_guard<std::mutex> lock(drives_mutex_);
        local_drives = drives_;
    }

    const int cols = cw > 700.0f ? 3 : 2;
    const float dw = (cw - card_gap * static_cast<float>(cols - 1)) / static_cast<float>(cols);
    const float dh = 76.0f;
    for (size_t i = 0; i < local_drives.size(); ++i) {
        const int col = static_cast<int>(i) % cols;
        const int row = static_cast<int>(i) / cols;
        const float dx = cx + col * (dw + card_gap);
        const float dy = cy + row * (dh + card_gap);
        if (dy + dh > H - 10.0f) break;

        const auto& d = local_drives[i];
        const ui::RectF dr{dx, dy, dx + dw, dy + dh};
        dc->FillRoundedRectangle(ToRounded(dr, 10.0f), br_card.Get());
        dc->DrawRoundedRectangle(ToRounded(dr, 10.0f), br_border.Get(), 1.0f);

        draw_text(d.label + L" (" + d.root.substr(0, 2) + L")",
                  {dr.left + 12.0f, dr.top + 8.0f, dr.right - 12.0f, dr.top + 28.0f},
                  fmt_body_bold_.Get(), br_text.Get());

        const ui::RectF bar_bg{dr.left + 12.0f, dr.top + 36.0f, dr.right - 12.0f, dr.top + 44.0f};
        dc->FillRoundedRectangle(ToRounded(bar_bg, 4.0f), br_active.Get());
        if (d.total_bytes > 0) {
            const float used_ratio = std::clamp(
                static_cast<float>(d.total_bytes - d.free_bytes) / static_cast<float>(d.total_bytes),
                0.02f, 1.0f);
            const ui::RectF bar_fg{bar_bg.left, bar_bg.top,
                                   bar_bg.left + bar_bg.Width() * used_ratio, bar_bg.bottom};
            dc->FillRoundedRectangle(ToRounded(bar_fg, 4.0f), br_accent.Get());
        }

        const std::wstring cap_text = d.total_bytes > 0
            ? (L"可用 " + FormatGb(d.free_bytes) + L" / 共 " + FormatGb(d.total_bytes))
            : d.type_text;
        draw_text(cap_text, {dr.left + 12.0f, dr.top + 48.0f, dr.right - 12.0f, dr.bottom - 6.0f},
                  fmt_small_.Get(), br_muted.Get());
    }

    host_.EndDraw(true);

    LARGE_INTEGER frame_end{};
    QueryPerformanceCounter(&frame_end);
    last_frame_ms_ = static_cast<double>(frame_end.QuadPart - frame_start.QuadPart) * 1000.0 /
                     static_cast<double>(opts_.qpc_freq);
    RecordFirstFrameMetrics();
}

} // namespace blink::app

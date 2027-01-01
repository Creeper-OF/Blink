#include "BlinkWindow.h"

#include "Blink/UI/IconPainter.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace blink::app {

namespace {

D2D1_RECT_F ToD2D(const ui::RectF& r) {
    return D2D1::RectF(r.left, r.top, r.right, r.bottom);
}

D2D1_ROUNDED_RECT ToRounded(const ui::RectF& r, float radius) {
    return D2D1::RoundedRect(ToD2D(r), radius, radius);
}

std::wstring FormatGb(uint64_t bytes) {
    wchar_t buf[32]{};
    std::swprintf(buf, std::size(buf), L"%.1f GB",
                  static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0));
    return buf;
}

std::wstring TypeLabelForEntry(const core::FileEntry& e) {
    if (e.is_directory) return e.is_reparse ? L"文件夹链接" : L"文件夹";
    if (e.extension.empty()) return L"文件";
    std::wstring upper = e.extension;
    for (auto& ch : upper) {
        if (ch >= L'a' && ch <= L'z') ch = static_cast<wchar_t>(ch - L'a' + L'A');
    }
    return upper + L" 文件";
}

} // namespace

void BlinkWindow::RenderHomeView(ID2D1DeviceContext* dc, int pane_idx, const ui::RectF& b) {
    auto br_card = host_.CreateBrush(palette_.card_bg);
    auto br_hover = host_.CreateBrush(palette_.card_hover);
    auto br_active = host_.CreateBrush(palette_.card_active);
    auto br_border = host_.CreateBrush(palette_.border);
    auto br_text = host_.CreateBrush(palette_.text_primary);
    auto br_muted = host_.CreateBrush(palette_.text_secondary);
    auto br_accent = host_.CreateBrush(palette_.accent);

    // Clip every scrollable Home card HitTarget strictly to viewport `b` so partially scrolled
    // cards never intercept hover or clicks in the Title/Tab Bar, Toolbar, or Status Bar!
    auto push_hit = [&](const ui::RectF& r, HitKind k, int p) -> bool {
        ui::RectF clipped{};
        if (!ui::ClipRectToViewport(r, b, clipped)) return false;
        const int idx = static_cast<int>(hits_.size());
        hits_.push_back({clipped, k, p, pane_idx});
        return idx == hovered_hit_;
    };
    auto draw_text = [&](const std::wstring& s, const ui::RectF& r, IDWriteTextFormat* f, ID2D1Brush* br) {
        dc->DrawTextW(s.c_str(), static_cast<UINT32>(s.size()), f, ToD2D(r), br,
                      D2D1_DRAW_TEXT_OPTIONS_CLIP);
    };

    std::vector<core::KnownPlace> places;
    std::vector<core::DriveInfo> drives;
    {
        std::lock_guard<std::mutex> lock(data_mutex_);
        places = places_;
        drives = drives_;
    }

    auto br_rim = host_.CreateBrush(palette_.is_dark
        ? core::ColorRgba{1.0f, 1.0f, 1.0f, 0.12f}
        : core::ColorRgba{1.0f, 1.0f, 1.0f, 0.78f});

    auto& pane = tabs_[static_cast<size_t>(active_tab_)].panes[pane_idx];
    pane.viewport_rect = b;

    const float x = b.left + 20.0f;
    const float cw = b.Width() - 40.0f;
    const float gap = 12.0f;
    const int p_cols = std::max(2, static_cast<int>(cw / 176.0f));
    const int d_cols = std::max(1, static_cast<int>(cw / 256.0f));
    const int place_cnt = std::max(0, static_cast<int>(places.size()) - 1);
    const int place_rows_est = (place_cnt + p_cols - 1) / p_cols;
    const int drive_rows_est = drives.empty() ? 0 : (static_cast<int>(drives.size()) + d_cols - 1) / d_cols;
    const int rem_rows_est = (static_cast<int>(remotes_.size()) + 1 + d_cols - 1) / d_cols;
    const float total_content_h = 18.0f + 34.0f + place_rows_est * 58.0f + 22.0f +
                                  34.0f + drive_rows_est * 90.0f + 16.0f +
                                  34.0f + rem_rows_est * 78.0f + 24.0f;
    pane.max_scroll = std::max(0.0f, total_content_h - b.Height());
    const float sy = std::clamp(pane.scroll_y.value, 0.0f, pane.max_scroll);

    dc->PushAxisAlignedClip(ToD2D(b), D2D1_ANTIALIAS_MODE_ALIASED);
    float y = b.top + 18.0f - sy;

    draw_text(L"常用位置", {x, y, x + cw, y + 24.0f}, fmt_title_.Get(), br_text.Get());
    y += 34.0f;

    const bool is_aero = (settings_.theme.backdrop == core::BackdropMode::AeroGlass);
    const bool is_hollow = (settings_.theme.backdrop == core::BackdropMode::HollowGlass);
    auto draw_glass_card_chrome = [&](const ui::RectF& r, float rad, bool hov, bool floating) {
        if (is_aero) {
            const D2D1_GRADIENT_STOP stp[] = {
                {0.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, palette_.is_dark ? 0.16f : 0.42f)},
                {0.5f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.03f)},
                {1.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.00f)},
            };
            ui::ComPtr<ID2D1GradientStopCollection> gsc;
            if (SUCCEEDED(dc->CreateGradientStopCollection(stp, 3, &gsc))) {
                ui::ComPtr<ID2D1LinearGradientBrush> gb;
                if (SUCCEEDED(dc->CreateLinearGradientBrush(
                        D2D1::LinearGradientBrushProperties(D2D1::Point2F(r.left, r.top), D2D1::Point2F(r.left, r.bottom)),
                        gsc.Get(), &gb))) {
                    dc->FillRoundedRectangle(ToRounded(r, rad), gb.Get());
                }
            }
        }
        if ((is_aero || is_hollow) && hov && !floating) {
            const D2D1_GRADIENT_STOP rsp[] = {
                {0.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, palette_.is_dark ? 0.18f : 0.34f)},
                {1.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.00f)},
            };
            ui::ComPtr<ID2D1GradientStopCollection> rgsc;
            if (SUCCEEDED(dc->CreateGradientStopCollection(rsp, 2, &rgsc))) {
                ui::ComPtr<ID2D1RadialGradientBrush> rgb;
                if (SUCCEEDED(dc->CreateRadialGradientBrush(
                        D2D1::RadialGradientBrushProperties(D2D1::Point2F(mouse_x_dip_, mouse_y_dip_),
                                                            D2D1::Point2F(0.0f, 0.0f), 96.0f, 72.0f),
                        rgsc.Get(), &rgb))) {
                    dc->FillRoundedRectangle(ToRounded(r, rad), rgb.Get());
                }
            }
        }
        if (is_hollow && !floating) {
            const D2D1_GRADIENT_STOP bsp[] = {
                {0.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, palette_.is_dark ? 0.62f : 0.90f)},
                {0.5f, D2D1::ColorF(1.0f, 1.0f, 1.0f, palette_.is_dark ? 0.22f : 0.42f)},
                {1.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, palette_.is_dark ? 0.45f : 0.72f)},
            };
            ui::ComPtr<ID2D1GradientStopCollection> bgsc;
            if (SUCCEEDED(dc->CreateGradientStopCollection(bsp, 3, &bgsc))) {
                ui::ComPtr<ID2D1LinearGradientBrush> bgb;
                if (SUCCEEDED(dc->CreateLinearGradientBrush(
                        D2D1::LinearGradientBrushProperties(D2D1::Point2F(r.left, r.top), D2D1::Point2F(r.right, r.bottom)),
                        bgsc.Get(), &bgb))) {
                    dc->DrawRoundedRectangle(ToRounded(r, rad), bgb.Get(), hov ? 1.5f : 1.15f);
                }
            }
        }
    };
    auto offset_rect = [](const ui::RectF& r, float dx, float dy) -> ui::RectF {
        return {r.left + dx, r.top + dy, r.right + dx, r.bottom + dy};
    };
    auto draw_place_card = [&](int i, const ui::RectF& r, bool floating) {
        const bool hov = !floating && push_hit(r, HitKind::HomePlaceCard, i);
        if (floating) {
            auto br_sh = host_.CreateBrush({0.0f, 0.0f, 0.0f, 0.28f});
            dc->FillRoundedRectangle(ToRounded(offset_rect(r, 0.0f, 5.0f), 10.0f), br_sh.Get());
        }
        dc->FillRoundedRectangle(ToRounded(r, 9.0f), (hov || floating) ? br_hover.Get() : br_card.Get());
        draw_glass_card_chrome(r, 9.0f, hov, floating);
        if (!is_hollow || floating) {
            dc->DrawRoundedRectangle(ToRounded(r, 9.0f), floating ? br_accent.Get() : br_border.Get(), floating ? 1.6f : 0.8f);
        }
        dc->DrawLine(D2D1::Point2F(r.left + 10.0f, r.top + 0.5f),
                     D2D1::Point2F(r.right - 10.0f, r.top + 0.5f), br_rim.Get(), 1.0f);
        ui::DrawFileIcon(dc, {r.left + 12.0f, r.top + 10.0f, r.left + 38.0f, r.top + 36.0f},
                         core::FileCategory::Folder, false, false, palette_.is_dark);
        draw_text(places[static_cast<size_t>(i)].name,
                  {r.left + 46.0f, r.top, r.right - 10.0f, r.bottom}, fmt_body_bold_.Get(), br_text.Get());
    };

    const float pw = (cw - gap * static_cast<float>(p_cols - 1)) / static_cast<float>(p_cols);
    home_slot_rects_[0].clear();
    int placed = 0;
    for (int i = 1; i < static_cast<int>(places.size()); ++i) {
        const int col = placed % p_cols;
        const int row = placed / p_cols;
        const ui::RectF base_r{x + col * (pw + gap), y + row * 58.0f,
                               x + col * (pw + gap) + pw, y + row * 58.0f + 46.0f};
        home_slot_rects_[0].push_back(base_r);
        if (home_drag_active_ && home_drag_group_ == 1 && placed == home_drag_src_slot_) {
            placed++;
            continue;
        }
        float dx = 0.0f, dy = 0.0f;
        if (home_drag_active_ && home_drag_group_ == 1 && placed < static_cast<int>(home_shift_x_.size())) {
            dx = home_shift_x_[static_cast<size_t>(placed)].value;
            dy = home_shift_y_[static_cast<size_t>(placed)].value;
        }
        const ui::RectF r = offset_rect(base_r, dx, dy);
        if (r.bottom >= b.top && r.top <= b.bottom) draw_place_card(i, r, false);
        placed++;
    }

    const int place_rows = (placed + p_cols - 1) / p_cols;
    y += static_cast<float>(place_rows) * 58.0f + 22.0f;

    draw_text(L"设备和驱动器", {x, y, x + cw, y + 24.0f}, fmt_title_.Get(), br_text.Get());
    y += 34.0f;

    auto draw_drive_card = [&](int i, const ui::RectF& r, bool floating) {
        const auto& d = drives[static_cast<size_t>(i)];
        const bool hov = !floating && push_hit(r, HitKind::HomeDriveCard, i);
        if (floating) {
            auto br_sh = host_.CreateBrush({0.0f, 0.0f, 0.0f, 0.28f});
            dc->FillRoundedRectangle(ToRounded(offset_rect(r, 0.0f, 6.0f), 11.0f), br_sh.Get());
        }
        dc->FillRoundedRectangle(ToRounded(r, 10.0f), (hov || floating) ? br_hover.Get() : br_card.Get());
        draw_glass_card_chrome(r, 10.0f, hov, floating);
        if (!is_hollow || floating) {
            dc->DrawRoundedRectangle(ToRounded(r, 10.0f), floating ? br_accent.Get() : br_border.Get(), floating ? 1.6f : 0.8f);
        }
        dc->DrawLine(D2D1::Point2F(r.left + 12.0f, r.top + 0.5f),
                     D2D1::Point2F(r.right - 12.0f, r.top + 0.5f), br_rim.Get(), 1.0f);

        ui::DrawFluentGlyph(dc, {r.left + 14.0f, r.top + 12.0f, r.left + 32.0f, r.top + 30.0f},
                            ui::FluentGlyph::Drive, palette_.accent, 1.45f);
        draw_text(d.label + L" (" + d.root.substr(0, 2) + L")",
                  {r.left + 40.0f, r.top + 10.0f, r.right - 12.0f, r.top + 30.0f},
                  fmt_body_bold_.Get(), br_text.Get());

        const ui::RectF bar{r.left + 14.0f, r.top + 39.0f, r.right - 14.0f, r.top + 46.0f};
        dc->FillRoundedRectangle(ToRounded(bar, 3.5f), br_active.Get());
        constexpr uint64_t kMaxSaneDriveBytes = 100ULL * 1024ULL * 1024ULL * 1024ULL * 1024ULL;
        const bool sane_cap = (d.total_bytes > 0 && d.total_bytes < kMaxSaneDriveBytes);
        if (sane_cap) {
            const float ratio = std::clamp(
                static_cast<float>(d.total_bytes - d.free_bytes) / static_cast<float>(d.total_bytes),
                0.02f, 1.0f);
            dc->FillRoundedRectangle(
                ToRounded({bar.left, bar.top, bar.left + bar.Width() * ratio, bar.bottom}, 4.0f),
                br_accent.Get());
        }
        const std::wstring cap = sane_cap
            ? (L"可用 " + FormatGb(d.free_bytes) + L" / 共 " + FormatGb(d.total_bytes))
            : (d.type_text + L"（虚拟卷）");
        draw_text(cap, {r.left + 12.0f, r.top + 47.0f, r.right - 12.0f, r.bottom - 6.0f},
                  fmt_small_.Get(), br_muted.Get());
    };

    const float dw = (cw - gap * static_cast<float>(d_cols - 1)) / static_cast<float>(d_cols);
    home_slot_rects_[1].clear();
    for (int i = 0; i < static_cast<int>(drives.size()); ++i) {
        const int col = i % d_cols;
        const int row = i / d_cols;
        const ui::RectF base_r{x + col * (dw + gap), y + row * 90.0f,
                               x + col * (dw + gap) + dw, y + row * 90.0f + 78.0f};
        home_slot_rects_[1].push_back(base_r);
        if (home_drag_active_ && home_drag_group_ == 2 && i == home_drag_src_slot_) continue;
        float dx = 0.0f, dy = 0.0f;
        if (home_drag_active_ && home_drag_group_ == 2 && i < static_cast<int>(home_shift_x_.size())) {
            dx = home_shift_x_[static_cast<size_t>(i)].value;
            dy = home_shift_y_[static_cast<size_t>(i)].value;
        }
        const ui::RectF r = offset_rect(base_r, dx, dy);
        if (r.bottom >= b.top && r.top <= b.bottom) draw_drive_card(i, r, false);
    }

    const int drive_rows = drives.empty() ? 0 : (static_cast<int>(drives.size()) + d_cols - 1) / d_cols;
    y += static_cast<float>(drive_rows) * 90.0f + 16.0f;

    auto br_ok = host_.CreateBrush({0.20f, 0.78f, 0.45f, 1.0f});
    auto br_warn = host_.CreateBrush({0.95f, 0.70f, 0.20f, 1.0f});
    auto br_err = host_.CreateBrush({0.90f, 0.30f, 0.30f, 1.0f});
    auto draw_remote_card = [&](int i, const ui::RectF& r, bool floating) {
        const auto& rp = remotes_[static_cast<size_t>(i)];
        const bool hov = !floating && push_hit(r, HitKind::HomeRemoteCard, i);
        if (floating) {
            auto br_sh = host_.CreateBrush({0.0f, 0.0f, 0.0f, 0.28f});
            dc->FillRoundedRectangle(ToRounded(offset_rect(r, 0.0f, 6.0f), 11.0f), br_sh.Get());
        }
        dc->FillRoundedRectangle(ToRounded(r, 10.0f), (hov || floating) ? br_hover.Get() : br_card.Get());
        draw_glass_card_chrome(r, 10.0f, hov, floating);
        if (!is_hollow || floating) {
            dc->DrawRoundedRectangle(ToRounded(r, 10.0f), floating ? br_accent.Get() : br_border.Get(), floating ? 1.6f : 0.8f);
        }
        dc->DrawLine(D2D1::Point2F(r.left + 12.0f, r.top + 0.5f),
                     D2D1::Point2F(r.right - 12.0f, r.top + 0.5f), br_rim.Get(), 1.0f);

        ui::DrawFluentGlyph(dc, {r.left + 14.0f, r.top + 12.0f, r.left + 32.0f, r.top + 30.0f},
                            ui::FluentGlyph::Remote, palette_.accent, 1.45f);
        draw_text(rp.name, {r.left + 40.0f, r.top + 10.0f, r.right - 26.0f, r.top + 30.0f},
                  fmt_body_bold_.Get(), br_text.Get());

        remote::RemoteConnState st = remote::RemoteConnState::Idle;
        {
            std::lock_guard<std::mutex> lock(data_mutex_);
            auto sit = remote_states_.find(i);
            if (sit != remote_states_.end()) st = sit->second;
        }
        ID2D1SolidColorBrush* dot_br = br_muted.Get();
        if (st == remote::RemoteConnState::Connected) dot_br = br_ok.Get();
        else if (st == remote::RemoteConnState::Syncing || st == remote::RemoteConnState::OfflineCached) dot_br = br_warn.Get();
        else if (st == remote::RemoteConnState::Error || st == remote::RemoteConnState::NotFound) dot_br = br_err.Get();
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(r.right - 16.0f, r.top + 20.0f), 4.0f, 4.0f), dot_br);

        const wchar_t* proto_tag = (rp.protocol == remote::RemoteProtocol::Sftp)
            ? L"SFTP" : (rp.protocol == remote::RemoteProtocol::Smb ? L"SMB" : L"WebDAV");
        const std::wstring sub = std::wstring(proto_tag) + L" · " + rp.endpoint;
        draw_text(sub, {r.left + 14.0f, r.top + 36.0f, r.right - 12.0f, r.bottom - 8.0f},
                  fmt_small_.Get(), br_muted.Get());
    };

    {
        draw_text(L"网络位置 / 远端存储", {x, y, x + cw, y + 24.0f}, fmt_title_.Get(), br_text.Get());
        y += 34.0f;

        home_slot_rects_[2].clear();
        const int total_rem_cards = static_cast<int>(remotes_.size()) + 1;
        for (int i = 0; i < total_rem_cards; ++i) {
            const int col = i % d_cols;
            const int row = i / d_cols;
            const ui::RectF base_r{x + col * (dw + gap), y + row * 78.0f,
                                   x + col * (dw + gap) + dw, y + row * 78.0f + 66.0f};

            if (i == static_cast<int>(remotes_.size())) {
                if (base_r.bottom >= b.top && base_r.top <= b.bottom) {
                    const bool hov = push_hit(base_r, HitKind::SidebarRemoteAdd, 0);
                    dc->FillRoundedRectangle(ToRounded(base_r, 10.0f), hov ? br_hover.Get() : br_card.Get());
                    dc->DrawRoundedRectangle(ToRounded(base_r, 10.0f), br_border.Get(), 0.8f);
                    draw_text(L"+ 添加网络位置（WebDAV / SFTP / SMB）",
                              {base_r.left + 12.0f, base_r.top, base_r.right - 12.0f, base_r.bottom},
                              fmt_center_.Get(), hov ? br_accent.Get() : br_muted.Get());
                }
                break;
            }
            home_slot_rects_[2].push_back(base_r);
            if (home_drag_active_ && home_drag_group_ == 3 && i == home_drag_src_slot_) continue;
            float dx = 0.0f, dy = 0.0f;
            if (home_drag_active_ && home_drag_group_ == 3 && i < static_cast<int>(home_shift_x_.size())) {
                dx = home_shift_x_[static_cast<size_t>(i)].value;
                dy = home_shift_y_[static_cast<size_t>(i)].value;
            }
            const ui::RectF r = offset_rect(base_r, dx, dy);
            if (r.bottom >= b.top && r.top <= b.bottom) draw_remote_card(i, r, false);
        }
    }

    // Draw floating dragged Home card last on top of all others
    if (home_drag_active_ && home_drag_group_ >= 1 && home_drag_group_ <= 3) {
        const auto& slots = home_slot_rects_[home_drag_group_ - 1];
        if (home_drag_src_slot_ >= 0 && home_drag_src_slot_ < static_cast<int>(slots.size())) {
            const ui::RectF& src_r = slots[static_cast<size_t>(home_drag_src_slot_)];
            const float fl_l = home_drag_cur_x_ - home_drag_grab_dx_;
            const float fl_t = home_drag_cur_y_ - home_drag_grab_dy_;
            const ui::RectF fl_r{fl_l - 2.0f, fl_t - 2.0f, fl_l + src_r.Width() + 2.0f, fl_t + src_r.Height() + 2.0f};
            if (home_drag_group_ == 1 && home_drag_src_slot_ + 1 < static_cast<int>(places.size())) {
                draw_place_card(home_drag_src_slot_ + 1, fl_r, true);
            } else if (home_drag_group_ == 2 && home_drag_src_slot_ < static_cast<int>(drives.size())) {
                draw_drive_card(home_drag_src_slot_, fl_r, true);
            } else if (home_drag_group_ == 3 && home_drag_src_slot_ < static_cast<int>(remotes_.size())) {
                draw_remote_card(home_drag_src_slot_, fl_r, true);
            }
        }
    }
    dc->PopAxisAlignedClip();
}

void BlinkWindow::RenderPane(ID2D1DeviceContext* dc, int pane_idx, const ui::RectF& b, bool is_focused_pane) {
    auto& ws = tabs_[static_cast<size_t>(active_tab_)];
    auto& pane = ws.panes[pane_idx];

    auto br_card = host_.CreateBrush(palette_.card_bg);
    auto br_hover = host_.CreateBrush(palette_.card_hover);
    auto br_border = host_.CreateBrush(is_focused_pane && ws.split_mode ? palette_.accent : palette_.border);
    auto br_text = host_.CreateBrush(palette_.text_primary);
    auto br_muted = host_.CreateBrush(palette_.text_secondary);
    auto br_accent = host_.CreateBrush(palette_.accent);
    auto br_sel = host_.CreateBrush(palette_.accent_subtle);

    // Open, airy workspace canvas in single-pane mode; crisp active border only in dual-pane split mode
    if (ws.split_mode) {
        dc->FillRoundedRectangle(ToRounded(b, 10.0f), br_card.Get());
        dc->DrawRoundedRectangle(ToRounded(b, 10.0f), br_border.Get(), is_focused_pane ? 1.4f : 0.8f);
    } else if (!pane.current_path.empty() || pane.is_search_view) {
        dc->FillRoundedRectangle(ToRounded(b, 10.0f), br_card.Get());
    }

    hits_.push_back({b, HitKind::PaneActivate, pane_idx, 0});

    const uint64_t vp_owner_id = ThumbnailViewportOwnerId(pane_idx);
    if (pane.current_path.empty() && !pane.is_search_view) {
        ui::InvalidateThumbnailViewportOwner(vp_owner_id);
        pane.viewport_rect = b;
        pane.max_scroll = 0.0f;
        RenderHomeView(dc, pane_idx, b);
        return;
    }

    auto draw_text = [&](const std::wstring& s, const ui::RectF& r, IDWriteTextFormat* f, ID2D1Brush* br) {
        dc->DrawTextW(s.c_str(), static_cast<UINT32>(s.size()), f, ToD2D(r), br,
                      D2D1_DRAW_TEXT_OPTIONS_CLIP);
    };

    float content_top = b.top + 6.0f;
    const bool show_cols = (pane.view_mode == core::ViewMode::Details);

    // Dynamic resizable columns (Explorer style): leaves clean right-side blank space for right-click!
    struct ActiveCol {
        int col_idx; // 0=Name, 1=Modified, 2=Type, 3=Size, 4=Created, 5=Ext, 6=Attrs
        const wchar_t* title;
        core::SortField sort_field;
        bool sortable;
        bool right_align;
        float l;
        float r;
    };
    std::vector<ActiveCol> active_cols;
    float cx_col = b.left + 8.0f;
    auto add_col = [&](int idx, const wchar_t* title, core::SortField sf, bool sortable, bool ralign) {
        const float l = cx_col;
        const float r = l + col_widths_[idx];
        active_cols.push_back({idx, title, sf, sortable, ralign, l, r});
        cx_col = r;
    };
    add_col(0, L"名称", core::SortField::Name, true, false);
    const uint32_t cmask = settings_.detail_columns_mask;
    if (pane.is_search_view) {
        add_col(1, L"所在路径", core::SortField::Modified, false, false);
        add_col(3, L"大小", core::SortField::Size, true, true);
    } else if (pane.IsRecycleBin()) {
        add_col(1, L"原位置", core::SortField::Type, true, false);
        add_col(2, L"删除时间", core::SortField::Modified, true, false);
        add_col(3, L"大小", core::SortField::Size, true, true);
    } else {
        if (cmask & (1u << 0)) add_col(1, L"修改日期", core::SortField::Modified, true, false);
        if (cmask & (1u << 1)) add_col(2, L"类型", core::SortField::Type, true, false);
        if (cmask & (1u << 2)) add_col(3, L"大小", core::SortField::Size, true, true);
        if (cmask & (1u << 3)) add_col(4, L"创建时间", core::SortField::Modified, false, false);
        if (cmask & (1u << 4)) add_col(5, L"扩展名", core::SortField::Type, true, false);
        if (cmask & (1u << 5)) add_col(6, L"属性", core::SortField::Name, false, false);
    }
    const float col0_r = active_cols[0].r;
    const float cols_right = std::min(b.right - 14.0f, cx_col);

    if (show_cols) {
        const float hdr_h = 30.0f;
        const ui::RectF hr{b.left + 6.0f, content_top, b.right - 6.0f, content_top + hdr_h};
        hits_.push_back({hr, HitKind::ColHeaderBar, pane_idx, 0});
        dc->PushAxisAlignedClip(ToD2D(hr), D2D1_ANTIALIAS_MODE_ALIASED);

        for (const auto& col : active_cols) {
            if (col.l >= b.right - 16.0f) break;
            const float cr_r = std::min(col.r, b.right - 12.0f);
            const ui::RectF cr{col.l, hr.top, cr_r, hr.bottom};
            const int idx = static_cast<int>(hits_.size());
            if (col.sortable) {
                hits_.push_back({cr, HitKind::SortHeader, static_cast<int>(col.sort_field), pane_idx});
            }
            if (col.sortable && idx == hovered_hit_) dc->FillRoundedRectangle(ToRounded(cr, 5.0f), br_hover.Get());
            std::wstring lbl = col.title;
            if (col.sortable && pane.sort_field == col.sort_field && col.col_idx <= 3) {
                lbl += pane.sort_asc ? L" ▲" : L" ▼";
            }
            draw_text(lbl, {cr.left + (col.col_idx == 0 ? 28.0f : 8.0f), cr.top, cr.right - 8.0f, cr.bottom},
                      col.right_align ? fmt_right_.Get() : fmt_small_.Get(),
                      (col.sortable && pane.sort_field == col.sort_field && col.col_idx <= 3) ? br_accent.Get() : br_muted.Get());

            if (col.r < b.right - 10.0f) {
                dc->DrawLine(D2D1::Point2F(col.r, hr.top + 6.0f),
                             D2D1::Point2F(col.r, hr.bottom - 6.0f), br_border.Get(), 1.0f);
                hits_.push_back({{col.r - 5.0f, hr.top, col.r + 5.0f, hr.bottom}, HitKind::ColResizeGrip, col.col_idx, pane_idx});
            }
        }

        dc->PopAxisAlignedClip();
        dc->DrawLine(D2D1::Point2F(b.left + 10.0f, hr.bottom),
                     D2D1::Point2F(b.right - 10.0f, hr.bottom), br_border.Get(), 1.0f);
        content_top = hr.bottom + 4.0f;
    }

    const ui::RectF vp{b.left + 6.0f, content_top, b.right - 12.0f, b.bottom - 6.0f};
    pane.viewport_rect = vp;
    const float vp_h = std::max(1.0f, vp.Height());

    if (pane.is_loading) {
        ui::InvalidateThumbnailViewportOwner(vp_owner_id);
        draw_text(L"正在加载目录...", vp, fmt_center_.Get(), br_muted.Get());
        return;
    }
    if (!pane.error_message.empty()) {
        ui::InvalidateThumbnailViewportOwner(vp_owner_id);
        draw_text(L"无法打开目录：" + pane.error_message, vp, fmt_center_.Get(), br_muted.Get());
        return;
    }
    if (pane.visible_indices.empty() && pane.groups.empty()) {
        ui::InvalidateThumbnailViewportOwner(vp_owner_id);
        const wchar_t* empty_lbl = !pane.filter_text.empty()
            ? L"没有匹配筛选条件的文件"
            : (pane.IsRecycleBin() ? L"回收站为空" : L"此文件夹为空");
        draw_text(empty_lbl, vp, fmt_center_.Get(), br_muted.Get());
        return;
    }

    // Strict two-phase viewport epoch guard: stamps strictly visible items (tier 0) in top-to-bottom
    // reading order and atomically commits on scope exit so scrolled-past jobs evict/abort in 0 ms!
    ui::ScopedThumbnailViewportPass thumb_vp_pass(vp_owner_id);
    const auto is_in_visible_vp = [&](const ui::RectF& r) noexcept -> bool {
        return (r.bottom > vp.top + 0.5f) && (r.top < vp.bottom - 0.5f) &&
               (r.right > vp.left + 0.5f) && (r.left < vp.right - 0.5f);
    };

    // Universal viewport hit-box clipper: guarantees partially scrolled items & headers in ANY view
    // (Grid, PhotoWall, Details, Compact) NEVER spill hit rects into the Tab Bar, Toolbar, or Status Bar!
    auto push_vp_hit = [&](const ui::RectF& r, HitKind k, int p) -> int {
        ui::RectF clipped{};
        if (!ui::ClipRectToViewport(r, vp, clipped)) return -1;
        const int idx = static_cast<int>(hits_.size());
        hits_.push_back({clipped, k, p, pane_idx});
        return idx;
    };

    auto folder_preset_for = [&](const core::FileEntry& e) -> std::wstring {
        if (!e.is_directory || settings_.theme.folder_icons.empty()) return {};
        const std::wstring key = core::ToLowerFast(core::JoinPath(pane.current_path, e.name));
        auto it = settings_.theme.folder_icons.find(key);
        return (it != settings_.theme.folder_icons.end()) ? it->second : std::wstring{};
    };

    const size_t total = pane.visible_indices.size();
    pane.vis_item_top.assign(total, 0.0f);
    pane.vis_item_height.assign(total, 0.0f);

    dc->PushAxisAlignedClip(ToD2D(vp), D2D1_ANTIALIAS_MODE_ALIASED);
    bool has_deferred_inline_edit = false;
    ui::RectF deferred_inline_edit_rc{};

    const float zoom = std::clamp(settings_.view_zoom, 0.75f, 1.60f);
    const bool has_groups = !pane.groups.empty();
    const float group_hdr_h = std::clamp(30.0f * zoom, 26.0f, 40.0f);

    std::unordered_map<std::wstring, std::pair<uint64_t, uint64_t>> other_map;
    const auto& other_pane = tabs_[static_cast<size_t>(active_tab_)].panes[1 - pane_idx];
    const bool do_compare = compare_mode_ && tabs_[static_cast<size_t>(active_tab_)].split_mode &&
                            !pane.is_search_view && (!pane.current_path.empty() || pane.IsRemote()) &&
                            !other_pane.is_search_view && (!other_pane.current_path.empty() || other_pane.IsRemote());
    if (do_compare) {
        other_map.reserve(other_pane.entries.size());
        for (const auto& oe : other_pane.entries) {
            other_map[oe.name_lower] = {oe.modified_ft, oe.size_bytes};
        }
    }
    auto br_diff_only  = host_.CreateBrush({0.18f, 0.78f, 0.48f, palette_.is_dark ? 0.22f : 0.18f});
    auto br_diff_newer = host_.CreateBrush({0.25f, 0.62f, 1.00f, palette_.is_dark ? 0.22f : 0.18f});
    auto br_diff_older = host_.CreateBrush({0.98f, 0.68f, 0.18f, palette_.is_dark ? 0.22f : 0.18f});
    auto br_saved_bg   = host_.CreateBrush({0.12f, 0.74f, 0.44f, 0.96f});
    auto br_saved_fg   = host_.CreateBrush({1.0f, 1.0f, 1.0f, 0.98f});
    auto br_size_bar_dir = host_.CreateBrush({palette_.accent.r, palette_.accent.g, palette_.accent.b,
                                              palette_.is_dark ? 0.20f : 0.16f});
    auto br_size_bar_file = host_.CreateBrush({palette_.accent.r, palette_.accent.g, palette_.accent.b,
                                               palette_.is_dark ? 0.12f : 0.10f});
    auto br_grp_line = host_.CreateBrush({palette_.border.r, palette_.border.g, palette_.border.b,
                                          palette_.is_dark ? 0.72f : 0.85f});

    auto draw_saved_badge = [&](float cx_b, float cy_b, float radius) {
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx_b, cy_b), radius, radius), br_saved_bg.Get());
        const float sw = std::max(1.15f, radius * 0.26f);
        dc->DrawLine(D2D1::Point2F(cx_b - radius * 0.44f, cy_b + radius * 0.02f),
                     D2D1::Point2F(cx_b - radius * 0.10f, cy_b + radius * 0.36f), br_saved_fg.Get(), sw);
        dc->DrawLine(D2D1::Point2F(cx_b - radius * 0.12f, cy_b + radius * 0.36f),
                     D2D1::Point2F(cx_b + radius * 0.48f, cy_b - radius * 0.34f), br_saved_fg.Get(), sw);
    };

    // Crisp Explorer-style collapsible group header renderer (shared across Details, Compact, Grid & PhotoWall!)
    auto draw_group_header = [&](int g_idx, float screen_y, float right_limit) {
        const auto& grp = pane.groups[static_cast<size_t>(g_idx)];
        const ui::RectF hr{vp.left + 2.0f, screen_y + 1.0f, std::max(vp.left + 120.0f, right_limit), screen_y + group_hdr_h - 1.0f};
        if (hr.bottom < vp.top || hr.top > vp.bottom) return;

        const bool all_sel = pane.IsGroupFullySelected(g_idx);
        const ui::RectF sel_btn{hr.right - 64.0f, hr.top + 3.0f, hr.right - 6.0f, hr.bottom - 3.0f};
        const int h_hdr = push_vp_hit(hr, HitKind::GroupHeaderToggle, g_idx);
        int h_sel = -1;
        if (!grp.collapsed && grp.vis_count > 0 && hr.Width() > 210.0f) {
            h_sel = push_vp_hit(sel_btn, HitKind::GroupHeaderSelect, g_idx);
        }
        const bool hov_hdr = (h_hdr >= 0 && h_hdr == hovered_hit_);
        const bool hov_sel = (h_sel >= 0 && h_sel == hovered_hit_);

        if (hov_hdr && !hov_sel) {
            dc->FillRoundedRectangle(ToRounded(hr, 6.0f), br_hover.Get());
        }

        // Vector chevron (▾ expanded / ▸ collapsed)
        const float cx = hr.left + 13.0f;
        const float cy = (hr.top + hr.bottom) * 0.5f;
        ID2D1Brush* chev_br = (hov_hdr || !grp.collapsed) ? br_accent.Get() : br_muted.Get();
        if (grp.collapsed) {
            dc->DrawLine(D2D1::Point2F(cx - 1.8f, cy - 3.8f), D2D1::Point2F(cx + 2.4f, cy), chev_br, 1.55f);
            dc->DrawLine(D2D1::Point2F(cx + 2.4f, cy), D2D1::Point2F(cx - 1.8f, cy + 3.8f), chev_br, 1.55f);
        } else {
            dc->DrawLine(D2D1::Point2F(cx - 3.8f, cy - 1.6f), D2D1::Point2F(cx, cy + 2.4f), chev_br, 1.55f);
            dc->DrawLine(D2D1::Point2F(cx, cy + 2.4f), D2D1::Point2F(cx + 3.8f, cy - 1.6f), chev_br, 1.55f);
        }

        std::wstring title = grp.label + L" (" + std::to_wstring(grp.total_count) + L")";
        if (grp.total_bytes > 0) {
            title += L"  ·  " + core::FormatFileSize(grp.total_bytes);
        }
        float est_txt_w = 14.0f;
        for (wchar_t ch : title) est_txt_w += (ch > 127) ? 13.2f : 7.4f;
        const float txt_l = hr.left + 26.0f;
        const float max_txt_r = (h_sel >= 0) ? (sel_btn.left - 10.0f) : (hr.right - 10.0f);
        const float txt_r = std::min(max_txt_r, txt_l + est_txt_w);

        draw_text(title, {txt_l, hr.top, std::max(txt_l + 40.0f, max_txt_r), hr.bottom},
                  fmt_body_bold_.Get(), grp.collapsed ? br_muted.Get() : br_accent.Get());

        // Subtle Explorer horizontal group separator hairline
        const float line_l = txt_r + 8.0f;
        const float line_r = (h_sel >= 0 && (hov_hdr || hov_sel || all_sel)) ? (sel_btn.left - 8.0f) : (hr.right - 8.0f);
        if (line_r > line_l + 16.0f) {
            dc->DrawLine(D2D1::Point2F(line_l, cy + 0.5f), D2D1::Point2F(line_r, cy + 0.5f),
                         br_grp_line.Get(), 1.0f);
        }

        if (h_sel >= 0 && (hov_hdr || hov_sel || all_sel)) {
            dc->FillRoundedRectangle(ToRounded(sel_btn, 5.0f),
                                     (all_sel || hov_sel) ? br_sel.Get() : br_hover.Get());
            draw_text(all_sel ? L"已全选" : L"选整组", sel_btn, fmt_center_.Get(),
                      (all_sel || hov_sel) ? br_accent.Get() : br_muted.Get());
        }
    };

    const bool has_located_set = !pane.located_names_lower.empty();
    const uint64_t loc_elapsed_ms = (has_located_set && pane.locate_anim_start_ms > 0)
        ? (GetTickCount64() - pane.locate_anim_start_ms)
        : 999999ULL;
    float loc_scale = 1.0f;
    if (loc_elapsed_ms < 200) {
        const float t = static_cast<float>(loc_elapsed_ms) / 200.0f;
        loc_scale = 0.35f + 0.85f * (1.0f - (1.0f - t) * (1.0f - t));
    } else if (loc_elapsed_ms < 340) {
        const float t = static_cast<float>(loc_elapsed_ms - 200) / 140.0f;
        loc_scale = 1.20f - 0.20f * t;
    }
    const bool loc_pulsing = (loc_elapsed_ms < 2600);
    const float loc_pulse_phase = loc_pulsing
        ? std::fmod(static_cast<float>(loc_elapsed_ms) / 880.0f, 1.0f)
        : 0.0f;

    auto br_loc_fill   = host_.CreateBrush({1.00f, 0.40f, 0.10f, 0.98f});
    auto br_loc_gold   = host_.CreateBrush({1.00f, 0.65f, 0.12f, 0.96f});
    auto br_loc_bg     = host_.CreateBrush({1.00f, 0.64f, 0.12f, palette_.is_dark ? 0.22f : 0.17f});
    auto br_loc_shadow = host_.CreateBrush({0.0f, 0.0f, 0.0f, 0.34f});
    auto br_loc_white  = host_.CreateBrush({1.0f, 1.0f, 1.0f, 0.98f});
    auto br_loc_pulse  = host_.CreateBrush({1.00f, 0.56f, 0.12f, loc_pulsing ? (0.76f * (1.0f - loc_pulse_phase)) : 0.0f});

    auto is_entry_located = [&](const core::FileEntry& e) -> bool {
        return has_located_set && (pane.located_names_lower.find(e.name_lower) != pane.located_names_lower.end());
    };

    auto draw_locate_badge = [&](float cx_b, float cy_b, float base_radius) {
        const float r = base_radius * loc_scale;
        if (loc_pulsing) {
            const float pr = base_radius * (1.05f + 1.25f * loc_pulse_phase);
            dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx_b, cy_b), pr, pr),
                            br_loc_pulse.Get(), std::max(1.2f, base_radius * 0.24f));
        }
        if (locate_badge_bmp_) {
            const auto px = locate_badge_bmp_->GetPixelSize();
            const float max_half = r * 1.45f;
            float hw = max_half, hh = max_half;
            if (px.width > 0 && px.height > 0) {
                if (px.width >= px.height) {
                    hh = max_half * (static_cast<float>(px.height) / static_cast<float>(px.width));
                } else {
                    hw = max_half * (static_cast<float>(px.width) / static_cast<float>(px.height));
                }
            }
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx_b, cy_b + 1.0f), max_half * 0.88f, max_half * 0.88f),
                            br_loc_shadow.Get());
            dc->DrawBitmap(locate_badge_bmp_.Get(),
                           D2D1::RectF(cx_b - hw, cy_b - hh, cx_b + hw, cy_b + hh),
                           1.0f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
            return;
        }
        // Built-in HD high-contrast glowing target/locator pin badge
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx_b, cy_b + 1.1f), r + 0.6f, r + 0.6f), br_loc_shadow.Get());
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx_b, cy_b), r, r), br_loc_fill.Get());
        dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx_b, cy_b), r, r), br_loc_white.Get(), std::max(1.1f, r * 0.18f));
        const float sw = std::max(1.0f, r * 0.16f);
        dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx_b, cy_b), r * 0.46f, r * 0.46f), br_loc_white.Get(), sw);
        dc->DrawLine(D2D1::Point2F(cx_b, cy_b - r * 0.74f), D2D1::Point2F(cx_b, cy_b - r * 0.30f), br_loc_white.Get(), sw);
        dc->DrawLine(D2D1::Point2F(cx_b, cy_b + r * 0.30f), D2D1::Point2F(cx_b, cy_b + r * 0.74f), br_loc_white.Get(), sw);
        dc->DrawLine(D2D1::Point2F(cx_b - r * 0.74f, cy_b), D2D1::Point2F(cx_b - r * 0.30f, cy_b), br_loc_white.Get(), sw);
        dc->DrawLine(D2D1::Point2F(cx_b + r * 0.30f, cy_b), D2D1::Point2F(cx_b + r * 0.74f, cy_b), br_loc_white.Get(), sw);
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx_b, cy_b), std::max(0.9f, r * 0.17f), std::max(0.9f, r * 0.17f)),
                        br_loc_white.Get());
    };

    if (pane.view_mode == core::ViewMode::PhotoWall) {
        const float gap = 8.0f;
        const float target_h = std::clamp(168.0f * zoom, 100.0f, 280.0f);
        const float avail_w = std::max(120.0f, vp.Width() - 24.0f);
        const int total_i = static_cast<int>(total);

        struct WallRow { int start_vi; int end_vi; float y; float h; };
        std::vector<WallRow> rows;
        std::vector<float> grp_hdr_y(pane.groups.size(), 0.0f);
        std::vector<float> ratios(total, 1.0f);
        for (int vi = 0; vi < total_i; ++vi) {
            const auto& e = pane.entries[pane.visible_indices[static_cast<size_t>(vi)]];
            if (!e.is_directory && (e.category == core::FileCategory::Image || e.category == core::FileCategory::Video)) {
                const std::wstring fp = pane.FullPathAtVisible(vi);
                const std::wstring ar_key = IsPaneRemote(pane)
                    ? (L"rem:" + BuildEntryThumbCacheKey(pane.remote_idx, fp, e.size_bytes, e.modified_ft))
                    : fp;
                ratios[static_cast<size_t>(vi)] = ui::GetCachedMediaAspectRatio(ar_key);
            } else {
                ratios[static_cast<size_t>(vi)] = 1.05f;
            }
        }

        auto append_wall_rows = [&](int range_begin, int range_end, float& cur_y) {
            int idx = range_begin;
            while (idx < range_end) {
                int row_start = idx;
                float sum_ratio = 0.0f;
                while (idx < range_end) {
                    const float r = ratios[static_cast<size_t>(idx)];
                    const int cnt = idx - row_start + 1;
                    const float est_w = (sum_ratio + r) * target_h + static_cast<float>(cnt - 1) * gap;
                    sum_ratio += r;
                    ++idx;
                    if (est_w >= avail_w) break;
                }
                const int cnt = idx - row_start;
                const bool is_last = (idx == range_end);
                float row_h = target_h;
                if (!is_last && sum_ratio > 0.01f) {
                    row_h = std::clamp((avail_w - static_cast<float>(cnt - 1) * gap) / sum_ratio,
                                       target_h * 0.65f, target_h * 1.45f);
                }
                for (int k = row_start; k < idx; ++k) {
                    pane.vis_item_top[static_cast<size_t>(k)] = cur_y;
                    pane.vis_item_height[static_cast<size_t>(k)] = row_h;
                }
                rows.push_back({row_start, idx, cur_y, row_h});
                cur_y += row_h + gap;
            }
        };

        float cur_y = 6.0f;
        if (!has_groups) {
            append_wall_rows(0, total_i, cur_y);
        } else {
            for (size_t g = 0; g < pane.groups.size(); ++g) {
                const auto& grp = pane.groups[g];
                grp_hdr_y[g] = cur_y;
                cur_y += group_hdr_h + 4.0f;
                if (!grp.collapsed && grp.vis_count > 0) {
                    append_wall_rows(grp.first_vis_idx, grp.first_vis_idx + grp.vis_count, cur_y);
                    cur_y += 6.0f;
                } else {
                    cur_y += 4.0f;
                }
            }
        }

        const float content_h = cur_y + 48.0f;
        pane.max_scroll = std::max(0.0f, content_h - vp_h);
        if (pane.pending_center_row >= 0 && pane.pending_center_row < total_i) {
            const float it_y = pane.vis_item_top[static_cast<size_t>(pane.pending_center_row)];
            const float it_h = pane.vis_item_height[static_cast<size_t>(pane.pending_center_row)];
            const float ideal = std::clamp(it_y + it_h * 0.5f - vp_h * 0.5f, 0.0f, pane.max_scroll);
            pane.scroll_y.Snap(ideal);
            pane.pending_center_row = -1;
        }
        const float scroll = std::clamp(pane.scroll_y.value, 0.0f, pane.max_scroll);

        if (has_groups) {
            for (size_t g = 0; g < pane.groups.size(); ++g) {
                const float hy = grp_hdr_y[g];
                if (hy + group_hdr_h < scroll - 10.0f) continue;
                if (hy > scroll + vp_h + 10.0f) break;
                draw_group_header(static_cast<int>(g), vp.top + hy - scroll, vp.right - 6.0f);
            }
        }

        auto br_cap_bg = host_.CreateBrush({0.04f, 0.05f, 0.07f, 0.72f});
        auto br_white = host_.CreateBrush({1.0f, 1.0f, 1.0f, 0.96f});

        for (const auto& row : rows) {
            if (row.y + row.h < scroll - 20.0f) continue;
            if (row.y > scroll + vp_h + 20.0f) break;

            float cx = vp.left + 8.0f;
            const float cy = vp.top + row.y - scroll;
            for (int vi = row.start_vi; vi < row.end_vi; ++vi) {
                const auto& e = pane.entries[pane.visible_indices[static_cast<size_t>(vi)]];
                const float cw = std::max(56.0f, row.h * ratios[static_cast<size_t>(vi)]);
                const ui::RectF cr{cx, cy, cx + cw, cy + row.h};
                cx += cw + gap;
                if (!is_in_visible_vp(cr)) continue;

                const int hidx = push_vp_hit(cr, HitKind::FileItem, vi);
                const bool sel = pane.selected[static_cast<size_t>(vi)] != 0;
                const bool hov = (hidx >= 0 && hidx == hovered_hit_);

                const std::wstring full_path = pane.FullPathAtVisible(vi);
                if (!TryDrawEntryThumbnail(dc, cr, full_path, e.name, e.category,
                                           e.size_bytes, e.is_cloud_offline, 8.0f, pane.remote_idx, e.modified_ft)) {
                    dc->FillRoundedRectangle(ToRounded(cr, 8.0f), sel ? br_sel.Get() : br_hover.Get());
                    const float ic_s = std::clamp(row.h * 0.42f, 32.0f, 68.0f);
                    const float ic_l = (cr.left + cr.right - ic_s) * 0.5f;
                    const float ic_t = cr.top + (row.h - 24.0f - ic_s) * 0.5f;
                    const std::wstring icon_path = IsPaneRemote(pane)
                        ? (L"remote://" + std::to_wstring(pane.remote_idx) + L"|" + full_path)
                        : full_path;
                    ui::DrawSystemFileIcon(dc, {ic_l, ic_t, ic_l + ic_s, ic_t + ic_s},
                                           icon_path, e.extension, e.category,
                                           e.is_directory, e.is_reparse, e.is_cloud_offline,
                                           IsPaneRemote(pane), palette_.is_dark, folder_preset_for(e));
                }
                if (IsEditingPaneRow(pane_idx, vi)) {
                    has_deferred_inline_edit = true;
                    deferred_inline_edit_rc = ComputePhotoWallInlineEditRect(cr, vp);
                } else if (sel || hov || e.is_directory ||
                           (e.category != core::FileCategory::Image && e.category != core::FileCategory::Video)) {
                    const ui::RectF cap_r{cr.left + 4.0f, cr.bottom - 24.0f, cr.right - 4.0f, cr.bottom - 4.0f};
                    dc->FillRoundedRectangle(ToRounded(cap_r, 5.0f), br_cap_bg.Get());
                    draw_text(e.name, {cap_r.left + 6.0f, cap_r.top, cap_r.right - 6.0f, cap_r.bottom},
                              fmt_small_.Get(), br_white.Get());
                }
                const bool located = is_entry_located(e);
                if (IsPaneRemote(pane) && e.is_saved_locally && !e.is_directory) {
                    draw_saved_badge(located ? (cr.right - 34.0f) : (cr.right - 12.0f), cr.top + 13.0f, 7.2f);
                }
                if (located) {
                    dc->DrawRoundedRectangle(ToRounded(cr, 8.0f), br_loc_gold.Get(), 2.6f);
                    draw_locate_badge(cr.right - 13.5f, cr.top + 13.5f, 9.8f);
                } else if (sel || vi == pane.focused_row) {
                    dc->DrawRoundedRectangle(ToRounded(cr, 8.0f), br_accent.Get(), sel ? 2.2f : 1.2f);
                }
            }
        }
    } else if (pane.view_mode == core::ViewMode::Grid) {
        const float cell_w = 114.0f * zoom;
        const float cell_h = 98.0f * zoom;
        const int cols = std::max(1, static_cast<int>(vp.Width() / cell_w));

        auto draw_grid_cell = [&](int vi, int c, float row_screen_y) {
            const ui::RectF cr{vp.left + c * cell_w + 4.0f, row_screen_y + 4.0f,
                               vp.left + (c + 1) * cell_w - 4.0f, row_screen_y + cell_h - 4.0f};
            if (!is_in_visible_vp(cr)) return;
            const auto& e = pane.entries[pane.visible_indices[static_cast<size_t>(vi)]];
            const int hidx = push_vp_hit(cr, HitKind::FileItem, vi);
            const bool sel = pane.selected[static_cast<size_t>(vi)] != 0;
            const bool hov = (hidx >= 0 && hidx == hovered_hit_);
            const bool located = is_entry_located(e);
            if (located) dc->FillRoundedRectangle(ToRounded(cr, 8.0f), br_loc_bg.Get());
            else if (sel) dc->FillRoundedRectangle(ToRounded(cr, 8.0f), br_sel.Get());
            else if (hov) dc->FillRoundedRectangle(ToRounded(cr, 8.0f), br_hover.Get());
            if (located) dc->DrawRoundedRectangle(ToRounded(cr, 8.0f), br_loc_gold.Get(), 1.9f);
            else if (vi == pane.focused_row) dc->DrawRoundedRectangle(ToRounded(cr, 8.0f), br_accent.Get(), 1.0f);

            const std::wstring full_path = pane.FullPathAtVisible(vi);
            const float thumb_b = cr.top + (cell_h - 42.0f);
            const ui::RectF thumb_rc{cr.left + 8.0f, cr.top + 6.0f, cr.right - 8.0f, thumb_b};
            ui::RectF visual_icon_rc = thumb_rc;
            if (!TryDrawEntryThumbnail(dc, thumb_rc, full_path, e.name, e.category,
                                       e.size_bytes, e.is_cloud_offline, 6.0f, pane.remote_idx, e.modified_ft)) {
                const float ic_s = std::clamp(46.0f * zoom, 32.0f, 76.0f);
                const float ic_l = (cr.left + cr.right - ic_s) * 0.5f;
                const float ic_t = cr.top + std::max(4.0f, (thumb_b - cr.top - ic_s) * 0.5f);
                visual_icon_rc = {ic_l, ic_t, ic_l + ic_s, ic_t + ic_s};
                const std::wstring icon_path = IsPaneRemote(pane)
                    ? (L"remote://" + std::to_wstring(pane.remote_idx) + L"|" + full_path)
                    : full_path;
                ui::DrawSystemFileIcon(dc, visual_icon_rc,
                                       icon_path, e.extension, e.category,
                                       e.is_directory, e.is_reparse, e.is_cloud_offline,
                                       IsPaneRemote(pane), palette_.is_dark, folder_preset_for(e));
            }
            if (IsPaneRemote(pane) && e.is_saved_locally && !e.is_directory) {
                draw_saved_badge(thumb_rc.right - 6.0f, thumb_rc.bottom - 6.0f, 6.2f);
            }
            if (located) {
                draw_locate_badge(visual_icon_rc.right - 1.5f,
                                  visual_icon_rc.top + 3.5f,
                                  std::clamp(8.4f * zoom, 6.8f, 12.2f));
            }
            if (IsEditingPaneRow(pane_idx, vi)) {
                has_deferred_inline_edit = true;
                deferred_inline_edit_rc = ComputeGridInlineEditRect(cr, thumb_b, vp);
            } else {
                draw_text(e.name, {cr.left + 4.0f, thumb_b + 2.0f, cr.right - 4.0f, cr.bottom - 4.0f},
                          fmt_center_.Get(), br_text.Get());
            }
        };

        if (!has_groups) {
            const int total_rows = static_cast<int>((total + static_cast<size_t>(cols) - 1) / static_cast<size_t>(cols));
            for (size_t vi = 0; vi < total; ++vi) {
                pane.vis_item_top[vi] = static_cast<float>(static_cast<int>(vi) / cols) * cell_h;
                pane.vis_item_height[vi] = cell_h;
            }
            const float content_h = static_cast<float>(total_rows) * cell_h + 48.0f;
            pane.max_scroll = std::max(0.0f, content_h - vp_h);
            if (pane.pending_center_row >= 0 && pane.pending_center_row < static_cast<int>(total)) {
                const int target_r = pane.pending_center_row / cols;
                const float ideal = std::clamp(static_cast<float>(target_r) * cell_h + cell_h * 0.5f - vp_h * 0.5f,
                                               0.0f, pane.max_scroll);
                pane.scroll_y.Snap(ideal);
                pane.pending_center_row = -1;
            }
            const float sy = std::clamp(pane.scroll_y.value, 0.0f, pane.max_scroll);

            const int r0 = std::max(0, static_cast<int>(sy / cell_h));
            const int r1 = std::min(total_rows - 1, static_cast<int>((sy + vp_h) / cell_h) + 1);
            for (int r = r0; r <= r1; ++r) {
                const float row_sy = vp.top + static_cast<float>(r) * cell_h - sy;
                for (int c = 0; c < cols; ++c) {
                    const int vi = r * cols + c;
                    if (vi >= static_cast<int>(total)) break;
                    draw_grid_cell(vi, c, row_sy);
                }
            }
        } else {
            struct GridGrpLayout {
                float hdr_y = 0.0f;
                float cells_y = 0.0f;
                int rows = 0;
                float bottom_y = 0.0f;
            };
            std::vector<GridGrpLayout> glayout(pane.groups.size());
            float cur_y = 2.0f;
            for (size_t g = 0; g < pane.groups.size(); ++g) {
                const auto& grp = pane.groups[g];
                const int grows = (grp.collapsed || grp.vis_count <= 0)
                    ? 0
                    : ((grp.vis_count + cols - 1) / cols);
                glayout[g].hdr_y = cur_y;
                glayout[g].cells_y = cur_y + group_hdr_h + 2.0f;
                glayout[g].rows = grows;
                for (int local_i = 0; local_i < grp.vis_count; ++local_i) {
                    const size_t vi = static_cast<size_t>(grp.first_vis_idx + local_i);
                    if (vi < total) {
                        pane.vis_item_top[vi] = glayout[g].cells_y + static_cast<float>(local_i / cols) * cell_h;
                        pane.vis_item_height[vi] = cell_h;
                    }
                }
                cur_y = glayout[g].cells_y + static_cast<float>(grows) * cell_h + 8.0f;
                glayout[g].bottom_y = cur_y;
            }
            const float content_h = cur_y + 48.0f;
            pane.max_scroll = std::max(0.0f, content_h - vp_h);
            if (pane.pending_center_row >= 0 && pane.pending_center_row < static_cast<int>(total)) {
                const float it_y = pane.vis_item_top[static_cast<size_t>(pane.pending_center_row)];
                const float ideal = std::clamp(it_y + cell_h * 0.5f - vp_h * 0.5f, 0.0f, pane.max_scroll);
                pane.scroll_y.Snap(ideal);
                pane.pending_center_row = -1;
            }
            const float sy = std::clamp(pane.scroll_y.value, 0.0f, pane.max_scroll);

            for (size_t g = 0; g < pane.groups.size(); ++g) {
                const auto& grp = pane.groups[g];
                const auto& gl = glayout[g];
                if (gl.bottom_y < sy - 10.0f) continue;
                if (gl.hdr_y > sy + vp_h + 10.0f) break;

                draw_group_header(static_cast<int>(g), vp.top + gl.hdr_y - sy, vp.right - 4.0f);
                if (gl.rows > 0) {
                    const int r0 = std::max(0, static_cast<int>((sy - gl.cells_y) / cell_h));
                    const int r1 = std::min(gl.rows - 1, static_cast<int>((sy + vp_h - gl.cells_y) / cell_h) + 1);
                    for (int r = r0; r <= r1; ++r) {
                        const float row_sy = vp.top + gl.cells_y + static_cast<float>(r) * cell_h - sy;
                        for (int c = 0; c < cols; ++c) {
                            const int local_i = r * cols + c;
                            if (local_i >= grp.vis_count) break;
                            draw_grid_cell(grp.first_vis_idx + local_i, c, row_sy);
                        }
                    }
                }
            }
        }
    } else {
        const float row_h = ((pane.view_mode == core::ViewMode::Compact) ? 26.0f : 32.0f) * zoom;
        const float row_r = show_cols ? cols_right : (vp.right - 4.0f);

        auto draw_list_row = [&](int vi, float ry) {
            const ui::RectF rr{vp.left + 2.0f, ry + 1.0f, row_r, ry + row_h - 1.0f};
            if (!is_in_visible_vp(rr)) return;
            const auto& e = pane.entries[pane.visible_indices[static_cast<size_t>(vi)]];
            const int hidx = push_vp_hit(rr, HitKind::FileItem, vi);
            const bool hov = (hidx >= 0 && hidx == hovered_hit_);

            const bool sel = pane.selected[static_cast<size_t>(vi)] != 0;
            const wchar_t* diff_badge = nullptr;
            ID2D1SolidColorBrush* diff_br = nullptr;
            if (do_compare) {
                auto oit = other_map.find(e.name_lower);
                if (oit == other_map.end()) {
                    diff_badge = L"独有";
                    diff_br = br_diff_only.Get();
                } else if (!e.is_directory) {
                    // 2.0s tolerance bridges NTFS 100-ns FILETIME vs RFC 1123 / SFTP 1s / FAT 2s rounding
                    constexpr uint64_t kCompareTol100ns = 20000000ULL;
                    const uint64_t lhs_ft = e.modified_ft;
                    const uint64_t rhs_ft = oit->second.first;
                    const bool both_have_ft = (lhs_ft != 0 && rhs_ft != 0);
                    const uint64_t ft_diff = (lhs_ft > rhs_ft) ? (lhs_ft - rhs_ft) : (rhs_ft - lhs_ft);
                    const bool time_differs = both_have_ft && (ft_diff > kCompareTol100ns);
                    const bool size_differs = (e.size_bytes != oit->second.second);
                    if (time_differs || size_differs) {
                        const bool is_newer_or_larger = time_differs
                            ? (lhs_ft > rhs_ft)
                            : (e.size_bytes > oit->second.second);
                        diff_badge = time_differs
                            ? (is_newer_or_larger ? L"较新" : L"较旧")
                            : (is_newer_or_larger ? L"较大" : L"较小");
                        diff_br = is_newer_or_larger ? br_diff_newer.Get() : br_diff_older.Get();
                    }
                }
            }
            const bool located = is_entry_located(e);
            if (located) dc->FillRoundedRectangle(ToRounded(rr, 6.0f), br_loc_bg.Get());
            else if (sel) dc->FillRoundedRectangle(ToRounded(rr, 6.0f), br_sel.Get());
            else if (diff_br) dc->FillRoundedRectangle(ToRounded(rr, 6.0f), diff_br);
            else if (hov) dc->FillRoundedRectangle(ToRounded(rr, 6.0f), br_hover.Get());
            if (diff_badge) {
                draw_text(diff_badge, {rr.right - 44.0f, rr.top, rr.right - 8.0f, rr.bottom},
                          fmt_small_.Get(), br_accent.Get());
            }
            if (located) {
                dc->DrawRoundedRectangle(ToRounded(rr, 6.0f), br_loc_gold.Get(), 1.6f);
                dc->FillRoundedRectangle(
                    ToRounded({rr.left + 1.5f, rr.top + 4.0f, rr.left + 4.8f, rr.bottom - 4.0f}, 1.6f),
                    br_loc_gold.Get());
            } else if (vi == pane.focused_row) {
                dc->DrawRoundedRectangle(ToRounded(rr, 6.0f), br_accent.Get(), 1.0f);
            }

            const float icon_s = std::clamp(((pane.view_mode == core::ViewMode::Compact) ? 18.0f : 24.0f) * zoom, 14.0f, 40.0f);
            const float iy = ry + (row_h - icon_s) * 0.5f;
            const ui::RectF icon_rc{rr.left + 8.0f, iy, rr.left + 8.0f + icon_s, iy + icon_s};
            const std::wstring full_path = pane.FullPathAtVisible(vi);
            if (!TryDrawEntryThumbnail(dc, icon_rc, full_path, e.name, e.category,
                                       e.size_bytes, e.is_cloud_offline, 4.0f, pane.remote_idx, e.modified_ft)) {
                const std::wstring icon_path = IsPaneRemote(pane)
                    ? (L"remote://" + std::to_wstring(pane.remote_idx) + L"|" + full_path)
                    : full_path;
                ui::DrawSystemFileIcon(dc, icon_rc,
                                       icon_path, e.extension, e.category,
                                       e.is_directory, e.is_reparse, e.is_cloud_offline,
                                       IsPaneRemote(pane), palette_.is_dark, folder_preset_for(e));
            }
            if (IsPaneRemote(pane) && e.is_saved_locally && !e.is_directory) {
                draw_saved_badge(icon_rc.right - 2.5f, icon_rc.bottom - 2.5f, 4.6f);
            }
            if (located) {
                draw_locate_badge(
                    icon_rc.right - 0.5f,
                    icon_rc.top + 1.5f,
                    std::clamp(((pane.view_mode == core::ViewMode::Compact) ? 5.2f : 6.2f) * zoom, 4.8f, 9.6f));
            }

            const float name_r = show_cols ? std::min(col0_r - 6.0f, row_r) : (rr.right - 90.0f);
            if (IsEditingPaneRow(pane_idx, vi)) {
                has_deferred_inline_edit = true;
                deferred_inline_edit_rc = ComputeListInlineEditRect(rr, icon_s, name_r, vp);
            } else {
                draw_text(e.name, {rr.left + icon_s + 16.0f, rr.top, name_r, rr.bottom},
                          fmt_body_.Get(), e.is_hidden ? br_muted.Get() : br_text.Get());
            }

            const bool show_dir_sz = e.is_directory &&
                ((settings_.show_folder_sizes && pane.HasKnownFolderSize(e.name_lower)) || e.size_bytes > 0);

            if (show_cols) {
                for (size_t ci = 1; ci < active_cols.size(); ++ci) {
                    const auto& col = active_cols[ci];
                    if (col.l >= row_r) break;
                    const float cr_r = std::min(col.r - (col.right_align ? 8.0f : 6.0f), row_r);
                    if (cr_r <= col.l + 4.0f) continue;
                    std::wstring val;
                    if (pane.is_search_view && col.col_idx == 1) {
                        const uint32_t raw_i = pane.visible_indices[static_cast<size_t>(vi)];
                        if (raw_i < pane.entry_full_paths.size()) {
                            val = core::ParentDirectoryPath(pane.entry_full_paths[raw_i]);
                        }
                    } else if (pane.IsRecycleBin() && col.col_idx == 1) {
                        const uint32_t raw_i = pane.visible_indices[static_cast<size_t>(vi)];
                        if (raw_i < pane.recycle_items.size()) {
                            val = pane.recycle_items[raw_i].original_parent;
                        }
                    } else if (pane.IsRecycleBin() && col.col_idx == 2) {
                        val = core::FormatFileTimeShort(e.modified_ft);
                    } else if (col.col_idx == 1) {
                        val = core::FormatFileTimeShort(e.modified_ft);
                    } else if (col.col_idx == 2) {
                        val = TypeLabelForEntry(e);
                    } else if (col.col_idx == 3) {
                        if (!e.is_directory || show_dir_sz) {
                            val = core::FormatFileSize(e.size_bytes);
                        }
                        // Subtle WizTree-style right-aligned proportional size bar
                        if (!pane.IsRecycleBin() && pane.max_entry_size_bytes > 0 && e.size_bytes > 0 &&
                            (!e.is_directory || show_dir_sz)) {
                            const float ratio = std::clamp(
                                static_cast<float>(static_cast<double>(e.size_bytes) /
                                                   static_cast<double>(pane.max_entry_size_bytes)),
                                0.0f, 1.0f);
                            const float cell_avail_w = std::max(0.0f, (cr_r + 2.0f) - (col.l + 6.0f));
                            const float bar_w = cell_avail_w * ratio;
                            if (bar_w >= 2.2f) {
                                const float bar_r = cr_r + 2.0f;
                                const ui::RectF bar_rc{bar_r - bar_w, rr.top + 4.5f, bar_r, rr.bottom - 4.5f};
                                dc->FillRoundedRectangle(ToRounded(bar_rc, 3.0f),
                                                         e.is_directory ? br_size_bar_dir.Get() : br_size_bar_file.Get());
                            }
                        }
                    } else if (col.col_idx == 4) {
                        val = core::FormatFileTimeShort(e.created_ft);
                    } else if (col.col_idx == 5) {
                        if (!e.is_directory && !e.extension.empty()) val = L"." + e.extension;
                    } else if (col.col_idx == 6) {
                        if (e.attributes & FILE_ATTRIBUTE_READONLY) val += L"R";
                        if (e.attributes & FILE_ATTRIBUTE_HIDDEN) val += L"H";
                        if (e.attributes & FILE_ATTRIBUTE_SYSTEM) val += L"S";
                        if (e.attributes & FILE_ATTRIBUTE_ARCHIVE) val += L"A";
                        if (val.empty()) val = L"-";
                    }
                    if (!val.empty()) {
                        draw_text(val, {col.l + (col.right_align ? 4.0f : 6.0f), rr.top, cr_r, rr.bottom},
                                  col.right_align ? fmt_right_.Get() : fmt_small_.Get(),
                                  (col.col_idx == 3 && e.is_directory && show_dir_sz) ? br_text.Get() : br_muted.Get());
                    }
                }
            } else if (!e.is_directory || show_dir_sz) {
                draw_text(core::FormatFileSize(e.size_bytes),
                          {rr.right - 88.0f, rr.top, rr.right - 8.0f, rr.bottom},
                          fmt_right_.Get(), br_muted.Get());
            }
        };

        if (!has_groups) {
            for (size_t vi = 0; vi < total; ++vi) {
                pane.vis_item_top[vi] = static_cast<float>(vi) * row_h;
                pane.vis_item_height[vi] = row_h;
            }
            // Add 64px tail blank space at bottom so user can always right-click empty area!
            const float content_h = static_cast<float>(total) * row_h + 64.0f;
            pane.max_scroll = std::max(0.0f, content_h - vp_h);
            if (pane.pending_center_row >= 0 && pane.pending_center_row < static_cast<int>(total)) {
                const float ideal = std::clamp(static_cast<float>(pane.pending_center_row) * row_h + row_h * 0.5f - vp_h * 0.5f,
                                               0.0f, pane.max_scroll);
                pane.scroll_y.Snap(ideal);
                pane.pending_center_row = -1;
            }
            const float sy = std::clamp(pane.scroll_y.value, 0.0f, pane.max_scroll);

            const int i0 = std::max(0, static_cast<int>(sy / row_h));
            const int i1 = std::min(static_cast<int>(total) - 1, static_cast<int>((sy + vp_h) / row_h) + 1);
            for (int vi = i0; vi <= i1; ++vi) {
                const float ry = vp.top + static_cast<float>(vi) * row_h - sy;
                draw_list_row(vi, ry);
            }
        } else {
            struct ListGrpLayout {
                float hdr_y = 0.0f;
                float rows_y = 0.0f;
                float bottom_y = 0.0f;
            };
            std::vector<ListGrpLayout> llayout(pane.groups.size());
            float cur_y = 2.0f;
            for (size_t g = 0; g < pane.groups.size(); ++g) {
                const auto& grp = pane.groups[g];
                llayout[g].hdr_y = cur_y;
                llayout[g].rows_y = cur_y + group_hdr_h;
                for (int local_i = 0; local_i < grp.vis_count; ++local_i) {
                    const size_t vi = static_cast<size_t>(grp.first_vis_idx + local_i);
                    if (vi < total) {
                        pane.vis_item_top[vi] = llayout[g].rows_y + static_cast<float>(local_i) * row_h;
                        pane.vis_item_height[vi] = row_h;
                    }
                }
                cur_y = llayout[g].rows_y + static_cast<float>(grp.vis_count) * row_h + 6.0f;
                llayout[g].bottom_y = cur_y;
            }
            const float content_h = cur_y + 64.0f;
            pane.max_scroll = std::max(0.0f, content_h - vp_h);
            if (pane.pending_center_row >= 0 && pane.pending_center_row < static_cast<int>(total)) {
                const float it_y = pane.vis_item_top[static_cast<size_t>(pane.pending_center_row)];
                const float ideal = std::clamp(it_y + row_h * 0.5f - vp_h * 0.5f, 0.0f, pane.max_scroll);
                pane.scroll_y.Snap(ideal);
                pane.pending_center_row = -1;
            }
            const float sy = std::clamp(pane.scroll_y.value, 0.0f, pane.max_scroll);

            for (size_t g = 0; g < pane.groups.size(); ++g) {
                const auto& grp = pane.groups[g];
                const auto& gl = llayout[g];
                if (gl.bottom_y < sy - 10.0f) continue;
                if (gl.hdr_y > sy + vp_h + 10.0f) break;

                draw_group_header(static_cast<int>(g), vp.top + gl.hdr_y - sy, row_r);
                if (!grp.collapsed && grp.vis_count > 0) {
                    const int l0 = std::max(0, static_cast<int>((sy - gl.rows_y) / row_h));
                    const int l1 = std::min(grp.vis_count - 1, static_cast<int>((sy + vp_h - gl.rows_y) / row_h) + 1);
                    for (int li = l0; li <= l1; ++li) {
                        const float ry = vp.top + gl.rows_y + static_cast<float>(li) * row_h - sy;
                        draw_list_row(grp.first_vis_idx + li, ry);
                    }
                }
            }
        }
    }

    // Scroll-velocity-gated background thumbnail prefetch across all 4 view modes:
    //   - During active scroll motion (|target - value| > 1.5 DIP), suppresses new off-screen jobs so
    //     100% of worker & SFTP/WebDAV bandwidth serves visible tier-0 items, while touching already-Pending
    //     items in the scroll direction so incoming downloads stay warm.
    //   - Once settled, pre-warms near-viewport items at tier 1 (nearest-to-viewport first).
    if (total > 0) {
        const float cur_sy = std::clamp(pane.scroll_y.value, 0.0f, pane.max_scroll);
        const float scroll_delta = pane.scroll_y.target - pane.scroll_y.value;
        const bool scroll_moving = std::abs(scroll_delta) > 1.5f;

        const float dpi_sc = std::clamp(host_.Dpi() / 96.0f, 1.0f, 3.0f);
        float est_dim_dip = 32.0f * zoom;
        if (pane.view_mode == core::ViewMode::PhotoWall) {
            est_dim_dip = std::clamp(168.0f * zoom, 100.0f, 280.0f) * 1.35f;
        } else if (pane.view_mode == core::ViewMode::Grid) {
            est_dim_dip = std::max(114.0f * zoom - 24.0f, 98.0f * zoom - 48.0f);
        } else {
            est_dim_dip = std::clamp(((pane.view_mode == core::ViewMode::Compact) ? 18.0f : 24.0f) * zoom, 14.0f, 40.0f);
        }
        const int prefetch_px = std::clamp(static_cast<int>(std::ceil(est_dim_dip * dpi_sc * 1.25f)), 240, 384);

        const float ahead_top = cur_sy + vp_h;
        const float ahead_bottom = cur_sy + vp_h * 2.0f;
        const float behind_top = std::max(0.0f, cur_sy - vp_h * 0.5f);

        if (!scroll_moving || scroll_delta >= 0.0f) {
            auto it_below = std::lower_bound(pane.vis_item_top.begin(), pane.vis_item_top.end(), ahead_top);
            int fast_ahead_budget = scroll_moving ? 24 : 20;
            int video_ahead_budget = scroll_moving ? 2 : 2;
            for (size_t vi = static_cast<size_t>(it_below - pane.vis_item_top.begin());
                 vi < total && (fast_ahead_budget > 0 || video_ahead_budget > 0);
                 ++vi) {
                if (pane.vis_item_height[vi] <= 0.0f) continue;
                if (pane.vis_item_top[vi] > ahead_bottom) break;
                const auto& e = pane.entries[pane.visible_indices[vi]];
                if (e.is_directory) continue;
                if (e.category == core::FileCategory::Image || e.category == core::FileCategory::Audio) {
                    if (fast_ahead_budget <= 0) continue;
                    --fast_ahead_budget;
                    if (scroll_moving) {
                        TouchEntryThumbnailIfPending(pane.FullPathAtVisible(static_cast<int>(vi)),
                                                     e.size_bytes, pane.remote_idx, e.modified_ft);
                    } else {
                        PrefetchEntryThumbnail(pane.FullPathAtVisible(static_cast<int>(vi)), e.name, e.category,
                                               e.size_bytes, e.is_cloud_offline, pane.remote_idx, e.modified_ft, prefetch_px);
                    }
                } else if (e.category == core::FileCategory::Video) {
                    if (video_ahead_budget <= 0) continue;
                    --video_ahead_budget;
                    if (scroll_moving) {
                        TouchEntryThumbnailIfPending(pane.FullPathAtVisible(static_cast<int>(vi)),
                                                     e.size_bytes, pane.remote_idx, e.modified_ft);
                    } else {
                        PrefetchEntryThumbnail(pane.FullPathAtVisible(static_cast<int>(vi)), e.name, e.category,
                                               e.size_bytes, e.is_cloud_offline, pane.remote_idx, e.modified_ft, prefetch_px);
                    }
                }
            }
        }

        if (!scroll_moving || scroll_delta < 0.0f) {
            auto it_above = std::lower_bound(pane.vis_item_top.begin(), pane.vis_item_top.end(), cur_sy);
            int fast_behind_budget = scroll_moving ? 16 : 8;
            for (size_t step = static_cast<size_t>(it_above - pane.vis_item_top.begin());
                 step > 0 && fast_behind_budget > 0;
                 --step) {
                const size_t vi = step - 1;
                if (pane.vis_item_height[vi] <= 0.0f) continue;
                if (pane.vis_item_top[vi] + pane.vis_item_height[vi] < behind_top) break;
                const auto& e = pane.entries[pane.visible_indices[vi]];
                if (e.is_directory) continue;
                if (e.category == core::FileCategory::Image || e.category == core::FileCategory::Audio) {
                    --fast_behind_budget;
                    if (scroll_moving) {
                        TouchEntryThumbnailIfPending(pane.FullPathAtVisible(static_cast<int>(vi)),
                                                     e.size_bytes, pane.remote_idx, e.modified_ft);
                    } else {
                        PrefetchEntryThumbnail(pane.FullPathAtVisible(static_cast<int>(vi)), e.name, e.category,
                                               e.size_bytes, e.is_cloud_offline, pane.remote_idx, e.modified_ft, prefetch_px);
                    }
                }
            }
        }
    }

    if (has_deferred_inline_edit) {
        inline_edit_rect_ = deferred_inline_edit_rc;
        RenderInlineItemEditBox(dc, deferred_inline_edit_rc);
    }

    dc->PopAxisAlignedClip();

    // Slim modern scrollbar thumb
    if (pane.max_scroll > 1.0f) {
        const float ratio = vp_h / (vp_h + pane.max_scroll);
        const float thumb_h = std::max(28.0f, vp_h * ratio);
        const float thumb_y = vp.top + (pane.scroll_y.value / pane.max_scroll) * (vp_h - thumb_h);
        dc->FillRoundedRectangle(
            ToRounded({b.right - 8.0f, thumb_y, b.right - 3.0f, thumb_y + thumb_h}, 2.5f),
            br_muted.Get());
    }
}

} // namespace blink::app

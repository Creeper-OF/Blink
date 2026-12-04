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

    auto push_hit = [&](const ui::RectF& r, HitKind k, int p) -> bool {
        const int idx = static_cast<int>(hits_.size());
        hits_.push_back({r, k, p, pane_idx});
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

    const float pw = (cw - gap * static_cast<float>(p_cols - 1)) / static_cast<float>(p_cols);
    int placed = 0;
    for (int i = 1; i < static_cast<int>(places.size()); ++i) {
        const int col = placed % p_cols;
        const int row = placed / p_cols;
        const ui::RectF r{x + col * (pw + gap), y + row * 58.0f,
                          x + col * (pw + gap) + pw, y + row * 58.0f + 46.0f};
        if (r.bottom < b.top || r.top > b.bottom) { placed++; continue; }
        const bool hov = push_hit(r, HitKind::HomePlaceCard, i);
        dc->FillRoundedRectangle(ToRounded(r, 9.0f), hov ? br_hover.Get() : br_card.Get());
        dc->DrawRoundedRectangle(ToRounded(r, 9.0f), br_border.Get(), 0.8f);
        dc->DrawLine(D2D1::Point2F(r.left + 10.0f, r.top + 0.5f),
                     D2D1::Point2F(r.right - 10.0f, r.top + 0.5f), br_rim.Get(), 1.0f);
        ui::DrawFileIcon(dc, {r.left + 12.0f, r.top + 10.0f, r.left + 38.0f, r.top + 36.0f},
                         core::FileCategory::Folder, false, false, palette_.is_dark);
        draw_text(places[static_cast<size_t>(i)].name,
                  {r.left + 46.0f, r.top, r.right - 10.0f, r.bottom}, fmt_body_bold_.Get(), br_text.Get());
        placed++;
    }

    const int place_rows = (placed + p_cols - 1) / p_cols;
    y += static_cast<float>(place_rows) * 58.0f + 22.0f;

    draw_text(L"设备和驱动器", {x, y, x + cw, y + 24.0f}, fmt_title_.Get(), br_text.Get());
    y += 34.0f;

    const float dw = (cw - gap * static_cast<float>(d_cols - 1)) / static_cast<float>(d_cols);
    for (int i = 0; i < static_cast<int>(drives.size()); ++i) {
        const int col = i % d_cols;
        const int row = i / d_cols;
        const ui::RectF r{x + col * (dw + gap), y + row * 90.0f,
                          x + col * (dw + gap) + dw, y + row * 90.0f + 78.0f};
        if (r.bottom < b.top || r.top > b.bottom) continue;

        const auto& d = drives[static_cast<size_t>(i)];
        const bool hov = push_hit(r, HitKind::HomeDriveCard, i);
        dc->FillRoundedRectangle(ToRounded(r, 10.0f), hov ? br_hover.Get() : br_card.Get());
        dc->DrawRoundedRectangle(ToRounded(r, 10.0f), br_border.Get(), 0.8f);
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
    }

    const int drive_rows = drives.empty() ? 0 : (static_cast<int>(drives.size()) + d_cols - 1) / d_cols;
    y += static_cast<float>(drive_rows) * 90.0f + 16.0f;

    {
        draw_text(L"网络位置 / 远端存储", {x, y, x + cw, y + 24.0f}, fmt_title_.Get(), br_text.Get());
        y += 34.0f;

        auto br_ok = host_.CreateBrush({0.20f, 0.78f, 0.45f, 1.0f});
        auto br_warn = host_.CreateBrush({0.95f, 0.70f, 0.20f, 1.0f});
        auto br_err = host_.CreateBrush({0.90f, 0.30f, 0.30f, 1.0f});

        const int total_rem_cards = static_cast<int>(remotes_.size()) + 1;
        for (int i = 0; i < total_rem_cards; ++i) {
            const int col = i % d_cols;
            const int row = i / d_cols;
            const ui::RectF r{x + col * (dw + gap), y + row * 78.0f,
                              x + col * (dw + gap) + dw, y + row * 78.0f + 66.0f};
            if (r.bottom < b.top || r.top > b.bottom) continue;

            if (i == static_cast<int>(remotes_.size())) {
                const bool hov = push_hit(r, HitKind::SidebarRemoteAdd, 0);
                dc->FillRoundedRectangle(ToRounded(r, 10.0f), hov ? br_hover.Get() : br_card.Get());
                dc->DrawRoundedRectangle(ToRounded(r, 10.0f), br_border.Get(), 0.8f);
                draw_text(L"+ 添加网络位置（WebDAV / SFTP / SMB）",
                          {r.left + 12.0f, r.top, r.right - 12.0f, r.bottom},
                          fmt_center_.Get(), hov ? br_accent.Get() : br_muted.Get());
                break;
            }

            const auto& rp = remotes_[static_cast<size_t>(i)];
            const bool hov = push_hit(r, HitKind::SidebarRemoteItem, i);
            dc->FillRoundedRectangle(ToRounded(r, 10.0f), hov ? br_hover.Get() : br_card.Get());
            dc->DrawRoundedRectangle(ToRounded(r, 10.0f), br_border.Get(), 0.8f);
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

    if (pane.current_path.empty() && !pane.is_search_view) {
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

    // Resizable columns (Explorer style): leaves clean right-side blank space for right-click!
    const float col0_l = b.left + 8.0f;
    const float col0_r = col0_l + col_widths_[0];
    const float col1_r = col0_r + col_widths_[1];
    const float col2_r = col1_r + col_widths_[2];
    const float col3_r = col2_r + col_widths_[3];
    const float cols_right = std::min(b.right - 14.0f, col3_r);

    if (show_cols) {
        const float hdr_h = 30.0f;
        const ui::RectF hr{b.left + 6.0f, content_top, b.right - 6.0f, content_top + hdr_h};
        dc->PushAxisAlignedClip(ToD2D(hr), D2D1_ANTIALIAS_MODE_ALIASED);

        auto draw_hdr = [&](const wchar_t* title, core::SortField f, int col_idx,
                            float l, float r, bool right_align) {
            if (l >= b.right - 16.0f) return;
            const float cr_r = std::min(r, b.right - 12.0f);
            const ui::RectF cr{l, hr.top, cr_r, hr.bottom};
            const int idx = static_cast<int>(hits_.size());
            hits_.push_back({cr, HitKind::SortHeader, static_cast<int>(f), pane_idx});
            if (idx == hovered_hit_) dc->FillRoundedRectangle(ToRounded(cr, 5.0f), br_hover.Get());
            std::wstring lbl = title;
            if (pane.sort_field == f) lbl += pane.sort_asc ? L" ▲" : L" ▼";
            draw_text(lbl, {cr.left + (col_idx == 0 ? 28.0f : 8.0f), cr.top, cr.right - 8.0f, cr.bottom},
                      right_align ? fmt_right_.Get() : fmt_small_.Get(),
                      pane.sort_field == f ? br_accent.Get() : br_muted.Get());

            // Draggable column divider grip
            if (r < b.right - 10.0f) {
                dc->DrawLine(D2D1::Point2F(r, hr.top + 6.0f),
                             D2D1::Point2F(r, hr.bottom - 6.0f), br_border.Get(), 1.0f);
                hits_.push_back({{r - 5.0f, hr.top, r + 5.0f, hr.bottom}, HitKind::ColResizeGrip, col_idx, pane_idx});
            }
        };
        draw_hdr(L"名称", core::SortField::Name, 0, col0_l, col0_r, false);
        draw_hdr(pane.is_search_view ? L"所在路径" : L"修改日期", core::SortField::Modified, 1, col0_r, col1_r, false);
        draw_hdr(L"类型", core::SortField::Type, 2, col1_r, col2_r, false);
        draw_hdr(L"大小", core::SortField::Size, 3, col2_r, col3_r, true);

        dc->PopAxisAlignedClip();
        dc->DrawLine(D2D1::Point2F(b.left + 10.0f, hr.bottom),
                     D2D1::Point2F(b.right - 10.0f, hr.bottom), br_border.Get(), 1.0f);
        content_top = hr.bottom + 4.0f;
    }

    const ui::RectF vp{b.left + 6.0f, content_top, b.right - 12.0f, b.bottom - 6.0f};
    pane.viewport_rect = vp;
    const float vp_h = std::max(1.0f, vp.Height());

    if (pane.is_loading) {
        draw_text(L"正在加载目录...", vp, fmt_center_.Get(), br_muted.Get());
        return;
    }
    if (!pane.error_message.empty()) {
        draw_text(L"无法打开目录：" + pane.error_message, vp, fmt_center_.Get(), br_muted.Get());
        return;
    }
    if (pane.visible_indices.empty()) {
        draw_text(pane.filter_text.empty() ? L"此文件夹为空" : L"没有匹配筛选条件的文件",
                  vp, fmt_center_.Get(), br_muted.Get());
        return;
    }

    auto folder_preset_for = [&](const core::FileEntry& e) -> std::wstring {
        if (!e.is_directory || settings_.theme.folder_icons.empty()) return {};
        const std::wstring key = core::ToLowerFast(core::JoinPath(pane.current_path, e.name));
        auto it = settings_.theme.folder_icons.find(key);
        return (it != settings_.theme.folder_icons.end()) ? it->second : std::wstring{};
    };

    const size_t total = pane.visible_indices.size();
    dc->PushAxisAlignedClip(ToD2D(vp), D2D1_ANTIALIAS_MODE_ALIASED);

    const float zoom = std::clamp(settings_.view_zoom, 0.75f, 1.60f);
    if (pane.view_mode == core::ViewMode::Grid) {
        const float cell_w = 114.0f * zoom;
        const float cell_h = 98.0f * zoom;
        const int cols = std::max(1, static_cast<int>(vp.Width() / cell_w));
        const int total_rows = static_cast<int>((total + static_cast<size_t>(cols) - 1) / static_cast<size_t>(cols));
        const float content_h = static_cast<float>(total_rows) * cell_h;
        pane.max_scroll = std::max(0.0f, content_h - vp_h);
        const float sy = std::clamp(pane.scroll_y.value, 0.0f, pane.max_scroll);

        const int r0 = std::max(0, static_cast<int>(sy / cell_h));
        const int r1 = std::min(total_rows - 1, static_cast<int>((sy + vp_h) / cell_h) + 1);
        for (int r = r0; r <= r1; ++r) {
            for (int c = 0; c < cols; ++c) {
                const int vi = r * cols + c;
                if (vi >= static_cast<int>(total)) break;
                const auto& e = pane.entries[pane.visible_indices[static_cast<size_t>(vi)]];
                const ui::RectF cr{vp.left + c * cell_w + 4.0f, vp.top + r * cell_h - sy + 4.0f,
                                   vp.left + (c + 1) * cell_w - 4.0f, vp.top + (r + 1) * cell_h - sy - 4.0f};
                const int hidx = static_cast<int>(hits_.size());
                hits_.push_back({cr, HitKind::FileItem, vi, pane_idx});
                const bool sel = pane.selected[static_cast<size_t>(vi)] != 0;
                if (sel) dc->FillRoundedRectangle(ToRounded(cr, 8.0f), br_sel.Get());
                else if (hidx == hovered_hit_) dc->FillRoundedRectangle(ToRounded(cr, 8.0f), br_hover.Get());
                if (vi == pane.focused_row) dc->DrawRoundedRectangle(ToRounded(cr, 8.0f), br_accent.Get(), 1.0f);

                const std::wstring full_path = pane.FullPathAtVisible(vi);
                const float thumb_b = cr.top + (cell_h - 42.0f);
                const ui::RectF thumb_rc{cr.left + 8.0f, cr.top + 6.0f, cr.right - 8.0f, thumb_b};
                if (!TryDrawEntryThumbnail(dc, thumb_rc, full_path, e.name, e.category,
                                           e.size_bytes, e.is_cloud_offline, 6.0f, pane.remote_idx)) {
                    const float ic_s = std::clamp(46.0f * zoom, 32.0f, 76.0f);
                    const float ic_l = (cr.left + cr.right - ic_s) * 0.5f;
                    const float ic_t = cr.top + std::max(4.0f, (thumb_b - cr.top - ic_s) * 0.5f);
                    ui::DrawSystemFileIcon(dc, {ic_l, ic_t, ic_l + ic_s, ic_t + ic_s},
                                           full_path, e.extension, e.category,
                                           e.is_directory, e.is_reparse, e.is_cloud_offline,
                                           IsPaneRemote(pane), palette_.is_dark, folder_preset_for(e));
                }
                draw_text(e.name, {cr.left + 4.0f, thumb_b + 2.0f, cr.right - 4.0f, cr.bottom - 4.0f},
                          fmt_center_.Get(), br_text.Get());
            }
        }
    } else {
        const float row_h = ((pane.view_mode == core::ViewMode::Compact) ? 26.0f : 32.0f) * zoom;
        // Add 64px tail blank space at bottom so user can always right-click empty area!
        const float content_h = static_cast<float>(total) * row_h + 64.0f;
        pane.max_scroll = std::max(0.0f, content_h - vp_h);
        const float sy = std::clamp(pane.scroll_y.value, 0.0f, pane.max_scroll);

        const int i0 = std::max(0, static_cast<int>(sy / row_h));
        const int i1 = std::min(static_cast<int>(total) - 1, static_cast<int>((sy + vp_h) / row_h) + 1);
        for (int vi = i0; vi <= i1; ++vi) {
            const auto& e = pane.entries[pane.visible_indices[static_cast<size_t>(vi)]];
            const float ry = vp.top + static_cast<float>(vi) * row_h - sy;
            // In Details view, rows end at cols_right leaving genuine blank background on the right!
            const float row_r = show_cols ? cols_right : (vp.right - 4.0f);
            const ui::RectF rr{vp.left + 2.0f, ry + 1.0f, row_r, ry + row_h - 1.0f};
            const int hidx = static_cast<int>(hits_.size());
            hits_.push_back({rr, HitKind::FileItem, vi, pane_idx});

            const bool sel = pane.selected[static_cast<size_t>(vi)] != 0;
            if (sel) dc->FillRoundedRectangle(ToRounded(rr, 6.0f), br_sel.Get());
            else if (hidx == hovered_hit_) dc->FillRoundedRectangle(ToRounded(rr, 6.0f), br_hover.Get());
            if (vi == pane.focused_row) dc->DrawRoundedRectangle(ToRounded(rr, 6.0f), br_accent.Get(), 1.0f);

            const float icon_s = std::clamp(((pane.view_mode == core::ViewMode::Compact) ? 18.0f : 24.0f) * zoom, 14.0f, 40.0f);
            const float iy = ry + (row_h - icon_s) * 0.5f;
            const ui::RectF icon_rc{rr.left + 8.0f, iy, rr.left + 8.0f + icon_s, iy + icon_s};
            const std::wstring full_path = pane.FullPathAtVisible(vi);
            if (!TryDrawEntryThumbnail(dc, icon_rc, full_path, e.name, e.category,
                                       e.size_bytes, e.is_cloud_offline, 4.0f, pane.remote_idx)) {
                ui::DrawSystemFileIcon(dc, icon_rc,
                                       full_path, e.extension, e.category,
                                       e.is_directory, e.is_reparse, e.is_cloud_offline,
                                       IsPaneRemote(pane), palette_.is_dark, folder_preset_for(e));
            }

            const float name_r = show_cols ? std::min(col0_r - 6.0f, row_r) : (rr.right - 90.0f);
            draw_text(e.name, {rr.left + icon_s + 16.0f, rr.top, name_r, rr.bottom},
                      fmt_body_.Get(), e.is_hidden ? br_muted.Get() : br_text.Get());

            if (show_cols) {
                if (pane.is_search_view) {
                    const uint32_t raw_i = pane.visible_indices[static_cast<size_t>(vi)];
                    if (raw_i < pane.entry_full_paths.size() && col0_r < row_r) {
                        draw_text(core::ParentDirectoryPath(pane.entry_full_paths[raw_i]),
                                  {col0_r + 6.0f, rr.top, std::min(col2_r - 6.0f, row_r), rr.bottom},
                                  fmt_small_.Get(), br_muted.Get());
                    }
                } else {
                    if (col0_r < row_r) {
                        draw_text(core::FormatFileTimeShort(e.modified_ft),
                                  {col0_r + 6.0f, rr.top, std::min(col1_r - 6.0f, row_r), rr.bottom},
                                  fmt_small_.Get(), br_muted.Get());
                    }
                    if (col1_r < row_r) {
                        draw_text(TypeLabelForEntry(e),
                                  {col1_r + 6.0f, rr.top, std::min(col2_r - 6.0f, row_r), rr.bottom},
                                  fmt_small_.Get(), br_muted.Get());
                    }
                }
                if ((!e.is_directory || e.size_bytes > 0) && col2_r < row_r) {
                    draw_text(core::FormatFileSize(e.size_bytes),
                              {col2_r + 4.0f, rr.top, std::min(col3_r - 8.0f, row_r), rr.bottom},
                              fmt_right_.Get(), br_muted.Get());
                }
            } else if (!e.is_directory) {
                draw_text(core::FormatFileSize(e.size_bytes),
                          {rr.right - 88.0f, rr.top, rr.right - 8.0f, rr.bottom},
                          fmt_right_.Get(), br_muted.Get());
            }
        }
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

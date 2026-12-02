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

    float y = b.top + 14.0f;
    const float x = b.left + 16.0f;
    const float cw = b.Width() - 32.0f;
    const float gap = 10.0f;

    draw_text(L"常用位置", {x, y, x + cw, y + 24.0f}, fmt_title_.Get(), br_text.Get());
    y += 30.0f;

    const int p_cols = std::max(2, static_cast<int>(cw / 168.0f));
    const float pw = (cw - gap * static_cast<float>(p_cols - 1)) / static_cast<float>(p_cols);
    int placed = 0;
    for (int i = 1; i < static_cast<int>(places.size()); ++i) {
        const int col = placed % p_cols;
        const int row = placed / p_cols;
        const ui::RectF r{x + col * (pw + gap), y + row * 56.0f,
                          x + col * (pw + gap) + pw, y + row * 56.0f + 46.0f};
        if (r.bottom > b.bottom - 120.0f) break;
        const bool hov = push_hit(r, HitKind::HomePlaceCard, i);
        dc->FillRoundedRectangle(ToRounded(r, 8.0f), hov ? br_hover.Get() : br_card.Get());
        dc->DrawRoundedRectangle(ToRounded(r, 8.0f), br_border.Get(), 1.0f);
        ui::DrawFileIcon(dc, {r.left + 10.0f, r.top + 10.0f, r.left + 36.0f, r.top + 36.0f},
                         core::FileCategory::Folder, false, false, palette_.is_dark);
        draw_text(places[static_cast<size_t>(i)].name,
                  {r.left + 44.0f, r.top, r.right - 10.0f, r.bottom}, fmt_body_bold_.Get(), br_text.Get());
        placed++;
    }

    const int place_rows = (placed + p_cols - 1) / p_cols;
    y += static_cast<float>(place_rows) * 56.0f + 16.0f;

    draw_text(L"设备和驱动器", {x, y, x + cw, y + 24.0f}, fmt_title_.Get(), br_text.Get());
    y += 30.0f;

    const int d_cols = std::max(1, static_cast<int>(cw / 240.0f));
    const float dw = (cw - gap * static_cast<float>(d_cols - 1)) / static_cast<float>(d_cols);
    for (int i = 0; i < static_cast<int>(drives.size()); ++i) {
        const int col = i % d_cols;
        const int row = i / d_cols;
        const ui::RectF r{x + col * (dw + gap), y + row * 84.0f,
                          x + col * (dw + gap) + dw, y + row * 84.0f + 74.0f};
        if (r.bottom > b.bottom - 8.0f) break;

        const auto& d = drives[static_cast<size_t>(i)];
        const bool hov = push_hit(r, HitKind::HomeDriveCard, i);
        dc->FillRoundedRectangle(ToRounded(r, 9.0f), hov ? br_hover.Get() : br_card.Get());
        dc->DrawRoundedRectangle(ToRounded(r, 9.0f), br_border.Get(), 1.0f);

        draw_text(d.label + L" (" + d.root.substr(0, 2) + L")",
                  {r.left + 12.0f, r.top + 8.0f, r.right - 12.0f, r.top + 28.0f},
                  fmt_body_bold_.Get(), br_text.Get());

        const ui::RectF bar{r.left + 12.0f, r.top + 35.0f, r.right - 12.0f, r.top + 43.0f};
        dc->FillRoundedRectangle(ToRounded(bar, 4.0f), br_active.Get());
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

    dc->FillRoundedRectangle(ToRounded(b, 10.0f), br_card.Get());
    dc->DrawRoundedRectangle(ToRounded(b, 10.0f), br_border.Get(),
                             (is_focused_pane && ws.split_mode) ? 1.5f : 1.0f);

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
    const float w = b.Width();
    const bool show_cols = (pane.view_mode == core::ViewMode::Details);

    // Sticky sortable header bar in Details view
    const float col_size_w = 96.0f;
    const float col_type_w = (w > 600.0f) ? 104.0f : 0.0f;
    const float col_date_w = (w > 460.0f) ? 136.0f : 0.0f;
    const float col_name_right = b.right - 16.0f - col_size_w - col_type_w - col_date_w;

    if (show_cols) {
        const float hdr_h = 30.0f;
        const ui::RectF hr{b.left + 6.0f, content_top, b.right - 6.0f, content_top + hdr_h};
        auto draw_hdr = [&](const wchar_t* title, core::SortField f, float l, float r, bool right_align) {
            if (r - l < 24.0f) return;
            const ui::RectF cr{l, hr.top, r, hr.bottom};
            const int idx = static_cast<int>(hits_.size());
            hits_.push_back({cr, HitKind::SortHeader, static_cast<int>(f), pane_idx});
            if (idx == hovered_hit_) dc->FillRoundedRectangle(ToRounded(cr, 5.0f), br_hover.Get());
            std::wstring lbl = title;
            if (pane.sort_field == f) lbl += pane.sort_asc ? L" ▲" : L" ▼";
            draw_text(lbl, {cr.left + 8.0f, cr.top, cr.right - 8.0f, cr.bottom},
                      right_align ? fmt_right_.Get() : fmt_small_.Get(),
                      pane.sort_field == f ? br_accent.Get() : br_muted.Get());
        };
        draw_hdr(L"名称", core::SortField::Name, hr.left + 26.0f, col_name_right, false);
        if (col_date_w > 0.0f)
            draw_hdr(L"修改日期", core::SortField::Modified, col_name_right, col_name_right + col_date_w, false);
        if (col_type_w > 0.0f)
            draw_hdr(L"类型", core::SortField::Type, col_name_right + col_date_w, col_name_right + col_date_w + col_type_w, false);
        draw_hdr(L"大小", core::SortField::Size, b.right - 16.0f - col_size_w, b.right - 16.0f, true);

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

    if (pane.view_mode == core::ViewMode::Grid) {
        const float cell_w = 114.0f;
        const float cell_h = 98.0f;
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

                ui::DrawFileIcon(dc, {cr.left + 26.0f, cr.top + 8.0f, cr.right - 26.0f, cr.top + 54.0f},
                                 e.category, e.is_reparse, e.is_cloud_offline, palette_.is_dark,
                                 folder_preset_for(e));
                draw_text(e.name, {cr.left + 4.0f, cr.top + 56.0f, cr.right - 4.0f, cr.bottom - 4.0f},
                          fmt_center_.Get(), br_text.Get());
            }
        }
    } else {
        const float row_h = (pane.view_mode == core::ViewMode::Compact) ? 26.0f : 32.0f;
        const float content_h = static_cast<float>(total) * row_h;
        pane.max_scroll = std::max(0.0f, content_h - vp_h);
        const float sy = std::clamp(pane.scroll_y.value, 0.0f, pane.max_scroll);

        const int i0 = std::max(0, static_cast<int>(sy / row_h));
        const int i1 = std::min(static_cast<int>(total) - 1, static_cast<int>((sy + vp_h) / row_h) + 1);
        for (int vi = i0; vi <= i1; ++vi) {
            const auto& e = pane.entries[pane.visible_indices[static_cast<size_t>(vi)]];
            const float ry = vp.top + static_cast<float>(vi) * row_h - sy;
            const ui::RectF rr{vp.left + 2.0f, ry + 1.0f, vp.right - 4.0f, ry + row_h - 1.0f};
            const int hidx = static_cast<int>(hits_.size());
            hits_.push_back({rr, HitKind::FileItem, vi, pane_idx});

            const bool sel = pane.selected[static_cast<size_t>(vi)] != 0;
            if (sel) dc->FillRoundedRectangle(ToRounded(rr, 6.0f), br_sel.Get());
            else if (hidx == hovered_hit_) dc->FillRoundedRectangle(ToRounded(rr, 6.0f), br_hover.Get());
            if (vi == pane.focused_row) dc->DrawRoundedRectangle(ToRounded(rr, 6.0f), br_accent.Get(), 1.0f);

            const float icon_s = (pane.view_mode == core::ViewMode::Compact) ? 16.0f : 20.0f;
            const float iy = ry + (row_h - icon_s) * 0.5f;
            ui::DrawFileIcon(dc, {rr.left + 8.0f, iy, rr.left + 8.0f + icon_s, iy + icon_s},
                             e.category, e.is_reparse, e.is_cloud_offline, palette_.is_dark,
                             folder_preset_for(e));

            const float name_r = show_cols ? col_name_right : (rr.right - 90.0f);
            draw_text(e.name, {rr.left + icon_s + 16.0f, rr.top, name_r, rr.bottom},
                      fmt_body_.Get(), e.is_hidden ? br_muted.Get() : br_text.Get());

            if (show_cols) {
                if (pane.is_search_view) {
                    const uint32_t raw_i = pane.visible_indices[static_cast<size_t>(vi)];
                    if (raw_i < pane.entry_full_paths.size()) {
                        draw_text(core::ParentDirectoryPath(pane.entry_full_paths[raw_i]),
                                  {col_name_right + 6.0f, rr.top, b.right - 16.0f - col_size_w - 6.0f, rr.bottom},
                                  fmt_small_.Get(), br_muted.Get());
                    }
                } else {
                    if (col_date_w > 0.0f) {
                        draw_text(core::FormatFileTimeShort(e.modified_ft),
                                  {col_name_right + 6.0f, rr.top, col_name_right + col_date_w - 6.0f, rr.bottom},
                                  fmt_small_.Get(), br_muted.Get());
                    }
                    if (col_type_w > 0.0f) {
                        draw_text(TypeLabelForEntry(e),
                                  {col_name_right + col_date_w + 6.0f, rr.top,
                                   col_name_right + col_date_w + col_type_w - 6.0f, rr.bottom},
                                  fmt_small_.Get(), br_muted.Get());
                    }
                }
                if (!e.is_directory || e.size_bytes > 0) {
                    draw_text(core::FormatFileSize(e.size_bytes),
                              {b.right - 16.0f - col_size_w, rr.top, b.right - 22.0f, rr.bottom},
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

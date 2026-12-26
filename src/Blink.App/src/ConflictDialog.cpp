#include "ConflictDialog.h"
#include "Blink/Core/FileBrowser.h"
#include "Blink/UI/DCompHost.h"

#include <windowsx.h>

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

namespace blink::app {

namespace {

enum class CflHitKind : uint8_t {
    None = 0,
    CaptionClose,
    Option0,
    Option1,
    Option2,
    Option3,
    Option4,
    ToggleApplyAll,
    BtnCancel
};

struct CflHit {
    D2D1_RECT_F r{};
    CflHitKind kind = CflHitKind::None;
};

struct CflOptionSpec {
    std::wstring title;
    std::wstring subtitle;
    ops::ConflictAction action = ops::ConflictAction::Cancel;
    bool accent_primary = false;
    bool danger_tone = false;
};

struct ConflictDlgState {
    ops::TransferConflictInfo info;
    core::ThemeConfig theme;
    core::ThemePalette pal;
    std::vector<CflOptionSpec> options;
    int focused_opt = 0;
    bool apply_to_all = false;
    ops::ConflictAction chosen_action = ops::ConflictAction::Cancel;
    bool done = false;

    HWND hwnd = nullptr;
    int hover_idx = -1;
    std::vector<CflHit> hits;
    ui::DCompHost host;
    ui::ComPtr<IDWriteTextFormat> f_title, f_h2, f_body, f_small, f_center;
};

std::wstring FormatFt64Local(uint64_t ft64) {
    if (ft64 == 0) return L"未知时间";
    FILETIME ft{};
    ft.dwLowDateTime = static_cast<DWORD>(ft64 & 0xFFFFFFFFULL);
    ft.dwHighDateTime = static_cast<DWORD>((ft64 >> 32) & 0xFFFFFFFFULL);
    FILETIME lft{};
    SYSTEMTIME st{};
    if (!FileTimeToLocalFileTime(&ft, &lft) || !FileTimeToSystemTime(&lft, &st)) return L"未知时间";
    wchar_t buf[64]{};
    swprintf_s(buf, L"%04u-%02u-%02u %02u:%02u:%02u",
               st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    return buf;
}

void ApplyEllipsisTrimming(ui::DCompHost& host, IDWriteTextFormat* fmt) {
    if (!fmt || !host.DWrite()) return;
    fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    ui::ComPtr<IDWriteInlineObject> ellipsis;
    if (SUCCEEDED(host.DWrite()->CreateEllipsisTrimmingSign(fmt, ellipsis.GetAddressOf()))) {
        DWRITE_TRIMMING trim{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
        fmt->SetTrimming(&trim, ellipsis.Get());
    }
}

void BuildConflictOptions(ConflictDlgState& st) {
    st.options.clear();
    const std::wstring keep_name = st.info.suggested_keep_both_name.empty()
        ? (st.info.item_name + L" (2)")
        : st.info.suggested_keep_both_name;

    switch (st.info.kind) {
        case ops::ConflictKind::FileOverwrite: {
            st.options.push_back({
                L"覆盖目标文件",
                L"用新传入的文件替换目标位置的现有同名文件",
                ops::ConflictAction::OverwriteOrMerge,
                true,
                false
            });
            st.options.push_back({
                L"保留两者（保存为「" + keep_name + L"」）",
                L"不覆盖现有文件，自动为新传入文件附加序号重命名",
                ops::ConflictAction::KeepBoth,
                false,
                false
            });
            st.options.push_back({
                L"跳过此文件",
                st.info.is_move ? L"不传输此文件，并完整保留源位置原文件" : L"保留目标现有文件，跳过本次复制",
                ops::ConflictAction::Skip,
                false,
                false
            });
            st.focused_opt = 0;
            break;
        }
        case ops::ConflictKind::FolderMerge: {
            st.options.push_back({
                L"合并文件夹（遇到同名文件时逐一确认）",
                L"将新文件合入现有文件夹，若内部存在同名文件再单独提示",
                ops::ConflictAction::OverwriteOrMerge,
                true,
                false
            });
            st.options.push_back({
                L"合并文件夹，并覆盖所有同名文件",
                L"合入此文件夹及子目录，直接用源端文件替换内部同名文件",
                ops::ConflictAction::MergeAndOverwriteFiles,
                false,
                false
            });
            st.options.push_back({
                L"合并文件夹，但跳过所有同名文件",
                L"仅合入目标尚不存在的新增文件，保留现有同名文件不变",
                ops::ConflictAction::MergeAndSkipFiles,
                false,
                false
            });
            st.options.push_back({
                L"保留两者（新建为「" + keep_name + L"」）",
                L"不与现有文件夹合并，作为独立的新文件夹保存",
                ops::ConflictAction::KeepBoth,
                false,
                false
            });
            st.options.push_back({
                L"跳过此文件夹",
                st.info.is_move ? L"不传输此文件夹，并完整保留源文件夹" : L"跳过此文件夹及其全部子项",
                ops::ConflictAction::Skip,
                false,
                false
            });
            st.focused_opt = 0;
            break;
        }
        case ops::ConflictKind::TypeMismatchFileOverDir:
        case ops::ConflictKind::TypeMismatchDirOverFile: {
            const bool src_file = (st.info.kind == ops::ConflictKind::TypeMismatchFileOverDir);
            st.options.push_back({
                L"保留两者（保存为「" + keep_name + L"」，推荐）",
                L"不改动目标已有同名项，自动重命名新传入的" + std::wstring(src_file ? L"文件" : L"文件夹"),
                ops::ConflictAction::KeepBoth,
                true,
                false
            });
            st.options.push_back({
                L"替换目标（删除目标现有的同名" + std::wstring(src_file ? L"文件夹）" : L"文件）"),
                L"移除目标位置的现有冲突项后写入新项目",
                ops::ConflictAction::OverwriteOrMerge,
                false,
                true
            });
            st.options.push_back({
                L"跳过此项目",
                st.info.is_move ? L"不传输此项目，并完整保留源项目" : L"保留目标现有项目不变",
                ops::ConflictAction::Skip,
                false,
                false
            });
            st.focused_opt = 0;
            break;
        }
    }
}

void RenderConflictDlg(ConflictDlgState* st) {
    if (!st) return;
    ID2D1DeviceContext* dc = st->host.BeginDraw();
    if (!dc) return;

    const float W = st->host.WidthDip();
    const float H = st->host.HeightDip();
    const auto& p = st->pal;

    dc->Clear(D2D1::ColorF(p.window_tint.r, p.window_tint.g, p.window_tint.b, p.window_tint.a));

    auto b_card = st->host.CreateBrush(p.card_bg);
    auto b_hov  = st->host.CreateBrush(p.card_hover);
    auto b_bdr  = st->host.CreateBrush(p.border);
    auto b_rim  = st->host.CreateBrush(p.is_dark ? core::ColorRgba{1.0f, 1.0f, 1.0f, 0.12f}
                                                 : core::ColorRgba{1.0f, 1.0f, 1.0f, 0.82f});
    auto b_txt  = st->host.CreateBrush(p.text_primary);
    auto b_mut  = st->host.CreateBrush(p.text_secondary);
    auto b_acc  = st->host.CreateBrush(p.accent);
    auto b_asub = st->host.CreateBrush(p.accent_subtle);
    auto b_red  = st->host.CreateBrush(p.danger);
    auto b_rsub = st->host.CreateBrush({p.danger.r, p.danger.g, p.danger.b, p.is_dark ? 0.18f : 0.12f});
    auto b_grn  = st->host.CreateBrush({0.14f, 0.72f, 0.45f, 1.0f});
    auto b_gsub = st->host.CreateBrush({0.14f, 0.72f, 0.45f, p.is_dark ? 0.20f : 0.14f});
    auto b_wht  = st->host.CreateBrush({1.0f, 1.0f, 1.0f, 1.0f});

    st->hits.clear();
    auto hit = [&](D2D1_RECT_F r, CflHitKind k) -> bool {
        const int idx = static_cast<int>(st->hits.size());
        st->hits.push_back({r, k});
        return idx == st->hover_idx;
    };
    auto txt = [&](const std::wstring& s, D2D1_RECT_F r, IDWriteTextFormat* f, ID2D1Brush* b) {
        dc->DrawTextW(s.c_str(), static_cast<UINT32>(s.size()), f, r, b, D2D1_DRAW_TEXT_OPTIONS_CLIP);
    };
    auto glass_card = [&](D2D1_RECT_F r) {
        dc->FillRoundedRectangle(D2D1::RoundedRect(r, 10, 10), b_card.Get());
        dc->DrawRoundedRectangle(D2D1::RoundedRect(r, 10, 10), b_bdr.Get(), 1.0f);
        dc->DrawLine(D2D1::Point2F(r.left + 10, r.top + 0.5f),
                     D2D1::Point2F(r.right - 10, r.top + 0.5f), b_rim.Get(), 1.0f);
    };

    const float pad = 18.0f;
    const float cw = W - pad * 2.0f;

    std::wstring dlg_title;
    std::wstring summary;
    switch (st->info.kind) {
        case ops::ConflictKind::FileOverwrite:
            dlg_title = L"同名文件冲突确认";
            summary = L"目标位置已存在同名文件「" + st->info.item_name + L"」，请选择处理方式：";
            break;
        case ops::ConflictKind::FolderMerge:
            dlg_title = L"同名文件夹冲突确认";
            summary = L"目标位置已存在同名文件夹「" + st->info.item_name + L"」，请选择合并或重命名方式：";
            break;
        case ops::ConflictKind::TypeMismatchFileOverDir:
            dlg_title = L"文件与同名文件夹冲突";
            summary = L"正在传入文件「" + st->info.item_name + L"」，但目标位置已存在同名文件夹：";
            break;
        case ops::ConflictKind::TypeMismatchDirOverFile:
            dlg_title = L"文件夹与同名文件冲突";
            summary = L"正在传入文件夹「" + st->info.item_name + L"」，但目标位置已存在同名文件：";
            break;
    }

    // Frameless Title Bar
    txt(dlg_title, D2D1::RectF(pad, 10, W - 54, 36), st->f_title.Get(), b_txt.Get());
    const D2D1_RECT_F close_r{W - 44.0f, 8.0f, W - 10.0f, 36.0f};
    const bool hov_close = hit(close_r, CflHitKind::CaptionClose);
    if (hov_close) dc->FillRoundedRectangle(D2D1::RoundedRect(close_r, 6, 6), b_red.Get());
    txt(L"✕", close_r, st->f_center.Get(), hov_close ? b_wht.Get() : b_mut.Get());

    txt(summary, D2D1::RectF(pad, 40, W - pad, 62), st->f_body.Get(), b_mut.Get());

    // Side-by-side Source vs Destination comparison cards
    const float half_w = (cw - 12.0f) * 0.5f;
    const D2D1_RECT_F src_card{pad, 68.0f, pad + half_w, 166.0f};
    const D2D1_RECT_F dst_card{pad + half_w + 12.0f, 68.0f, pad + cw, 166.0f};
    glass_card(src_card);
    glass_card(dst_card);

    const bool src_is_dir = (st->info.kind == ops::ConflictKind::FolderMerge ||
                             st->info.kind == ops::ConflictKind::TypeMismatchDirOverFile);
    const bool dst_is_dir = (st->info.kind == ops::ConflictKind::FolderMerge ||
                             st->info.kind == ops::ConflictKind::TypeMismatchFileOverDir);

    const bool cmp_time = (st->info.source_modified_ft > 0 && st->info.dest_modified_ft > 0 &&
                           st->info.source_modified_ft != st->info.dest_modified_ft);
    const bool src_newer = cmp_time && (st->info.source_modified_ft > st->info.dest_modified_ft);
    const bool dst_newer = cmp_time && (st->info.dest_modified_ft > st->info.source_modified_ft);

    const bool cmp_size = (!src_is_dir && !dst_is_dir && st->info.source_size_bytes != st->info.dest_size_bytes);
    const bool src_larger = cmp_size && (st->info.source_size_bytes > st->info.dest_size_bytes);
    const bool dst_larger = cmp_size && (st->info.dest_size_bytes > st->info.source_size_bytes);

    auto draw_side_card = [&](D2D1_RECT_F rc, const wchar_t* header, bool is_dir,
                              const std::wstring& disp_path, uint64_t sz, uint64_t ft,
                              bool is_newer, bool is_larger) {
        txt(header, D2D1::RectF(rc.left + 12, rc.top + 8, rc.right - 64, rc.top + 28), st->f_h2.Get(), b_txt.Get());
        if (is_newer) {
            D2D1_RECT_F badge{rc.right - 56.0f, rc.top + 8.0f, rc.right - 10.0f, rc.top + 26.0f};
            dc->FillRoundedRectangle(D2D1::RoundedRect(badge, 5, 5), b_gsub.Get());
            txt(L"较新", badge, st->f_center.Get(), b_grn.Get());
        }
        txt(disp_path.empty() ? st->info.item_name : disp_path,
            D2D1::RectF(rc.left + 12, rc.top + 32, rc.right - 12, rc.top + 52), st->f_small.Get(), b_mut.Get());

        std::wstring sz_line = is_dir
            ? L"类型：文件夹"
            : (L"大小：" + core::FormatFileSize(sz) + (is_larger ? L"  [较大]" : L""));
        txt(sz_line, D2D1::RectF(rc.left + 12, rc.top + 54, rc.right - 12, rc.top + 74), st->f_small.Get(), b_txt.Get());
        txt(L"修改：" + FormatFt64Local(ft),
            D2D1::RectF(rc.left + 12, rc.top + 74, rc.right - 12, rc.top + 94), st->f_small.Get(), b_mut.Get());
    };

    draw_side_card(src_card, st->info.is_move ? L"正在移入的源项目" : L"正在传入的源项目",
                   src_is_dir, st->info.source_display_path,
                   st->info.source_size_bytes, st->info.source_modified_ft, src_newer, src_larger);
    draw_side_card(dst_card, L"目标位置已有项目",
                   dst_is_dir, st->info.dest_display_path,
                   st->info.dest_size_bytes, st->info.dest_modified_ft, dst_newer, dst_larger);

    // Action option cards
    float y = 178.0f;
    const float opt_h = 50.0f;
    const float opt_gap = 7.0f;
    for (size_t i = 0; i < st->options.size() && i < 5; ++i) {
        const auto& opt = st->options[i];
        const CflHitKind hk = static_cast<CflHitKind>(static_cast<uint8_t>(CflHitKind::Option0) + i);
        const D2D1_RECT_F orc{pad, y, pad + cw, y + opt_h};
        const bool hov = hit(orc, hk);
        const bool foc = (static_cast<int>(i) == st->focused_opt);

        ID2D1Brush* fill = b_card.Get();
        ID2D1Brush* border = b_bdr.Get();
        float bw = 1.0f;
        if (opt.danger_tone && hov) {
            fill = b_rsub.Get();
            border = b_red.Get();
            bw = 1.4f;
        } else if (hov || foc) {
            fill = hov ? b_hov.Get() : (opt.accent_primary ? b_asub.Get() : b_card.Get());
            border = (hov || foc) ? b_acc.Get() : b_bdr.Get();
            bw = foc ? 1.5f : 1.1f;
        }
        dc->FillRoundedRectangle(D2D1::RoundedRect(orc, 8, 8), fill);
        dc->DrawRoundedRectangle(D2D1::RoundedRect(orc, 8, 8), border, bw);

        // Key index badge (1..5)
        const D2D1_RECT_F kbadge{orc.left + 12.0f, orc.top + 13.0f, orc.left + 34.0f, orc.top + 35.0f};
        dc->FillRoundedRectangle(D2D1::RoundedRect(kbadge, 5, 5),
                                 opt.danger_tone ? b_rsub.Get() : ((foc || hov) ? b_acc.Get() : b_asub.Get()));
        txt(std::to_wstring(i + 1), kbadge, st->f_center.Get(),
            opt.danger_tone ? b_red.Get() : ((foc || hov) ? b_wht.Get() : b_acc.Get()));

        txt(opt.title, D2D1::RectF(orc.left + 44.0f, orc.top + 6.0f, orc.right - 14.0f, orc.top + 27.0f),
            st->f_h2.Get(), opt.danger_tone ? b_red.Get() : b_txt.Get());
        txt(opt.subtitle, D2D1::RectF(orc.left + 44.0f, orc.top + 27.0f, orc.right - 14.0f, orc.bottom - 5.0f),
            st->f_small.Get(), b_mut.Get());

        y += opt_h + opt_gap;
    }

    // Footer bar: "Apply to all" toggle + "Cancel transfer" button
    const float fy = H - 48.0f;
    const D2D1_RECT_F chk_r{pad, fy + 4.0f, W - 134.0f, fy + 36.0f};
    const bool hov_chk = hit(chk_r, CflHitKind::ToggleApplyAll);
    if (hov_chk) dc->FillRoundedRectangle(D2D1::RoundedRect(chk_r, 6, 6), b_hov.Get());
    const D2D1_RECT_F box_r{chk_r.left + 6.0f, chk_r.top + 7.0f, chk_r.left + 24.0f, chk_r.top + 25.0f};
    dc->FillRoundedRectangle(D2D1::RoundedRect(box_r, 4, 4), st->apply_to_all ? b_acc.Get() : b_card.Get());
    dc->DrawRoundedRectangle(D2D1::RoundedRect(box_r, 4, 4), st->apply_to_all ? b_acc.Get() : b_bdr.Get(), 1.2f);
    if (st->apply_to_all) {
        txt(L"✓", box_r, st->f_center.Get(), b_wht.Get());
    }
    txt(L"对本次传输后续所有同类冲突执行相同操作 (A)",
        D2D1::RectF(box_r.right + 8.0f, chk_r.top + 5.0f, chk_r.right - 4.0f, chk_r.bottom - 4.0f),
        st->f_small.Get(), st->apply_to_all ? b_acc.Get() : b_txt.Get());

    const D2D1_RECT_F cancel_r{W - 118.0f, fy + 4.0f, W - pad, fy + 36.0f};
    const bool hov_cancel = hit(cancel_r, CflHitKind::BtnCancel);
    dc->FillRoundedRectangle(D2D1::RoundedRect(cancel_r, 7, 7), hov_cancel ? b_rsub.Get() : b_card.Get());
    dc->DrawRoundedRectangle(D2D1::RoundedRect(cancel_r, 7, 7), hov_cancel ? b_red.Get() : b_bdr.Get(), 1.0f);
    txt(L"取消传输", cancel_r, st->f_center.Get(), hov_cancel ? b_red.Get() : b_txt.Get());

    st->host.EndDraw(true);
}

void SelectOptionAndClose(HWND hwnd, ConflictDlgState* st, size_t opt_idx) {
    if (!st || opt_idx >= st->options.size()) return;
    st->chosen_action = st->options[opt_idx].action;
    st->done = true;
    DestroyWindow(hwnd);
}

void HandleConflictClick(HWND hwnd, ConflictDlgState* st, float x, float y) {
    if (!st) return;
    for (int i = static_cast<int>(st->hits.size()) - 1; i >= 0; --i) {
        const auto& h = st->hits[static_cast<size_t>(i)];
        if (x < h.r.left || x > h.r.right || y < h.r.top || y > h.r.bottom) continue;
        switch (h.kind) {
            case CflHitKind::CaptionClose:
            case CflHitKind::BtnCancel:
                st->chosen_action = ops::ConflictAction::Cancel;
                st->done = true;
                DestroyWindow(hwnd);
                return;
            case CflHitKind::ToggleApplyAll:
                st->apply_to_all = !st->apply_to_all;
                RenderConflictDlg(st);
                return;
            case CflHitKind::Option0:
            case CflHitKind::Option1:
            case CflHitKind::Option2:
            case CflHitKind::Option3:
            case CflHitKind::Option4: {
                const size_t idx = static_cast<size_t>(
                    static_cast<uint8_t>(h.kind) - static_cast<uint8_t>(CflHitKind::Option0));
                SelectOptionAndClose(hwnd, st, idx);
                return;
            }
            default:
                break;
        }
    }
}

LRESULT CALLBACK ConflictDlgProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = reinterpret_cast<ConflictDlgState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
        case WM_NCCREATE: {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
            return TRUE;
        }
        case WM_NCCALCSIZE:
            return wp ? 0 : DefWindowProcW(hwnd, msg, wp, lp);
        case WM_NCACTIVATE:
            return DefWindowProcW(hwnd, msg, TRUE, lp);
        case WM_NCHITTEST: {
            if (!st) break;
            POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            ScreenToClient(hwnd, &pt);
            const float sc = 96.0f / st->host.Dpi();
            const float x = pt.x * sc, y = pt.y * sc;
            if (y < 38.0f) {
                for (const auto& h : st->hits) {
                    if (x >= h.r.left && x <= h.r.right && y >= h.r.top && y <= h.r.bottom) return HTCLIENT;
                }
                return HTCAPTION;
            }
            return HTCLIENT;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            BeginPaint(hwnd, &ps);
            RenderConflictDlg(st);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_MOUSEMOVE:
            if (st) {
                const float sc = 96.0f / st->host.Dpi();
                const float x = GET_X_LPARAM(lp) * sc, y = GET_Y_LPARAM(lp) * sc;
                int nh = -1;
                for (int i = static_cast<int>(st->hits.size()) - 1; i >= 0; --i) {
                    const auto& r = st->hits[static_cast<size_t>(i)].r;
                    if (x >= r.left && x <= r.right && y >= r.top && y <= r.bottom) { nh = i; break; }
                }
                if (nh != st->hover_idx) {
                    st->hover_idx = nh;
                    if (nh >= 0) {
                        const auto hk = st->hits[static_cast<size_t>(nh)].kind;
                        if (hk >= CflHitKind::Option0 && hk <= CflHitKind::Option4) {
                            st->focused_opt = static_cast<int>(
                                static_cast<uint8_t>(hk) - static_cast<uint8_t>(CflHitKind::Option0));
                        }
                    }
                    RenderConflictDlg(st);
                }
            }
            return 0;
        case WM_LBUTTONUP:
            if (st) {
                const float sc = 96.0f / st->host.Dpi();
                HandleConflictClick(hwnd, st, GET_X_LPARAM(lp) * sc, GET_Y_LPARAM(lp) * sc);
            }
            return 0;
        case WM_KEYDOWN:
            if (st) {
                if (wp == VK_ESCAPE) {
                    st->chosen_action = ops::ConflictAction::Cancel;
                    st->done = true;
                    DestroyWindow(hwnd);
                    return 0;
                }
                if (wp == VK_UP && !st->options.empty()) {
                    st->focused_opt = (st->focused_opt + static_cast<int>(st->options.size()) - 1) %
                                      static_cast<int>(st->options.size());
                    RenderConflictDlg(st);
                    return 0;
                }
                if (wp == VK_DOWN && !st->options.empty()) {
                    st->focused_opt = (st->focused_opt + 1) % static_cast<int>(st->options.size());
                    RenderConflictDlg(st);
                    return 0;
                }
                if (wp == VK_RETURN || wp == VK_SPACE) {
                    if (st->focused_opt >= 0 && st->focused_opt < static_cast<int>(st->options.size())) {
                        SelectOptionAndClose(hwnd, st, static_cast<size_t>(st->focused_opt));
                    }
                    return 0;
                }
                if (wp == 'A' || wp == 'a') {
                    st->apply_to_all = !st->apply_to_all;
                    RenderConflictDlg(st);
                    return 0;
                }
                if (wp >= '1' && wp <= '5') {
                    const size_t idx = static_cast<size_t>(wp - '1');
                    if (idx < st->options.size()) {
                        SelectOptionAndClose(hwnd, st, idx);
                    }
                    return 0;
                }
            }
            break;
        case WM_CLOSE:
            if (st) {
                st->chosen_action = ops::ConflictAction::Cancel;
                st->done = true;
            }
            DestroyWindow(hwnd);
            return 0;
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace

ops::ConflictResolution ShowBlinkConflictDialog(
    HWND owner,
    const ops::TransferConflictInfo& info,
    const core::ThemeConfig& theme,
    const core::ThemePalette& palette) {
    static bool reg = false;
    if (!reg) {
        WNDCLASSEXW wc{sizeof(wc)};
        wc.style = CS_DBLCLKS;
        wc.lpfnWndProc = ConflictDlgProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = L"BlinkConflictGlassDlg";
        RegisterClassExW(&wc);
        reg = true;
    }

    ConflictDlgState st;
    st.info = info;
    st.theme = theme;
    st.pal = palette;
    BuildConflictOptions(st);

    const float dip_w = 560.0f;
    const float dip_h = 186.0f + static_cast<float>(st.options.size()) * 57.0f + 54.0f;
    const float dpi = static_cast<float>((owner && IsWindow(owner)) ? GetDpiForWindow(owner) : 96);
    const int win_w = static_cast<int>(dip_w * dpi / 96.0f);
    const int win_h = static_cast<int>(dip_h * dpi / 96.0f);

    RECT orc{};
    if (owner && IsWindow(owner)) GetWindowRect(owner, &orc);
    const int wx = (owner && IsWindow(owner)) ? (orc.left + (orc.right - orc.left - win_w) / 2) : CW_USEDEFAULT;
    const int wy = (owner && IsWindow(owner)) ? (orc.top + (orc.bottom - orc.top - win_h) / 2) : CW_USEDEFAULT;

    const DWORD style = (WS_OVERLAPPEDWINDOW & ~WS_SYSMENU & ~WS_MAXIMIZEBOX & ~WS_MINIMIZEBOX & ~WS_THICKFRAME) | WS_CLIPCHILDREN;
    HWND dlg = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP, L"BlinkConflictGlassDlg", L"Blink — 同名冲突确认", style,
                               wx, wy, win_w, win_h, owner, nullptr, GetModuleHandleW(nullptr), &st);
    if (!dlg) return {ops::ConflictAction::Cancel, false};
    st.hwnd = dlg;

    if (!st.host.Initialize(dlg, static_cast<uint32_t>(win_w), static_cast<uint32_t>(win_h), dpi)) {
        DestroyWindow(dlg);
        return {ops::ConflictAction::Cancel, false};
    }
    st.host.ApplyWindowBackdrop(dlg, theme.backdrop, palette.is_dark, theme.glass_intensity, theme.surface_opacity, false);
    st.f_title  = st.host.CreateTextFormat(L"Segoe UI Variable Text", 15.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    st.f_h2     = st.host.CreateTextFormat(L"Segoe UI Variable Text", 13.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    st.f_body   = st.host.CreateTextFormat(L"Segoe UI Variable Text", 12.5f, DWRITE_FONT_WEIGHT_NORMAL);
    st.f_small  = st.host.CreateTextFormat(L"Segoe UI Variable Text", 11.5f, DWRITE_FONT_WEIGHT_NORMAL);
    st.f_center = st.host.CreateTextFormat(L"Segoe UI Variable Text", 12.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);
    ApplyEllipsisTrimming(st.host, st.f_title.Get());
    ApplyEllipsisTrimming(st.host, st.f_h2.Get());
    ApplyEllipsisTrimming(st.host, st.f_body.Get());
    ApplyEllipsisTrimming(st.host, st.f_small.Get());

    SetWindowPos(dlg, nullptr, 0, 0, 0, 0, SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER);
    if (owner && IsWindow(owner)) EnableWindow(owner, FALSE);
    ui::ShowGlassWindow(dlg, SW_SHOW, [&st]() { RenderConflictDlg(&st); }, &st.host);
    SetForegroundWindow(dlg);
    SetFocus(dlg);

    MSG m{};
    while (!st.done && GetMessageW(&m, nullptr, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    if (owner && IsWindow(owner)) {
        EnableWindow(owner, TRUE);
        SetForegroundWindow(owner);
    }
    return {st.chosen_action, st.apply_to_all};
}

} // namespace blink::app

#include "FolderPickerDialog.h"
#include "Blink/Core/FileBrowser.h"
#include "Blink/UI/DCompHost.h"

#include <windowsx.h>

#include <algorithm>
#include <string>
#include <vector>

namespace blink::app {

namespace {

enum class FpHitKind : uint8_t {
    None = 0,
    CaptionClose,
    BtnUp,
    SidePlace,
    SideDrive,
    DirRow,
    BtnOk,
    BtnCancel
};

struct FpHit {
    D2D1_RECT_F r{};
    FpHitKind kind = FpHitKind::None;
    int param = 0;
};

struct FolderPickerState {
    std::wstring title;
    core::ThemeConfig theme;
    core::ThemePalette pal;
    std::vector<core::KnownPlace> places;
    std::vector<core::DriveInfo> drives;
    std::wstring current_dir;
    std::vector<std::wstring> subdirs;
    int selected_row = -1;
    float scroll_y = 0.0f;
    float max_scroll = 0.0f;
    int hover_idx = -1;
    std::vector<FpHit> hits;
    bool accepted = false;
    bool done = false;
    std::wstring chosen_path;

    ui::DCompHost host;
    ui::ComPtr<IDWriteTextFormat> f_title, f_body, f_small, f_center;
};

void LoadSubdirs(FolderPickerState* st, const std::wstring& dir) {
    st->current_dir = dir;
    st->subdirs.clear();
    st->selected_row = -1;
    st->scroll_y = 0.0f;
    if (dir.empty()) return;
    const auto listing = core::EnumerateDirectory(dir, false);
    for (const auto& e : listing.entries) {
        if (e.is_directory) st->subdirs.push_back(e.name);
    }
    std::sort(st->subdirs.begin(), st->subdirs.end(), [](const std::wstring& a, const std::wstring& b) {
        return _wcsicmp(a.c_str(), b.c_str()) < 0;
    });
}

std::wstring ActiveSelectionPath(const FolderPickerState* st) {
    if (st->selected_row >= 0 && st->selected_row < static_cast<int>(st->subdirs.size())) {
        return core::JoinPath(st->current_dir, st->subdirs[static_cast<size_t>(st->selected_row)]);
    }
    return st->current_dir;
}

void RenderFolderPicker(FolderPickerState* st) {
    if (!st) return;
    ID2D1DeviceContext* dc = st->host.BeginDraw();
    if (!dc) return;

    const float W = st->host.WidthDip();
    const float H = st->host.HeightDip();
    const auto& p = st->pal;
    dc->Clear(D2D1::ColorF(p.window_tint.r, p.window_tint.g, p.window_tint.b, p.window_tint.a));

    auto b_rail = st->host.CreateBrush(p.sidebar_bg);
    auto b_card = st->host.CreateBrush(p.card_bg);
    auto b_hov = st->host.CreateBrush(p.card_hover);
    auto b_bdr = st->host.CreateBrush(p.border);
    auto b_txt = st->host.CreateBrush(p.text_primary);
    auto b_mut = st->host.CreateBrush(p.text_secondary);
    auto b_acc = st->host.CreateBrush(p.accent);
    auto b_asub = st->host.CreateBrush(p.accent_subtle);
    auto b_red = st->host.CreateBrush(p.danger);
    auto b_wht = st->host.CreateBrush({1.0f, 1.0f, 1.0f, 1.0f});

    st->hits.clear();
    auto hit = [&](D2D1_RECT_F r, FpHitKind k, int param = 0) -> bool {
        const int idx = static_cast<int>(st->hits.size());
        st->hits.push_back({r, k, param});
        return idx == st->hover_idx;
    };
    auto txt = [&](const std::wstring& s, D2D1_RECT_F r, IDWriteTextFormat* f, ID2D1Brush* b) {
        dc->DrawTextW(s.c_str(), static_cast<UINT32>(s.size()), f, r, b, D2D1_DRAW_TEXT_OPTIONS_CLIP);
    };
    auto pill = [&](D2D1_RECT_F r, const std::wstring& lbl, FpHitKind k, bool primary) {
        const bool h = hit(r, k);
        dc->FillRoundedRectangle(D2D1::RoundedRect(r, 7, 7), primary ? b_acc.Get() : (h ? b_hov.Get() : b_card.Get()));
        if (!primary) dc->DrawRoundedRectangle(D2D1::RoundedRect(r, 7, 7), b_bdr.Get(), 1.0f);
        txt(lbl, r, st->f_center.Get(), primary ? b_wht.Get() : b_txt.Get());
    };

    const float rail_w = 176.0f;
    const float head_h = 44.0f;
    const float foot_y = H - 56.0f;

    // Left Rail (Places + Drives)
    dc->FillRectangle(D2D1::RectF(0, 0, rail_w, H), b_rail.Get());
    dc->DrawLine(D2D1::Point2F(rail_w, 0), D2D1::Point2F(rail_w, H), b_bdr.Get(), 1.0f);
    txt(st->title, D2D1::RectF(16, 12, rail_w - 8, 38), st->f_title.Get(), b_txt.Get());

    float sy = 52.0f;
    txt(L"快速访问", D2D1::RectF(16, sy, rail_w - 10, sy + 20), st->f_small.Get(), b_mut.Get());
    sy += 24.0f;
    for (int i = 0; i < static_cast<int>(st->places.size()) && sy + 30 < foot_y; ++i) {
        const D2D1_RECT_F r{10, sy, rail_w - 10, sy + 28};
        const bool sel = (_wcsicmp(st->current_dir.c_str(), st->places[static_cast<size_t>(i)].path.c_str()) == 0);
        const bool h = hit(r, FpHitKind::SidePlace, i);
        if (sel) dc->FillRoundedRectangle(D2D1::RoundedRect(r, 7, 7), b_asub.Get());
        else if (h) dc->FillRoundedRectangle(D2D1::RoundedRect(r, 7, 7), b_hov.Get());
        txt(st->places[static_cast<size_t>(i)].name, D2D1::RectF(r.left + 12, r.top, r.right - 8, r.bottom),
            st->f_small.Get(), sel ? b_acc.Get() : b_txt.Get());
        sy += 30.0f;
    }
    sy += 8.0f;
    txt(L"本机磁盘", D2D1::RectF(16, sy, rail_w - 10, sy + 20), st->f_small.Get(), b_mut.Get());
    sy += 24.0f;
    for (int i = 0; i < static_cast<int>(st->drives.size()) && sy + 30 < H - 12; ++i) {
        const auto& d = st->drives[static_cast<size_t>(i)];
        const D2D1_RECT_F r{10, sy, rail_w - 10, sy + 28};
        const bool sel = (_wcsicmp(st->current_dir.c_str(), d.root.c_str()) == 0);
        const bool h = hit(r, FpHitKind::SideDrive, i);
        if (sel) dc->FillRoundedRectangle(D2D1::RoundedRect(r, 7, 7), b_asub.Get());
        else if (h) dc->FillRoundedRectangle(D2D1::RoundedRect(r, 7, 7), b_hov.Get());
        txt(d.label + L" (" + d.root.substr(0, 2) + L")", D2D1::RectF(r.left + 12, r.top, r.right - 8, r.bottom),
            st->f_small.Get(), sel ? b_acc.Get() : b_txt.Get());
        sy += 30.0f;
    }

    // Top bar (Up button + current path + Close button)
    const float rx = rail_w + 16.0f;
    const float rw = W - rx - 16.0f;
    pill({rx, 10, rx + 70, 36}, L"⬆ 上级", FpHitKind::BtnUp, false);
    const D2D1_RECT_F path_r{rx + 78, 10, W - 52, 36};
    dc->FillRoundedRectangle(D2D1::RoundedRect(path_r, 7, 7), b_card.Get());
    dc->DrawRoundedRectangle(D2D1::RoundedRect(path_r, 7, 7), b_bdr.Get(), 0.8f);
    txt(st->current_dir, D2D1::RectF(path_r.left + 10, path_r.top, path_r.right - 10, path_r.bottom), st->f_small.Get(), b_txt.Get());
    const D2D1_RECT_F close_r{W - 44, 8, W - 10, 36};
    const bool hc = hit(close_r, FpHitKind::CaptionClose);
    if (hc) dc->FillRoundedRectangle(D2D1::RoundedRect(close_r, 6, 6), b_red.Get());
    txt(L"✕", close_r, st->f_center.Get(), hc ? b_wht.Get() : b_mut.Get());

    // Directory list card
    const D2D1_RECT_F list_r{rx, head_h + 6, rx + rw, foot_y - 10};
    dc->FillRoundedRectangle(D2D1::RoundedRect(list_r, 10, 10), b_card.Get());
    dc->DrawRoundedRectangle(D2D1::RoundedRect(list_r, 10, 10), b_bdr.Get(), 1.0f);
    const float row_h = 34.0f;
    const float content_h = static_cast<float>(st->subdirs.size()) * row_h + 12.0f;
    st->max_scroll = std::max(0.0f, content_h - (list_r.bottom - list_r.top));
    st->scroll_y = std::clamp(st->scroll_y, 0.0f, st->max_scroll);

    dc->PushAxisAlignedClip(list_r, D2D1_ANTIALIAS_MODE_ALIASED);
    if (st->subdirs.empty()) {
        txt(L"此目录下无子文件夹（可直接点击下方「选择此目录」共享当前路径）", list_r, st->f_center.Get(), b_mut.Get());
    }
    for (int i = 0; i < static_cast<int>(st->subdirs.size()); ++i) {
        const float y = list_r.top + 6.0f + i * row_h - st->scroll_y;
        if (y + row_h < list_r.top || y > list_r.bottom) continue;
        const D2D1_RECT_F rr{list_r.left + 6, y, list_r.right - 6, y + row_h - 2};
        const bool sel = (st->selected_row == i);
        const bool h = hit(rr, FpHitKind::DirRow, i);
        if (sel) {
            dc->FillRoundedRectangle(D2D1::RoundedRect(rr, 7, 7), b_asub.Get());
            dc->DrawRoundedRectangle(D2D1::RoundedRect(rr, 7, 7), b_acc.Get(), 1.0f);
        } else if (h) {
            dc->FillRoundedRectangle(D2D1::RoundedRect(rr, 7, 7), b_hov.Get());
        }
        txt(L"📁  " + st->subdirs[static_cast<size_t>(i)], D2D1::RectF(rr.left + 12, rr.top, rr.right - 12, rr.bottom),
            st->f_body.Get(), sel ? b_acc.Get() : b_txt.Get());
    }
    dc->PopAxisAlignedClip();

    // Footer
    dc->DrawLine(D2D1::Point2F(rail_w, foot_y), D2D1::Point2F(W, foot_y), b_bdr.Get(), 1.0f);
    txt(L"将选择：" + ActiveSelectionPath(st), D2D1::RectF(rx, foot_y + 12, W - 210, foot_y + 42), st->f_small.Get(), b_mut.Get());
    pill({W - 202, foot_y + 12, W - 124, foot_y + 44}, L"取消", FpHitKind::BtnCancel, false);
    pill({W - 116, foot_y + 12, W - 16, foot_y + 44}, L"选择此目录", FpHitKind::BtnOk, true);

    st->host.EndDraw(true);
}

LRESULT CALLBACK FolderPickerProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = reinterpret_cast<FolderPickerState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
        case WM_NCCREATE: {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
            return TRUE;
        }
        case WM_NCCALCSIZE: return wp ? 0 : DefWindowProcW(hwnd, msg, wp, lp);
        case WM_NCACTIVATE: return DefWindowProcW(hwnd, msg, TRUE, lp);
        case WM_NCHITTEST: {
            if (!st) break;
            POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            ScreenToClient(hwnd, &pt);
            const float sc = 96.0f / st->host.Dpi();
            const float x = pt.x * sc, y = pt.y * sc;
            if (y < 42.0f) {
                for (const auto& h : st->hits) {
                    if (x >= h.r.left && x <= h.r.right && y >= h.r.top && y <= h.r.bottom) return HTCLIENT;
                }
                return HTCAPTION;
            }
            return HTCLIENT;
        }
        case WM_ERASEBKGND: return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            BeginPaint(hwnd, &ps);
            RenderFolderPicker(st);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_MOUSEWHEEL:
            if (st) {
                const float delta = -static_cast<float>(GET_WHEEL_DELTA_WPARAM(wp)) / 120.0f * 96.0f;
                st->scroll_y = std::clamp(st->scroll_y + delta, 0.0f, st->max_scroll);
                RenderFolderPicker(st);
            }
            return 0;
        case WM_MOUSEMOVE:
            if (st) {
                const float sc = 96.0f / st->host.Dpi();
                const float x = GET_X_LPARAM(lp) * sc, y = GET_Y_LPARAM(lp) * sc;
                int nh = -1;
                for (int i = static_cast<int>(st->hits.size()) - 1; i >= 0; --i) {
                    const auto& r = st->hits[static_cast<size_t>(i)].r;
                    if (x >= r.left && x <= r.right && y >= r.top && y <= r.bottom) { nh = i; break; }
                }
                if (nh != st->hover_idx) { st->hover_idx = nh; RenderFolderPicker(st); }
            }
            return 0;
        case WM_LBUTTONDBLCLK:
            if (st) {
                const float sc = 96.0f / st->host.Dpi();
                const float x = GET_X_LPARAM(lp) * sc, y = GET_Y_LPARAM(lp) * sc;
                for (int i = static_cast<int>(st->hits.size()) - 1; i >= 0; --i) {
                    const auto& h = st->hits[static_cast<size_t>(i)];
                    if (h.kind == FpHitKind::DirRow && x >= h.r.left && x <= h.r.right && y >= h.r.top && y <= h.r.bottom) {
                        if (h.param >= 0 && h.param < static_cast<int>(st->subdirs.size())) {
                            LoadSubdirs(st, core::JoinPath(st->current_dir, st->subdirs[static_cast<size_t>(h.param)]));
                            RenderFolderPicker(st);
                        }
                        return 0;
                    }
                }
            }
            return 0;
        case WM_LBUTTONUP:
            if (st) {
                const float sc = 96.0f / st->host.Dpi();
                const float x = GET_X_LPARAM(lp) * sc, y = GET_Y_LPARAM(lp) * sc;
                for (int i = static_cast<int>(st->hits.size()) - 1; i >= 0; --i) {
                    const auto& h = st->hits[static_cast<size_t>(i)];
                    if (x < h.r.left || x > h.r.right || y < h.r.top || y > h.r.bottom) continue;
                    switch (h.kind) {
                        case FpHitKind::CaptionClose:
                        case FpHitKind::BtnCancel:
                            st->done = true; DestroyWindow(hwnd); return 0;
                        case FpHitKind::BtnUp: {
                            const std::wstring par = core::ParentDirectoryPath(st->current_dir);
                            if (!par.empty() && par != st->current_dir) LoadSubdirs(st, par);
                            RenderFolderPicker(st);
                            return 0;
                        }
                        case FpHitKind::SidePlace:
                            if (h.param >= 0 && h.param < static_cast<int>(st->places.size())) {
                                LoadSubdirs(st, st->places[static_cast<size_t>(h.param)].path);
                                RenderFolderPicker(st);
                            }
                            return 0;
                        case FpHitKind::SideDrive:
                            if (h.param >= 0 && h.param < static_cast<int>(st->drives.size())) {
                                LoadSubdirs(st, st->drives[static_cast<size_t>(h.param)].root);
                                RenderFolderPicker(st);
                            }
                            return 0;
                        case FpHitKind::DirRow:
                            st->selected_row = h.param;
                            RenderFolderPicker(st);
                            return 0;
                        case FpHitKind::BtnOk:
                            st->chosen_path = ActiveSelectionPath(st);
                            st->accepted = !st->chosen_path.empty();
                            st->done = true;
                            DestroyWindow(hwnd);
                            return 0;
                        default: break;
                    }
                }
            }
            return 0;
        case WM_KEYDOWN:
            if (wp == VK_ESCAPE && st) { st->done = true; DestroyWindow(hwnd); return 0; }
            break;
        case WM_CLOSE:
            if (st) st->done = true;
            DestroyWindow(hwnd);
            return 0;
        default: break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace

bool ShowBlinkFolderPicker(HWND owner, const core::ThemeConfig& theme, const core::ThemePalette& palette,
                           std::wstring& out_path, const std::wstring& title) {
    static bool reg = false;
    if (!reg) {
        WNDCLASSEXW wc{sizeof(wc)};
        wc.style = CS_DBLCLKS;
        wc.lpfnWndProc = FolderPickerProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = L"BlinkFolderPickerGlass";
        RegisterClassExW(&wc);
        reg = true;
    }

    FolderPickerState st;
    st.title = title;
    st.theme = theme;
    st.pal = palette;
    st.places = core::EnumerateKnownPlaces();
    st.places.erase(std::remove_if(st.places.begin(), st.places.end(), [](const core::KnownPlace& pl) {
        return core::IsRecycleBinPath(pl.path);
    }), st.places.end());
    st.drives = core::EnumerateDrives();
    if (!st.drives.empty()) LoadSubdirs(&st, st.drives[0].root);
    else if (!st.places.empty()) LoadSubdirs(&st, st.places[0].path);

    const float dpi = static_cast<float>(owner ? GetDpiForWindow(owner) : 96);
    const int win_w = static_cast<int>(660.0f * dpi / 96.0f);
    const int win_h = static_cast<int>(460.0f * dpi / 96.0f);
    RECT orc{};
    if (owner) GetWindowRect(owner, &orc);
    const int wx = owner ? (orc.left + (orc.right - orc.left - win_w) / 2) : CW_USEDEFAULT;
    const int wy = owner ? (orc.top + (orc.bottom - orc.top - win_h) / 2) : CW_USEDEFAULT;

    const DWORD style = (WS_OVERLAPPEDWINDOW & ~WS_SYSMENU & ~WS_MAXIMIZEBOX & ~WS_MINIMIZEBOX & ~WS_THICKFRAME) | WS_CLIPCHILDREN;
    HWND dlg = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP, L"BlinkFolderPickerGlass", title.c_str(), style,
                               wx, wy, win_w, win_h, owner, nullptr, GetModuleHandleW(nullptr), &st);
    if (!dlg) return false;
    if (!st.host.Initialize(dlg, static_cast<uint32_t>(win_w), static_cast<uint32_t>(win_h), dpi)) {
        DestroyWindow(dlg);
        return false;
    }
    st.host.ApplyWindowBackdrop(dlg, theme.backdrop, palette.is_dark, theme.glass_intensity, theme.surface_opacity, false);
    st.f_title = st.host.CreateTextFormat(L"Segoe UI Variable Text", 15.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    st.f_body = st.host.CreateTextFormat(L"Segoe UI Variable Text", 13.5f, DWRITE_FONT_WEIGHT_NORMAL);
    st.f_small = st.host.CreateTextFormat(L"Segoe UI Variable Text", 12.0f, DWRITE_FONT_WEIGHT_NORMAL);
    st.f_center = st.host.CreateTextFormat(L"Segoe UI Variable Text", 12.5f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_CENTER);

    SetWindowPos(dlg, nullptr, 0, 0, 0, 0, SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER);
    if (owner) EnableWindow(owner, FALSE);
    ui::ShowGlassWindow(dlg, SW_SHOW, [&st]() { RenderFolderPicker(&st); }, &st.host);

    MSG m{};
    while (!st.done && GetMessageW(&m, nullptr, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessage(&m);
    }
    if (owner) { EnableWindow(owner, TRUE); SetForegroundWindow(owner); }
    if (st.accepted) out_path = st.chosen_path;
    return st.accepted;
}

} // namespace blink::app

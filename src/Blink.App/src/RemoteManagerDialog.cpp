#include "RemoteManagerDialog.h"
#include "Blink/UI/DCompHost.h"

#include <dwmapi.h>
#include <windowsx.h>

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

namespace blink::app {

namespace {

enum class RmHitKind : uint8_t {
    None = 0,
    CaptionClose,
    BtnAddRemote,
    BtnClose,
    RowToggleMount,
    RowOpenMounted,
    RowOpenRemote,
    RowEditRemote,
    RowDeleteRemote
};

struct RmHit {
    D2D1_RECT_F r{};
    RmHitKind kind = RmHitKind::None;
    int param = 0;
};

struct RemoteMgrState {
    core::ThemeConfig theme;
    core::ThemePalette pal;
    RemoteManagerCallbacks cbs;
    std::vector<remote::RemoteProfile> profiles;
    int hover_idx = -1;
    float scroll_y = 0.0f;
    float max_scroll = 0.0f;
    std::wstring toast;
    std::vector<RmHit> hits;

    HWND hwnd = nullptr;
    ui::DCompHost host;
    ui::ComPtr<IDWriteTextFormat> f_title, f_h2, f_body, f_small, f_center;
};

HWND g_remote_mgr_hwnd = nullptr;

const wchar_t* ProtocolLabel(remote::RemoteProtocol proto) {
    switch (proto) {
        case remote::RemoteProtocol::WebDav: return L"WebDAV";
        case remote::RemoteProtocol::Sftp: return L"SFTP";
        case remote::RemoteProtocol::Smb: return L"SMB";
    }
    return L"NET";
}

void ReloadProfiles(RemoteMgrState* st) {
    if (!st) return;
    if (st->cbs.get_profiles) {
        st->profiles = st->cbs.get_profiles();
    }
}

void RenderRemoteMgr(RemoteMgrState* st) {
    if (!st) return;
    auto* dc = st->host.BeginDraw();
    if (!dc) return;

    const float W = st->host.WidthDip();
    const float H = st->host.HeightDip();
    st->hits.clear();

    const auto& p = st->pal;
    auto b_tint = st->host.CreateBrush(p.window_tint);
    auto b_card = st->host.CreateBrush(p.card_bg);
    auto b_hov = st->host.CreateBrush(p.card_hover);
    auto b_bdr = st->host.CreateBrush(p.border);
    auto b_txt = st->host.CreateBrush(p.text_primary);
    auto b_mut = st->host.CreateBrush(p.text_secondary);
    auto b_acc = st->host.CreateBrush(p.accent);
    auto b_asub = st->host.CreateBrush(p.accent_subtle);
    auto b_wht = st->host.CreateBrush({1.0f, 1.0f, 1.0f, 1.0f});
    auto b_red = st->host.CreateBrush(p.danger);
    auto b_ok = st->host.CreateBrush({0.18f, 0.76f, 0.48f, 1.0f});

    dc->Clear(D2D1::ColorF(0, 0.0f));
    dc->FillRectangle(D2D1::RectF(0, 0, W, H), b_tint.Get());

    auto hit = [&](const D2D1_RECT_F& r, RmHitKind k, int param = 0) -> bool {
        const int idx = static_cast<int>(st->hits.size());
        st->hits.push_back({r, k, param});
        return idx == st->hover_idx;
    };
    auto txt = [&](const std::wstring& s, const D2D1_RECT_F& r, IDWriteTextFormat* f, ID2D1Brush* br) {
        dc->DrawTextW(s.c_str(), static_cast<UINT32>(s.size()), f, r, br, D2D1_DRAW_TEXT_OPTIONS_CLIP);
    };
    auto card = [&](const D2D1_RECT_F& r) {
        dc->FillRoundedRectangle(D2D1::RoundedRect(r, 10, 10), b_card.Get());
        dc->DrawRoundedRectangle(D2D1::RoundedRect(r, 10, 10), b_bdr.Get(), 0.9f);
    };
    auto pill = [&](const D2D1_RECT_F& r, const std::wstring& lbl, RmHitKind k, int param, bool primary, bool danger = false) {
        const bool hov = hit(r, k, param);
        ID2D1Brush* fill = primary ? b_acc.Get()
            : (danger && hov ? b_red.Get() : (hov ? b_hov.Get() : b_card.Get()));
        dc->FillRoundedRectangle(D2D1::RoundedRect(r, 7, 7), fill);
        if (!primary && !(danger && hov)) {
            dc->DrawRoundedRectangle(D2D1::RoundedRect(r, 7, 7), b_bdr.Get(), 0.9f);
        }
        ID2D1Brush* fg = (primary || (danger && hov)) ? b_wht.Get() : (danger ? b_red.Get() : b_txt.Get());
        txt(lbl, r, st->f_center.Get(), fg);
    };

    // Title Bar
    txt(L"Blink 远端存储与本地挂载", D2D1::RectF(20, 14, W - 210, 42), st->f_title.Get(), b_txt.Get());
    pill({W - 196.0f, 12.0f, W - 56.0f, 38.0f}, L"＋ 添加远端存储", RmHitKind::BtnAddRemote, 0, true);

    const D2D1_RECT_F close_r{W - 44.0f, 10.0f, W - 12.0f, 38.0f};
    const bool hov_close = hit(close_r, RmHitKind::CaptionClose);
    if (hov_close) dc->FillRoundedRectangle(D2D1::RoundedRect(close_r, 6, 6), b_red.Get());
    txt(L"✕", close_r, st->f_center.Get(), hov_close ? b_wht.Get() : b_mut.Get());

    // Summary Strip
    const bool winfsp_ok = remote::IsWinFspAvailable();
    const auto mounted = remote::ListMountedRemoteDrives();
    const D2D1_RECT_F sum_r{20, 52, W - 20, 98};
    card(sum_r);
    dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(sum_r.left + 20, sum_r.top + 23), 4.5f, 4.5f),
                    winfsp_ok ? b_ok.Get() : b_mut.Get());
    wchar_t sbuf[160]{};
    swprintf_s(sbuf, L"WinFsp 驱动：%s   ·   已配置 %zu 个远端存储   ·   已挂载本地磁盘 %zu 个",
               winfsp_ok ? L"已就绪（支持 WebDAV / SFTP 本地盘符挂载）" : L"未安装（仅支持内置直连浏览）",
               st->profiles.size(), mounted.size());
    txt(sbuf, D2D1::RectF(sum_r.left + 34, sum_r.top + 10, sum_r.right - 16, sum_r.bottom - 8),
        st->f_small.Get(), b_txt.Get());

    // Scrollable Remote Storage List
    const float foot_y = H - 56.0f;
    const D2D1_RECT_F vp{20, 110, W - 20, foot_y - 12};
    card(vp);

    const float row_h = 68.0f;
    const float content_h = static_cast<float>(st->profiles.size()) * row_h + 16.0f;
    st->max_scroll = std::max(0.0f, content_h - (vp.bottom - vp.top));
    st->scroll_y = std::clamp(st->scroll_y, 0.0f, st->max_scroll);

    dc->PushAxisAlignedClip(vp, D2D1_ANTIALIAS_MODE_ALIASED);
    if (st->profiles.empty()) {
        txt(L"尚未添加远端存储。点击右上角「＋ 添加远端存储」配置 WebDAV / SFTP / SMB。",
            D2D1::RectF(vp.left + 20, vp.top + 28, vp.right - 20, vp.top + 60),
            st->f_body.Get(), b_mut.Get());
    } else {
        for (size_t i = 0; i < st->profiles.size(); ++i) {
            const float ry = vp.top + 8.0f + static_cast<float>(i) * row_h - st->scroll_y;
            if (ry + row_h < vp.top || ry > vp.bottom) continue;
            if (i > 0) {
                dc->DrawLine(D2D1::Point2F(vp.left + 16, ry), D2D1::Point2F(vp.right - 16, ry), b_bdr.Get(), 0.7f);
            }

            const auto& prof = st->profiles[i];
            const bool can_mount = (prof.protocol == remote::RemoteProtocol::WebDav ||
                                    prof.protocol == remote::RemoteProtocol::Sftp);
            const std::wstring mdrv = can_mount ? remote::GetMountedRemoteDriveLetter(prof.name) : L"";
            const bool is_mounted = !mdrv.empty();

            // Protocol badge
            const D2D1_RECT_F pbadge{vp.left + 16, ry + 14, vp.left + 74, ry + 36};
            dc->FillRoundedRectangle(D2D1::RoundedRect(pbadge, 5, 5), is_mounted ? b_asub.Get() : b_hov.Get());
            txt(ProtocolLabel(prof.protocol), pbadge, st->f_center.Get(), is_mounted ? b_acc.Get() : b_mut.Get());

            // Name & Endpoint
            const float right_ctrl_left = vp.right - 294.0f;
            txt(prof.name, D2D1::RectF(vp.left + 84, ry + 10, right_ctrl_left - 8, ry + 36), st->f_h2.Get(), b_txt.Get());
            std::wstring sub = prof.endpoint;
            if (!prof.remote_root.empty() && prof.remote_root != L"/") sub += L"  (" + prof.remote_root + L")";
            txt(sub, D2D1::RectF(vp.left + 84, ry + 37, right_ctrl_left - 8, ry + 58), st->f_small.Get(), b_mut.Get());

            // Right-side action controls (visible inside clip)
            if (ry + 16.0f >= vp.top && ry + 52.0f <= vp.bottom) {
                if (can_mount) {
                    const std::wstring m_lbl = is_mounted ? (L"● 挂载本地 " + mdrv) : L"挂载本地";
                    pill({vp.right - 286, ry + 18, vp.right - 170, ry + 48}, m_lbl,
                         RmHitKind::RowToggleMount, static_cast<int>(i), is_mounted);
                }
                if (is_mounted) {
                    pill({vp.right - 162, ry + 18, vp.right - 104, ry + 48}, L"打开盘符",
                         RmHitKind::RowOpenMounted, static_cast<int>(i), false);
                } else {
                    pill({vp.right - 162, ry + 18, vp.right - 104, ry + 48}, L"打开",
                         RmHitKind::RowOpenRemote, static_cast<int>(i), false);
                }
                pill({vp.right - 98, ry + 18, vp.right - 52, ry + 48}, L"编辑",
                     RmHitKind::RowEditRemote, static_cast<int>(i), false);
                pill({vp.right - 46, ry + 18, vp.right - 14, ry + 48}, L"✕",
                     RmHitKind::RowDeleteRemote, static_cast<int>(i), false, true);
            }
        }
    }
    dc->PopAxisAlignedClip();

    // Footer
    dc->DrawLine(D2D1::Point2F(0, foot_y), D2D1::Point2F(W, foot_y), b_bdr.Get(), 1.0f);
    if (!st->toast.empty()) {
        txt(st->toast, D2D1::RectF(20, foot_y + 14, W - 124, H - 10), st->f_small.Get(), b_acc.Get());
    }
    pill({W - 108, foot_y + 12, W - 20, foot_y + 44}, L"关闭", RmHitKind::BtnClose, 0, false);

    st->host.EndDraw(true);
}

LRESULT CALLBACK RemoteMgrWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = reinterpret_cast<RemoteMgrState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
        case WM_NCCALCSIZE:
            return wp ? 0 : DefWindowProcW(hwnd, msg, wp, lp);
        case WM_SIZE:
            if (st && wp != SIZE_MINIMIZED && st->host.Context()) {
                const uint32_t nw = static_cast<uint32_t>(std::max<int>(1, LOWORD(lp)));
                const uint32_t nh = static_cast<uint32_t>(std::max<int>(1, HIWORD(lp)));
                st->host.Resize(nw, nh, static_cast<float>(GetDpiForWindow(hwnd)));
                RenderRemoteMgr(st);
            }
            return 0;
        case WM_NCACTIVATE:
            return DefWindowProcW(hwnd, msg, TRUE, lp);
        case WM_NCHITTEST: {
            if (!st) return HTCLIENT;
            POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            ScreenToClient(hwnd, &pt);
            const float sc = 96.0f / st->host.Dpi();
            const float x = pt.x * sc, y = pt.y * sc;
            if (y < 46.0f) {
                for (const auto& h : st->hits) {
                    if (x >= h.r.left && x <= h.r.right && y >= h.r.top && y <= h.r.bottom) return HTCLIENT;
                }
                return HTCAPTION;
            }
            return HTCLIENT;
        }
        case WM_MOUSEMOVE:
            if (st) {
                const float sc = 96.0f / st->host.Dpi();
                const float x = GET_X_LPARAM(lp) * sc, y = GET_Y_LPARAM(lp) * sc;
                int hov = -1;
                for (int i = static_cast<int>(st->hits.size()) - 1; i >= 0; --i) {
                    const auto& r = st->hits[static_cast<size_t>(i)].r;
                    if (x >= r.left && x <= r.right && y >= r.top && y <= r.bottom) { hov = i; break; }
                }
                if (hov != st->hover_idx) { st->hover_idx = hov; RenderRemoteMgr(st); }
            }
            return 0;
        case WM_LBUTTONUP:
            if (st) {
                const float sc = 96.0f / st->host.Dpi();
                const float x = GET_X_LPARAM(lp) * sc, y = GET_Y_LPARAM(lp) * sc;
                for (int i = static_cast<int>(st->hits.size()) - 1; i >= 0; --i) {
                    const auto h = st->hits[static_cast<size_t>(i)];
                    if (x < h.r.left || x > h.r.right || y < h.r.top || y > h.r.bottom) continue;
                    switch (h.kind) {
                        case RmHitKind::CaptionClose:
                        case RmHitKind::BtnClose:
                            DestroyWindow(hwnd);
                            return 0;
                        case RmHitKind::BtnAddRemote:
                            if (st->cbs.on_add_remote) st->cbs.on_add_remote();
                            ReloadProfiles(st);
                            RenderRemoteMgr(st);
                            return 0;
                        case RmHitKind::RowToggleMount:
                            if (st->cbs.on_toggle_mount) st->cbs.on_toggle_mount(h.param);
                            ReloadProfiles(st);
                            RenderRemoteMgr(st);
                            return 0;
                        case RmHitKind::RowOpenMounted:
                            if (h.param >= 0 && h.param < static_cast<int>(st->profiles.size())) {
                                const std::wstring drv = remote::GetMountedRemoteDriveLetter(st->profiles[static_cast<size_t>(h.param)].name);
                                if (!drv.empty() && st->cbs.on_open_mounted_drive) {
                                    st->cbs.on_open_mounted_drive(drv);
                                }
                            }
                            return 0;
                        case RmHitKind::RowOpenRemote:
                            if (st->cbs.on_open_remote) st->cbs.on_open_remote(h.param);
                            return 0;
                        case RmHitKind::RowEditRemote:
                            if (st->cbs.on_edit_remote) st->cbs.on_edit_remote(h.param);
                            ReloadProfiles(st);
                            RenderRemoteMgr(st);
                            return 0;
                        case RmHitKind::RowDeleteRemote:
                            if (st->cbs.on_delete_remote) st->cbs.on_delete_remote(h.param);
                            ReloadProfiles(st);
                            RenderRemoteMgr(st);
                            return 0;
                        default:
                            break;
                    }
                }
            }
            return 0;
        case WM_MOUSEWHEEL:
            if (st && st->max_scroll > 0.0f) {
                const int delta = GET_WHEEL_DELTA_WPARAM(wp);
                const float step = -static_cast<float>(delta) / 120.0f * 64.0f;
                st->scroll_y = std::clamp(st->scroll_y + step, 0.0f, st->max_scroll);
                RenderRemoteMgr(st);
            }
            return 0;
        case WM_KEYDOWN:
            if (wp == VK_ESCAPE) { DestroyWindow(hwnd); return 0; }
            break;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            BeginPaint(hwnd, &ps);
            if (st) RenderRemoteMgr(st);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_CLOSE:
            DestroyWindow(hwnd);
            return 0;
        case WM_NCDESTROY:
            if (g_remote_mgr_hwnd == hwnd) g_remote_mgr_hwnd = nullptr;
            if (st) {
                SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
                delete st;
            }
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace

void OpenModelessRemoteManagerDialog(
    HWND owner,
    const core::ThemeConfig& theme,
    const core::ThemePalette& palette,
    const RemoteManagerCallbacks& cbs) {
    if (g_remote_mgr_hwnd && IsWindow(g_remote_mgr_hwnd)) {
        if (auto* st = reinterpret_cast<RemoteMgrState*>(GetWindowLongPtrW(g_remote_mgr_hwnd, GWLP_USERDATA))) {
            st->theme = theme;
            st->pal = palette;
            st->cbs = cbs;
            ReloadProfiles(st);
            st->host.ApplyWindowBackdrop(g_remote_mgr_hwnd, theme.backdrop, palette.is_dark,
                                         theme.glass_intensity, theme.surface_opacity);
            RenderRemoteMgr(st);
        }
        ShowWindow(g_remote_mgr_hwnd, SW_SHOW);
        if (IsIconic(g_remote_mgr_hwnd)) ShowWindow(g_remote_mgr_hwnd, SW_RESTORE);
        SetForegroundWindow(g_remote_mgr_hwnd);
        return;
    }

    HINSTANCE inst = GetModuleHandleW(nullptr);
    static bool cls_ok = false;
    if (!cls_ok) {
        WNDCLASSEXW wc{sizeof(wc)};
        wc.style = CS_HREDRAW | CS_VREDRAW;
        wc.lpfnWndProc = RemoteMgrWndProc;
        wc.hInstance = inst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = L"BlinkV2RemoteMgrGlassDlg";
        RegisterClassExW(&wc);
        cls_ok = true;
    }

    auto* st = new RemoteMgrState();
    st->theme = theme;
    st->pal = palette;
    st->cbs = cbs;
    ReloadProfiles(st);

    const float dpi = owner ? static_cast<float>(GetDpiForWindow(owner)) : 96.0f;
    const float sc = dpi / 96.0f;
    const int w = static_cast<int>(760.0f * sc);
    const int h = static_cast<int>(520.0f * sc);
    RECT orc{100, 100, 1100, 760};
    if (owner) GetWindowRect(owner, &orc);
    const int x = orc.left + ((orc.right - orc.left) - w) / 2 + 28;
    const int y = orc.top + ((orc.bottom - orc.top) - h) / 2 + 24;

    // Strip WS_SYSMENU so Win11 DWM never draws duplicate native _ / □ / × over our custom close button!
    const DWORD style = (WS_OVERLAPPEDWINDOW & ~WS_SYSMENU & ~WS_MAXIMIZEBOX & ~WS_THICKFRAME) | WS_CLIPCHILDREN;
    HWND hwnd = CreateWindowExW(
        WS_EX_NOREDIRECTIONBITMAP,
        L"BlinkV2RemoteMgrGlassDlg", L"Blink 远端存储与本地挂载",
        style, x, y, w, h, nullptr, nullptr, inst, nullptr);
    if (!hwnd) {
        delete st;
        return;
    }
    st->hwnd = hwnd;
    g_remote_mgr_hwnd = hwnd;
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));

    // Trigger WM_NCCALCSIZE BEFORE GetClientRect so SwapChain covers 100% of the frameless window!
    SetWindowPos(hwnd, nullptr, 0, 0, 0, 0, SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER);
    RECT rc{};
    GetClientRect(hwnd, &rc);
    st->host.Initialize(hwnd, static_cast<uint32_t>(std::max<LONG>(1, rc.right - rc.left)),
                        static_cast<uint32_t>(std::max<LONG>(1, rc.bottom - rc.top)), dpi);
    st->host.ApplyWindowBackdrop(hwnd, theme.backdrop, palette.is_dark,
                                 theme.glass_intensity, theme.surface_opacity);

    st->f_title = st->host.CreateTextFormat(L"Microsoft YaHei UI", 16.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    st->f_h2 = st->host.CreateTextFormat(L"Microsoft YaHei UI", 13.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    st->f_body = st->host.CreateTextFormat(L"Microsoft YaHei UI", 12.5f, DWRITE_FONT_WEIGHT_NORMAL);
    st->f_small = st->host.CreateTextFormat(L"Microsoft YaHei UI", 11.2f, DWRITE_FONT_WEIGHT_NORMAL);
    st->f_center = st->host.CreateTextFormat(L"Microsoft YaHei UI", 11.8f, DWRITE_FONT_WEIGHT_MEDIUM,
                                             DWRITE_TEXT_ALIGNMENT_CENTER);

    // Pre-present first frame & flush DWM BEFORE ShowWindow so Win11 open animation includes frosted glass!
    RenderRemoteMgr(st);
    DwmFlush();
    ShowWindow(hwnd, SW_SHOW);
    SetForegroundWindow(hwnd);
}

void SyncRemoteManagerDialogTheme(const core::ThemeConfig& theme, const core::ThemePalette& palette) {
    if (!g_remote_mgr_hwnd || !IsWindow(g_remote_mgr_hwnd)) return;
    if (auto* st = reinterpret_cast<RemoteMgrState*>(GetWindowLongPtrW(g_remote_mgr_hwnd, GWLP_USERDATA))) {
        st->theme = theme;
        st->pal = palette;
        st->host.ApplyWindowBackdrop(g_remote_mgr_hwnd, theme.backdrop, palette.is_dark,
                                     theme.glass_intensity, theme.surface_opacity);
        RenderRemoteMgr(st);
    }
}

void RefreshRemoteManagerDialogIfOpen(const std::wstring& toast) {
    if (!g_remote_mgr_hwnd || !IsWindow(g_remote_mgr_hwnd)) return;
    if (auto* st = reinterpret_cast<RemoteMgrState*>(GetWindowLongPtrW(g_remote_mgr_hwnd, GWLP_USERDATA))) {
        ReloadProfiles(st);
        if (!toast.empty()) st->toast = toast;
        RenderRemoteMgr(st);
    }
}

void CloseRemoteManagerDialogIfOpen() {
    if (g_remote_mgr_hwnd && IsWindow(g_remote_mgr_hwnd)) {
        DestroyWindow(g_remote_mgr_hwnd);
    }
    g_remote_mgr_hwnd = nullptr;
}

} // namespace blink::app

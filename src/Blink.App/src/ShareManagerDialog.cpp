#include "ShareManagerDialog.h"
#include "Blink/UI/DCompHost.h"

#include <d2d1.h>
#include <dwrite.h>
#include <dwmapi.h>
#include <shlobj.h>
#include <windowsx.h>

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

namespace blink::app {

namespace {

enum class ShareHitKind : uint8_t {
    None = 0,
    TabNav,
    ToggleEnable,
    ModeWebDav,
    ModeBrowserOnly,
    CopyQuickLan,
    CopyQuickPub,
    AddFolderBtn,
    ShareToggleRo,
    ShareCopyLan,
    ShareCopyPub,
    ShareRemove,
    ToggleAuth,
    TempCopyLan,
    TempCopyPub,
    TempRevoke,
    BtnSave,
    BtnCancel
};

struct ShareHit {
    D2D1_RECT_F r{};
    ShareHitKind kind = ShareHitKind::None;
    int param = 0;
};

struct UiCols {
    D2D1_COLOR_F bg, rail, card, card_hover, input_bg, border, rim, text, muted, accent, accent_sub, green, danger, white;
    COLORREF caption_rgb, edit_bg_rgb, edit_fg_rgb;
};

D2D1_COLOR_F ToD2DCol(const core::ColorRgba& c) {
    return D2D1::ColorF(c.r, c.g, c.b, c.a);
}

D2D1_COLOR_F BlendOverBase(const core::ColorRgba& fg, const D2D1_COLOR_F& base) {
    const float a = std::clamp(fg.a, 0.0f, 1.0f);
    return D2D1::ColorF(fg.r * a + base.r * (1.0f - a),
                        fg.g * a + base.g * (1.0f - a),
                        fg.b * a + base.b * (1.0f - a), 1.0f);
}

COLORREF ToColorRef(const D2D1_COLOR_F& c) {
    return RGB(static_cast<BYTE>(std::clamp(c.r * 255.0f, 0.0f, 255.0f)),
               static_cast<BYTE>(std::clamp(c.g * 255.0f, 0.0f, 255.0f)),
               static_cast<BYTE>(std::clamp(c.b * 255.0f, 0.0f, 255.0f)));
}

UiCols MakeCols(const core::ThemePalette& pal) {
    const D2D1_COLOR_F base = pal.is_dark ? D2D1::ColorF(0x111319) : D2D1::ColorF(0xF3F5FA);
    const D2D1_COLOR_F bg = BlendOverBase(pal.window_tint, base);
    const D2D1_COLOR_F rail = BlendOverBase(pal.sidebar_bg, bg);
    const D2D1_COLOR_F card = BlendOverBase(pal.card_bg, bg);
    const D2D1_COLOR_F hov = BlendOverBase(pal.card_hover, bg);
    const D2D1_COLOR_F in_bg = pal.is_dark ? D2D1::ColorF(0x0E1016) : D2D1::ColorF(0xF8FAFC);
    const D2D1_COLOR_F rim = pal.is_dark ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.11f) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.85f);
    return {
        bg, rail, card, hov, in_bg, ToD2DCol(pal.border), rim,
        ToD2DCol(pal.text_primary), ToD2DCol(pal.text_secondary),
        ToD2DCol(pal.accent), ToD2DCol(pal.accent_subtle),
        pal.is_dark ? D2D1::ColorF(0x22C55E) : D2D1::ColorF(0x16A34A),
        ToD2DCol(pal.danger), D2D1::ColorF(0xFFFFFF),
        ToColorRef(bg), ToColorRef(in_bg), ToColorRef(ToD2DCol(pal.text_primary))
    };
}

struct ShareDlgState {
    remote::ShareConfig work;
    remote::ShareConfig* out = nullptr;
    core::ThemePalette palette;
    bool accepted = false;
    bool done = false;
    int tab = 0; // 0=服务与网络, 1=共享文件夹, 2=账号与直链
    float dpi_scale = 1.0f;
    float w_dip = 760.0f;
    float h_dip = 530.0f;
    int hover_idx = -1;
    std::wstring toast;
    std::vector<ShareHit> hits;

    ui::ComPtr<ID2D1Factory> d2d;
    ui::ComPtr<ID2D1HwndRenderTarget> rt;
    ui::ComPtr<IDWriteFactory> dw;
    ui::ComPtr<IDWriteTextFormat> f_title, f_h2, f_body, f_small, f_center;

    HWND ed_port = nullptr, ed_domain = nullptr, ed_user = nullptr, ed_pass = nullptr;
    HFONT edit_font = nullptr;
    HBRUSH br_edit = nullptr;
};

void CopyClipText(HWND owner, const std::wstring& text) {
    if (text.empty()) return;
    if (OpenClipboard(owner)) {
        EmptyClipboard();
        const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
        if (HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, bytes)) {
            if (void* p = GlobalLock(h)) {
                std::memcpy(p, text.c_str(), bytes);
                GlobalUnlock(h);
                if (!SetClipboardData(CF_UNICODETEXT, h)) GlobalFree(h);
            } else GlobalFree(h);
        }
        CloseClipboard();
    }
}

std::wstring ReadEdit(HWND ed) {
    if (!ed) return {};
    wchar_t buf[512]{};
    GetWindowTextW(ed, buf, static_cast<int>(std::size(buf)));
    return buf;
}

void PullEdits(ShareDlgState* st) {
    const int p = _wtoi(ReadEdit(st->ed_port).c_str());
    if (p >= 1024 && p <= 65535) st->work.port = static_cast<uint16_t>(p);
    st->work.public_domain = ReadEdit(st->ed_domain);
    const std::wstring u = ReadEdit(st->ed_user);
    st->work.username = u.empty() ? L"blink" : u;
    st->work.password = ReadEdit(st->ed_pass);
}

void PickAndAddFolder(HWND hwnd, ShareDlgState* st) {
    IFileDialog* fd = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&fd)))) {
        DWORD opts = 0;
        fd->GetOptions(&opts);
        fd->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
        fd->SetTitle(L"选择要加入共享中心的文件夹或磁盘");
        if (SUCCEEDED(fd->Show(hwnd))) {
            IShellItem* item = nullptr;
            if (SUCCEEDED(fd->GetResult(&item)) && item) {
                PWSTR path = nullptr;
                if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path) {
                    remote::ShareItem si{remote::SanitizeShareAlias(path), path, true, true};
                    int suf = 2;
                    std::wstring base = si.alias;
                    auto exists = [&](const std::wstring& a) {
                        for (const auto& x : st->work.shares) {
                            if (_wcsicmp(x.alias.c_str(), a.c_str()) == 0) return true;
                        }
                        return false;
                    };
                    while (exists(si.alias)) si.alias = base + L"_" + std::to_wstring(suf++);
                    st->work.shares.push_back(std::move(si));
                    st->toast = L"已添加共享目录";
                    CoTaskMemFree(path);
                }
                item->Release();
            }
        }
        fd->Release();
    }
}

void SyncEditPositions(ShareDlgState* st) {
    auto place = [&](HWND ed, bool show, float x, float y, float w, float h) {
        if (!ed) return;
        const float s = st->dpi_scale;
        MoveWindow(ed, static_cast<int>(x * s), static_cast<int>(y * s),
                   static_cast<int>(w * s), static_cast<int>(h * s), TRUE);
        ShowWindow(ed, show ? SW_SHOW : SW_HIDE);
    };
    const float cx = 204.0f;
    const float cw = st->w_dip - cx - 20.0f;
    place(st->ed_port, st->tab == 0, cx + 18.0f, 274.0f, 110.0f, 22.0f);
    place(st->ed_domain, st->tab == 0, cx + 164.0f, 274.0f, cw - 182.0f, 22.0f);
    place(st->ed_user, st->tab == 2 && st->work.require_auth, cx + 18.0f, 166.0f, 200.0f, 22.0f);
    place(st->ed_pass, st->tab == 2 && st->work.require_auth, cx + 250.0f, 166.0f, cw - 268.0f, 22.0f);
}

void RenderShareDlg(HWND hwnd, ShareDlgState* st) {
    if (!st || !st->d2d || !st->dw) return;
    RECT cr{};
    GetClientRect(hwnd, &cr);
    const UINT pw = static_cast<UINT>(std::max<LONG>(1, cr.right - cr.left));
    const UINT ph = static_cast<UINT>(std::max<LONG>(1, cr.bottom - cr.top));
    if (!st->rt) {
        auto props = D2D1::RenderTargetProperties();
        props.dpiX = 96.0f * st->dpi_scale;
        props.dpiY = 96.0f * st->dpi_scale;
        st->d2d->CreateHwndRenderTarget(props, D2D1::HwndRenderTargetProperties(hwnd, D2D1::SizeU(pw, ph)), &st->rt);
    }
    if (!st->rt) return;
    st->w_dip = static_cast<float>(pw) / st->dpi_scale;
    st->h_dip = static_cast<float>(ph) / st->dpi_scale;

    const UiCols c = MakeCols(st->palette);
    auto* rt = st->rt.Get();
    auto br = [&](const D2D1_COLOR_F& col) {
        ui::ComPtr<ID2D1SolidColorBrush> b;
        rt->CreateSolidColorBrush(col, &b);
        return b;
    };
    auto b_rail = br(c.rail), b_card = br(c.card), b_hov = br(c.card_hover), b_in = br(c.input_bg);
    auto b_bdr = br(c.border), b_txt = br(c.text), b_mut = br(c.muted), b_acc = br(c.accent);
    auto b_asub = br(c.accent_sub), b_grn = br(c.green), b_red = br(c.danger), b_wht = br(c.white);

    st->hits.clear();
    auto hit = [&](D2D1_RECT_F r, ShareHitKind k, int p = 0) -> bool {
        const int idx = static_cast<int>(st->hits.size());
        st->hits.push_back({r, k, p});
        return idx == st->hover_idx;
    };
    auto txt = [&](const std::wstring& s, D2D1_RECT_F r, IDWriteTextFormat* f, ID2D1Brush* b) {
        rt->DrawTextW(s.c_str(), static_cast<UINT32>(s.size()), f, r, b, D2D1_DRAW_TEXT_OPTIONS_CLIP);
    };
    auto draw_toggle = [&](float x, float y, bool on, ShareHitKind k) {
        D2D1_RECT_F tr{x, y, x + 42.0f, y + 22.0f};
        hit(tr, k);
        rt->FillRoundedRectangle(D2D1::RoundedRect(tr, 11.0f, 11.0f), on ? b_acc.Get() : b_bdr.Get());
        const float kx = on ? (x + 31.0f) : (x + 11.0f);
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(kx, y + 11.0f), 8.0f, 8.0f), b_wht.Get());
    };
    auto draw_pill = [&](D2D1_RECT_F r, const std::wstring& label, ShareHitKind k, int p, bool primary, bool danger = false) {
        const bool h = hit(r, k, p);
        ID2D1Brush* fill = primary ? b_acc.Get() : (h ? b_hov.Get() : b_card.Get());
        rt->FillRoundedRectangle(D2D1::RoundedRect(r, 7.0f, 7.0f), fill);
        if (!primary) rt->DrawRoundedRectangle(D2D1::RoundedRect(r, 7.0f, 7.0f), danger && h ? b_red.Get() : b_bdr.Get(), 1.0f);
        txt(label, r, st->f_center.Get(), primary ? b_wht.Get() : (danger ? b_red.Get() : b_txt.Get()));
    };

    rt->BeginDraw();
    rt->Clear(c.bg);

    // 1. Left fnOS/DSM Navigation Rail
    const float rail_w = 186.0f;
    const float foot_y = st->h_dip - 58.0f;
    rt->FillRectangle(D2D1::RectF(0, 0, rail_w, st->h_dip), b_rail.Get());
    rt->DrawLine(D2D1::Point2F(rail_w, 0), D2D1::Point2F(rail_w, st->h_dip), b_bdr.Get(), 1.0f);

    txt(L"Blink 共享中心", D2D1::RectF(18, 18, rail_w - 12, 44), st->f_title.Get(), b_txt.Get());
    const D2D1_RECT_F st_pill{18, 48, rail_w - 18, 72};
    rt->FillRoundedRectangle(D2D1::RoundedRect(st_pill, 12.0f, 12.0f), b_card.Get());
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(30, 60), 4.0f, 4.0f), st->work.enabled ? b_grn.Get() : b_mut.Get());
    txt(st->work.enabled ? (L"运行中 · :" + std::to_wstring(st->work.port)) : L"服务未开启",
        D2D1::RectF(40, 48, st_pill.right - 8, 72), st->f_small.Get(), st->work.enabled ? b_txt.Get() : b_mut.Get());

    const wchar_t* nav_labels[] = {L"服务与网络", L"共享文件夹", L"账号与直链"};
    for (int i = 0; i < 3; ++i) {
        const float ny = 92.0f + i * 42.0f;
        const D2D1_RECT_F nr{12, ny, rail_w - 12, ny + 36.0f};
        const bool sel = (st->tab == i);
        const bool hov = hit(nr, ShareHitKind::TabNav, i);
        if (sel) {
            rt->FillRoundedRectangle(D2D1::RoundedRect(nr, 8.0f, 8.0f), b_asub.Get());
            rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(nr.left, nr.top + 8, nr.left + 3.5f, nr.bottom - 8), 2, 2), b_acc.Get());
        } else if (hov) {
            rt->FillRoundedRectangle(D2D1::RoundedRect(nr, 8.0f, 8.0f), b_hov.Get());
        }
        txt(nav_labels[i], D2D1::RectF(nr.left + 16, nr.top, nr.right - 8, nr.bottom),
            st->f_body.Get(), sel ? b_acc.Get() : b_txt.Get());
    }

    // 2. Right Content Panel
    const float cx = rail_w + 18.0f;
    const float cw = st->w_dip - cx - 20.0f;
    const std::wstring lan_ip = remote::PickPrimaryLanIp();

    if (st->tab == 0) {
        txt(L"服务与网络设置", D2D1::RectF(cx, 18, cx + cw, 44), st->f_title.Get(), b_txt.Get());

        // Master Switch Card
        const D2D1_RECT_F c1{cx, 54, cx + cw, 118};
        rt->FillRoundedRectangle(D2D1::RoundedRect(c1, 10, 10), b_card.Get());
        rt->DrawRoundedRectangle(D2D1::RoundedRect(c1, 10, 10), b_bdr.Get(), 1.0f);
        txt(L"开启 Blink 文件共享服务", D2D1::RectF(c1.left + 16, c1.top + 12, c1.right - 70, c1.top + 34), st->f_h2.Get(), b_txt.Get());
        txt(L"仅开启后才监听端口并允许同局域网 Blink 设备搜索发现", D2D1::RectF(c1.left + 16, c1.top + 36, c1.right - 70, c1.bottom - 8), st->f_small.Get(), b_mut.Get());
        draw_toggle(c1.right - 58, c1.top + 21, st->work.enabled, ShareHitKind::ToggleEnable);

        // Sharing Mode Segmented Cards
        const float half = (cw - 12.0f) * 0.5f;
        auto mode_card = [&](D2D1_RECT_F r, bool active, ShareHitKind k, const wchar_t* t, const wchar_t* sub) {
            const bool hov = hit(r, k);
            rt->FillRoundedRectangle(D2D1::RoundedRect(r, 10, 10), active ? b_asub.Get() : (hov ? b_hov.Get() : b_card.Get()));
            rt->DrawRoundedRectangle(D2D1::RoundedRect(r, 10, 10), active ? b_acc.Get() : b_bdr.Get(), active ? 1.5f : 1.0f);
            txt(t, D2D1::RectF(r.left + 14, r.top + 12, r.right - 14, r.top + 34), st->f_h2.Get(), active ? b_acc.Get() : b_txt.Get());
            txt(sub, D2D1::RectF(r.left + 14, r.top + 36, r.right - 14, r.bottom - 10), st->f_small.Get(), b_mut.Get());
        };
        mode_card({cx, 130, cx + half, 206}, st->work.enable_webdav, ShareHitKind::ModeWebDav,
                  L"完整文件共享（WebDAV + 浏览器）", L"Blink 互连 & Windows 资源管理器原生直连");
        mode_card({cx + half + 12, 130, cx + cw, 206}, !st->work.enable_webdav, ShareHitKind::ModeBrowserOnly,
                  L"仅浏览器下载模式", L"关闭 WebDAV，仅允许通过网页与临时直链下载");

        // Port & Public Domain Card
        const D2D1_RECT_F c3{cx, 218, cx + cw, 318};
        rt->FillRoundedRectangle(D2D1::RoundedRect(c3, 10, 10), b_card.Get());
        rt->DrawRoundedRectangle(D2D1::RoundedRect(c3, 10, 10), b_bdr.Get(), 1.0f);
        txt(L"监听端口", D2D1::RectF(c3.left + 16, c3.top + 14, c3.left + 140, c3.top + 34), st->f_small.Get(), b_mut.Get());
        txt(L"公网 / 内网穿透域名（可选，如 https://nas.me:8443）", D2D1::RectF(c3.left + 160, c3.top + 14, c3.right - 16, c3.top + 34), st->f_small.Get(), b_mut.Get());
        const D2D1_RECT_F ip1{c3.left + 14, 268, c3.left + 134, 302};
        const D2D1_RECT_F ip2{c3.left + 160, 268, c3.right - 14, 302};
        rt->FillRoundedRectangle(D2D1::RoundedRect(ip1, 7, 7), b_in.Get());
        rt->DrawRoundedRectangle(D2D1::RoundedRect(ip1, 7, 7), b_bdr.Get(), 1.0f);
        rt->FillRoundedRectangle(D2D1::RoundedRect(ip2, 7, 7), b_in.Get());
        rt->DrawRoundedRectangle(D2D1::RoundedRect(ip2, 7, 7), b_bdr.Get(), 1.0f);

        // Quick Access Address Card
        const D2D1_RECT_F c4{cx, 330, cx + cw, 434};
        rt->FillRoundedRectangle(D2D1::RoundedRect(c4, 10, 10), b_card.Get());
        rt->DrawRoundedRectangle(D2D1::RoundedRect(c4, 10, 10), b_bdr.Get(), 1.0f);
        txt(L"快速访问地址", D2D1::RectF(c4.left + 16, c4.top + 12, c4.right - 16, c4.top + 34), st->f_h2.Get(), b_txt.Get());
        const std::wstring lan_u = remote::BuildShareLanUrl(st->work, L"", st->work.enable_webdav);
        txt(L"局域网：" + lan_u, D2D1::RectF(c4.left + 16, c4.top + 38, c4.right - 16, c4.top + 58), st->f_small.Get(), b_mut.Get());
        draw_pill({c4.left + 16, c4.top + 64, c4.left + 156, c4.top + 92}, L"复制局域网地址", ShareHitKind::CopyQuickLan, 0, false);
        draw_pill({c4.left + 166, c4.top + 64, c4.left + 306, c4.top + 92}, L"复制公网域名地址", ShareHitKind::CopyQuickPub, 0, false);
    } else if (st->tab == 1) {
        txt(L"共享文件夹 / 磁盘", D2D1::RectF(cx, 18, cx + cw - 130, 44), st->f_title.Get(), b_txt.Get());
        draw_pill({cx + cw - 128, 16, cx + cw, 44}, L"+ 添加共享目录", ShareHitKind::AddFolderBtn, 0, true);
        float y = 58.0f;
        if (st->work.shares.empty()) {
            const D2D1_RECT_F emp{cx, y, cx + cw, y + 110};
            rt->FillRoundedRectangle(D2D1::RoundedRect(emp, 10, 10), b_card.Get());
            rt->DrawRoundedRectangle(D2D1::RoundedRect(emp, 10, 10), b_bdr.Get(), 1.0f);
            txt(L"尚未添加任何共享文件夹，点击右上角「+ 添加共享目录」或右键任意文件夹/磁盘开启共享",
                emp, st->f_center.Get(), b_mut.Get());
        }
        for (int i = 0; i < static_cast<int>(st->work.shares.size()) && y + 66.0f < foot_y; ++i) {
            const auto& sh = st->work.shares[static_cast<size_t>(i)];
            const D2D1_RECT_F row{cx, y, cx + cw, y + 62.0f};
            rt->FillRoundedRectangle(D2D1::RoundedRect(row, 10, 10), b_card.Get());
            rt->DrawRoundedRectangle(D2D1::RoundedRect(row, 10, 10), b_bdr.Get(), 1.0f);
            txt(sh.alias, D2D1::RectF(row.left + 14, row.top + 9, row.right - 260, row.top + 31), st->f_h2.Get(), b_txt.Get());
            txt(sh.local_path, D2D1::RectF(row.left + 14, row.top + 33, row.right - 260, row.bottom - 8), st->f_small.Get(), b_mut.Get());
            draw_pill({row.right - 252, row.top + 17, row.right - 196, row.top + 45}, sh.read_only ? L"只读" : L"读写", ShareHitKind::ShareToggleRo, i, !sh.read_only);
            draw_pill({row.right - 188, row.top + 17, row.right - 118, row.top + 45}, L"局域网", ShareHitKind::ShareCopyLan, i, false);
            draw_pill({row.right - 110, row.top + 17, row.right - 46, row.top + 45}, L"公网", ShareHitKind::ShareCopyPub, i, false);
            draw_pill({row.right - 38, row.top + 17, row.right - 10, row.top + 45}, L"×", ShareHitKind::ShareRemove, i, false, true);
            y += 70.0f;
        }
    } else {
        txt(L"独立账号与单文件临时直链", D2D1::RectF(cx, 18, cx + cw, 44), st->f_title.Get(), b_txt.Get());

        // Account Card
        const D2D1_RECT_F ac{cx, 54, cx + cw, st->work.require_auth ? 210.0f : 122.0f};
        rt->FillRoundedRectangle(D2D1::RoundedRect(ac, 10, 10), b_card.Get());
        rt->DrawRoundedRectangle(D2D1::RoundedRect(ac, 10, 10), b_bdr.Get(), 1.0f);
        txt(L"启用 Blink 独立账号密码验证", D2D1::RectF(ac.left + 16, ac.top + 12, ac.right - 70, ac.top + 34), st->f_h2.Get(), b_txt.Get());
        txt(L"与 Windows 账号完全隔离；关闭开关即允许局域网免密访问", D2D1::RectF(ac.left + 16, ac.top + 36, ac.right - 70, ac.top + 56), st->f_small.Get(), b_mut.Get());
        draw_toggle(ac.right - 58, ac.top + 20, st->work.require_auth, ShareHitKind::ToggleAuth);
        if (st->work.require_auth) {
            txt(L"独立用户名", D2D1::RectF(ac.left + 16, 136, ac.left + 220, 156), st->f_small.Get(), b_mut.Get());
            txt(L"独立密码", D2D1::RectF(ac.left + 246, 136, ac.right - 16, 156), st->f_small.Get(), b_mut.Get());
            const D2D1_RECT_F uip{ac.left + 14, 160, ac.left + 224, 194};
            const D2D1_RECT_F pip{ac.left + 246, 160, ac.right - 14, 194};
            rt->FillRoundedRectangle(D2D1::RoundedRect(uip, 7, 7), b_in.Get());
            rt->DrawRoundedRectangle(D2D1::RoundedRect(uip, 7, 7), b_bdr.Get(), 1.0f);
            rt->FillRoundedRectangle(D2D1::RoundedRect(pip, 7, 7), b_in.Get());
            rt->DrawRoundedRectangle(D2D1::RoundedRect(pip, 7, 7), b_bdr.Get(), 1.0f);
        }

        // Temp Links List
        float ty = ac.bottom + 16.0f;
        txt(L"单文件临时浏览器下载直链", D2D1::RectF(cx, ty, cx + cw, ty + 24), st->f_h2.Get(), b_txt.Get());
        ty += 28.0f;
        if (st->work.temp_links.empty()) {
            const D2D1_RECT_F emp{cx, ty, cx + cw, ty + 70};
            rt->FillRoundedRectangle(D2D1::RoundedRect(emp, 10, 10), b_card.Get());
            rt->DrawRoundedRectangle(D2D1::RoundedRect(emp, 10, 10), b_bdr.Get(), 1.0f);
            txt(L"右键任意单个文件 →「生成临时下载直链」即可快速分享给浏览器下载", emp, st->f_center.Get(), b_mut.Get());
        }
        for (int i = 0; i < static_cast<int>(st->work.temp_links.size()) && ty + 52.0f < foot_y; ++i) {
            const auto& tl = st->work.temp_links[static_cast<size_t>(i)];
            const D2D1_RECT_F row{cx, ty, cx + cw, ty + 48.0f};
            rt->FillRoundedRectangle(D2D1::RoundedRect(row, 9, 9), b_card.Get());
            rt->DrawRoundedRectangle(D2D1::RoundedRect(row, 9, 9), b_bdr.Get(), 1.0f);
            txt(tl.file_name, D2D1::RectF(row.left + 12, row.top, row.right - 196, row.bottom), st->f_body.Get(), b_txt.Get());
            draw_pill({row.right - 188, row.top + 10, row.right - 118, row.top + 38}, L"局域网", ShareHitKind::TempCopyLan, i, false);
            draw_pill({row.right - 110, row.top + 10, row.right - 46, row.top + 38}, L"公网", ShareHitKind::TempCopyPub, i, false);
            draw_pill({row.right - 38, row.top + 10, row.right - 10, row.top + 38}, L"×", ShareHitKind::TempRevoke, i, false, true);
            ty += 56.0f;
        }
    }

    // 3. Pinned Bottom Action Bar (never clips at any DPI!)
    rt->DrawLine(D2D1::Point2F(rail_w, foot_y), D2D1::Point2F(st->w_dip, foot_y), b_bdr.Get(), 1.0f);
    if (!st->toast.empty()) {
        txt(st->toast, D2D1::RectF(cx, foot_y + 14, st->w_dip - 230, foot_y + 44), st->f_small.Get(), b_acc.Get());
    }
    draw_pill({st->w_dip - 216, foot_y + 13, st->w_dip - 132, foot_y + 45}, L"取消", ShareHitKind::BtnCancel, 0, false);
    draw_pill({st->w_dip - 122, foot_y + 13, st->w_dip - 20, foot_y + 45}, L"保存并应用", ShareHitKind::BtnSave, 0, true);

    if (rt->EndDraw() == D2DERR_RECREATE_TARGET) st->rt.Reset();
}

void HandleShareClick(HWND hwnd, ShareDlgState* st, float x, float y) {
    for (int i = static_cast<int>(st->hits.size()) - 1; i >= 0; --i) {
        const auto& h = st->hits[static_cast<size_t>(i)];
        if (x < h.r.left || x > h.r.right || y < h.r.top || y > h.r.bottom) continue;
        PullEdits(st);
        switch (h.kind) {
            case ShareHitKind::TabNav:
                st->tab = h.param;
                SyncEditPositions(st);
                InvalidateRect(hwnd, nullptr, FALSE);
                return;
            case ShareHitKind::ToggleEnable:
                st->work.enabled = !st->work.enabled;
                InvalidateRect(hwnd, nullptr, FALSE);
                return;
            case ShareHitKind::ModeWebDav:
                st->work.enable_webdav = true;
                InvalidateRect(hwnd, nullptr, FALSE);
                return;
            case ShareHitKind::ModeBrowserOnly:
                st->work.enable_webdav = false;
                InvalidateRect(hwnd, nullptr, FALSE);
                return;
            case ShareHitKind::CopyQuickLan:
            case ShareHitKind::CopyQuickPub: {
                const std::wstring u = (h.kind == ShareHitKind::CopyQuickLan)
                    ? remote::BuildShareLanUrl(st->work, L"", st->work.enable_webdav)
                    : remote::BuildSharePublicUrl(st->work, L"", st->work.enable_webdav);
                if (u.empty()) st->toast = L"请先填写公网 / 穿透域名";
                else { CopyClipText(hwnd, u); st->toast = L"已复制：" + u; }
                InvalidateRect(hwnd, nullptr, FALSE);
                return;
            }
            case ShareHitKind::AddFolderBtn:
                PickAndAddFolder(hwnd, st);
                InvalidateRect(hwnd, nullptr, FALSE);
                return;
            case ShareHitKind::ShareToggleRo:
                if (h.param >= 0 && h.param < static_cast<int>(st->work.shares.size())) {
                    auto& s = st->work.shares[static_cast<size_t>(h.param)];
                    s.read_only = !s.read_only;
                    st->toast = s.alias + (s.read_only ? L" 已设为只读" : L" 已设为读写");
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return;
            case ShareHitKind::ShareCopyLan:
            case ShareHitKind::ShareCopyPub:
                if (h.param >= 0 && h.param < static_cast<int>(st->work.shares.size())) {
                    const auto& al = st->work.shares[static_cast<size_t>(h.param)].alias;
                    const std::wstring u = (h.kind == ShareHitKind::ShareCopyLan)
                        ? remote::BuildShareLanUrl(st->work, al, st->work.enable_webdav)
                        : remote::BuildSharePublicUrl(st->work, al, st->work.enable_webdav);
                    if (u.empty()) st->toast = L"请先在「服务与网络」填写公网域名";
                    else { CopyClipText(hwnd, u); st->toast = L"已复制：" + u; }
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return;
            case ShareHitKind::ShareRemove:
                if (h.param >= 0 && h.param < static_cast<int>(st->work.shares.size())) {
                    st->work.shares.erase(st->work.shares.begin() + h.param);
                    st->toast = L"已移除共享目录";
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return;
            case ShareHitKind::ToggleAuth:
                st->work.require_auth = !st->work.require_auth;
                SyncEditPositions(st);
                InvalidateRect(hwnd, nullptr, FALSE);
                return;
            case ShareHitKind::TempCopyLan:
            case ShareHitKind::TempCopyPub:
                if (h.param >= 0 && h.param < static_cast<int>(st->work.temp_links.size())) {
                    const auto& tl = st->work.temp_links[static_cast<size_t>(h.param)];
                    const std::wstring u = (h.kind == ShareHitKind::TempCopyLan)
                        ? remote::BuildTempLinkLanUrl(st->work, tl)
                        : remote::BuildTempLinkPublicUrl(st->work, tl);
                    if (u.empty()) st->toast = L"请先在「服务与网络」填写公网域名";
                    else { CopyClipText(hwnd, u); st->toast = L"已复制直链：" + u; }
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return;
            case ShareHitKind::TempRevoke:
                if (h.param >= 0 && h.param < static_cast<int>(st->work.temp_links.size())) {
                    st->work.temp_links.erase(st->work.temp_links.begin() + h.param);
                    st->toast = L"已撤销临时直链";
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return;
            case ShareHitKind::BtnSave:
                if (st->work.enabled && st->work.require_auth && st->work.password.empty()) {
                    st->tab = 2;
                    st->toast = L"已开启独立账号验证，请设置独立密码（或关闭验证开关）";
                    SyncEditPositions(st);
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return;
                }
                if (st->out) *st->out = st->work;
                st->accepted = true;
                st->done = true;
                DestroyWindow(hwnd);
                return;
            case ShareHitKind::BtnCancel:
                st->done = true;
                DestroyWindow(hwnd);
                return;
            default:
                break;
        }
    }
}

LRESULT CALLBACK ShareDlgProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = reinterpret_cast<ShareDlgState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
        case WM_NCCREATE: {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
            return TRUE;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            BeginPaint(hwnd, &ps);
            RenderShareDlg(hwnd, st);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_CTLCOLOREDIT:
            if (st) {
                const UiCols c = MakeCols(st->palette);
                HDC hdc = reinterpret_cast<HDC>(wp);
                SetTextColor(hdc, c.edit_fg_rgb);
                SetBkColor(hdc, c.edit_bg_rgb);
                return reinterpret_cast<LRESULT>(st->br_edit);
            }
            break;
        case WM_MOUSEMOVE:
            if (st) {
                const float x = static_cast<float>(GET_X_LPARAM(lp)) / st->dpi_scale;
                const float y = static_cast<float>(GET_Y_LPARAM(lp)) / st->dpi_scale;
                int nh = -1;
                for (int i = static_cast<int>(st->hits.size()) - 1; i >= 0; --i) {
                    const auto& r = st->hits[static_cast<size_t>(i)].r;
                    if (x >= r.left && x <= r.right && y >= r.top && y <= r.bottom) { nh = i; break; }
                }
                if (nh != st->hover_idx) {
                    st->hover_idx = nh;
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
            }
            return 0;
        case WM_LBUTTONUP:
            if (st) {
                HandleShareClick(hwnd, st,
                                 static_cast<float>(GET_X_LPARAM(lp)) / st->dpi_scale,
                                 static_cast<float>(GET_Y_LPARAM(lp)) / st->dpi_scale);
            }
            return 0;
        case WM_CLOSE:
            if (st) st->done = true;
            DestroyWindow(hwnd);
            return 0;
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace

bool ShowShareManagerDialog(HWND owner, remote::ShareConfig& cfg, const core::ThemePalette& palette, const std::wstring& initial_add_path) {
    static bool reg = false;
    if (!reg) {
        WNDCLASSEXW wc{sizeof(wc)};
        wc.lpfnWndProc = ShareDlgProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = L"BlinkShareManagerD2D";
        RegisterClassExW(&wc);
        reg = true;
    }

    ShareDlgState st;
    st.work = cfg;
    st.out = &cfg;
    st.palette = palette;
    if (!initial_add_path.empty()) {
        st.tab = 1;
        bool dup = false;
        for (const auto& s : st.work.shares) {
            if (_wcsicmp(s.local_path.c_str(), initial_add_path.c_str()) == 0) { dup = true; break; }
        }
        if (!dup) {
            st.work.shares.push_back({remote::SanitizeShareAlias(initial_add_path), initial_add_path, true, true});
            st.toast = L"已自动加入选中目录，点击「保存并应用」生效";
        }
    }

    const UINT dpi = owner ? GetDpiForWindow(owner) : 96;
    st.dpi_scale = static_cast<float>(dpi) / 96.0f;
    RECT wr{0, 0, static_cast<LONG>(st.w_dip * st.dpi_scale), static_cast<LONG>(st.h_dip * st.dpi_scale)};
    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN;
    AdjustWindowRectExForDpi(&wr, style, FALSE, 0, dpi);
    const int win_w = wr.right - wr.left;
    const int win_h = wr.bottom - wr.top;
    RECT orc{};
    if (owner) GetWindowRect(owner, &orc);
    const int wx = owner ? (orc.left + (orc.right - orc.left - win_w) / 2) : CW_USEDEFAULT;
    const int wy = owner ? (orc.top + (orc.bottom - orc.top - win_h) / 2) : CW_USEDEFAULT;

    HWND dlg = CreateWindowExW(0, L"BlinkShareManagerD2D", L"Blink 共享中心", style,
                               wx, wy, win_w, win_h, owner, nullptr, GetModuleHandleW(nullptr), &st);
    if (!dlg) return false;

    const UiCols c = MakeCols(palette);
    BOOL dark_attr = palette.is_dark ? TRUE : FALSE;
    DwmSetWindowAttribute(dlg, 20, &dark_attr, sizeof(dark_attr));
    DWORD corner_pref = 2; // DWMWCP_ROUND
    DwmSetWindowAttribute(dlg, 33, &corner_pref, sizeof(corner_pref));
    DwmSetWindowAttribute(dlg, 35, &c.caption_rgb, sizeof(c.caption_rgb)); // DWMWA_CAPTION_COLOR
    D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, st.d2d.GetAddressOf());
    DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(st.dw.GetAddressOf()));
    auto mk_fmt = [&](float sz, DWRITE_FONT_WEIGHT w, DWRITE_TEXT_ALIGNMENT ta, ui::ComPtr<IDWriteTextFormat>& out) {
        if (st.dw && SUCCEEDED(st.dw->CreateTextFormat(L"Segoe UI Variable Text", nullptr, w, DWRITE_FONT_STYLE_NORMAL,
                                                       DWRITE_FONT_STRETCH_NORMAL, sz, L"zh-CN", &out))) {
            out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            out->SetTextAlignment(ta);
            out->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        }
    };
    mk_fmt(17.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, st.f_title);
    mk_fmt(14.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, st.f_h2);
    mk_fmt(13.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, st.f_body);
    mk_fmt(12.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, st.f_small);
    mk_fmt(12.5f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_CENTER, st.f_center);

    st.br_edit = CreateSolidBrush(c.edit_bg_rgb);
    st.edit_font = CreateFontW(-static_cast<int>(13.5f * st.dpi_scale), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                               DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                               DEFAULT_PITCH | FF_SWISS, L"Segoe UI Variable Text");
    auto mk_ed = [&](const std::wstring& init, DWORD extra = 0) {
        HWND e = CreateWindowExW(0, L"EDIT", init.c_str(), WS_CHILD | ES_AUTOHSCROLL | WS_TABSTOP | extra,
                                 0, 0, 100, 22, dlg, nullptr, GetModuleHandleW(nullptr), nullptr);
        if (e) SendMessageW(e, WM_SETFONT, reinterpret_cast<WPARAM>(st.edit_font), TRUE);
        return e;
    };
    st.ed_port = mk_ed(std::to_wstring(st.work.port), ES_NUMBER);
    st.ed_domain = mk_ed(st.work.public_domain);
    st.ed_user = mk_ed(st.work.username);
    st.ed_pass = mk_ed(st.work.password, ES_PASSWORD);
    SyncEditPositions(&st);

    if (owner) EnableWindow(owner, FALSE);
    ShowWindow(dlg, SW_SHOW);
    UpdateWindow(dlg);

    MSG m{};
    while (!st.done && GetMessageW(&m, nullptr, 0, 0) > 0) {
        if (!IsDialogMessageW(dlg, &m)) {
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
    }
    if (owner) {
        EnableWindow(owner, TRUE);
        SetForegroundWindow(owner);
    }
    if (st.edit_font) DeleteObject(st.edit_font);
    if (st.br_edit) DeleteObject(st.br_edit);
    return st.accepted;
}

} // namespace blink::app

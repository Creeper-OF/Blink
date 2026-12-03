#include "ShareManagerDialog.h"
#include "Blink/UI/DCompHost.h"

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
    CaptionClose,
    TabNav,
    ToggleEnable,
    ModeWebDav,
    ModeBrowserOnly,
    FieldPort,
    FieldDomain,
    CopyQuickLan,
    CopyQuickPub,
    AddFolderBtn,
    ShareToggleRo,
    ShareCopyLan,
    ShareCopyPub,
    ShareRemove,
    ToggleAuth,
    FieldUser,
    FieldPass,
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

struct ShareDlgState {
    remote::ShareConfig work;
    remote::ShareConfig* out = nullptr;
    core::ThemeConfig theme;
    core::ThemePalette pal;
    bool accepted = false;
    bool done = false;
    int tab = 0;          // 0=服务与网络, 1=共享文件夹, 2=账号与直链
    int active_field = 0; // 0=none, 1=port, 2=domain, 3=user, 4=pass
    std::wstring port_str;
    int hover_idx = -1;
    std::wstring toast;
    std::vector<ShareHit> hits;

    HWND hwnd = nullptr;
    HWND edit_hwnd = nullptr;
    WNDPROC orig_edit_proc = nullptr;
    ui::DCompHost host;
    ui::ComPtr<IDWriteTextFormat> f_title, f_h2, f_body, f_small, f_center;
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

std::wstring* FieldStorage(ShareDlgState* st, int field) {
    if (field == 1) return &st->port_str;
    if (field == 2) return &st->work.public_domain;
    if (field == 3) return &st->work.username;
    if (field == 4) return &st->work.password;
    return nullptr;
}

void SyncEditToField(ShareDlgState* st) {
    if (!st || !st->edit_hwnd || st->active_field == 0) return;
    wchar_t buf[512]{};
    GetWindowTextW(st->edit_hwnd, buf, static_cast<int>(std::size(buf)));
    if (auto* dst = FieldStorage(st, st->active_field)) *dst = buf;
    const int p = _wtoi(st->port_str.c_str());
    if (p >= 1024 && p <= 65535) st->work.port = static_cast<uint16_t>(p);
}

void CommitFieldEdit(ShareDlgState* st) {
    if (!st || st->active_field == 0) return;
    SyncEditToField(st);
    st->active_field = 0;
    if (st->edit_hwnd) ShowWindow(st->edit_hwnd, SW_HIDE);
    if (st->hwnd) SetFocus(st->hwnd);
}

void BeginFieldEdit(ShareDlgState* st, int field) {
    if (!st || !st->edit_hwnd) return;
    if (st->active_field == field) return;
    CommitFieldEdit(st);
    st->active_field = field;
    const auto* src = FieldStorage(st, field);
    SetWindowTextW(st->edit_hwnd, src ? src->c_str() : L"");
    MoveWindow(st->edit_hwnd, -2000, -2000, 200, 24, FALSE);
    ShowWindow(st->edit_hwnd, SW_SHOW);
    SetFocus(st->edit_hwnd);
    const int len = src ? static_cast<int>(src->size()) : 0;
    SendMessageW(st->edit_hwnd, EM_SETSEL, len, len);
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

void RenderShareDlg(ShareDlgState* st) {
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
    auto b_in = st->host.CreateBrush(p.is_dark ? core::ColorRgba{0.05f, 0.06f, 0.09f, 0.58f}
                                               : core::ColorRgba{1.0f, 1.0f, 1.0f, 0.78f});
    auto b_bdr = st->host.CreateBrush(p.border);
    auto b_rim = st->host.CreateBrush(p.is_dark ? core::ColorRgba{1.0f, 1.0f, 1.0f, 0.12f}
                                                : core::ColorRgba{1.0f, 1.0f, 1.0f, 0.82f});
    auto b_txt = st->host.CreateBrush(p.text_primary);
    auto b_mut = st->host.CreateBrush(p.text_secondary);
    auto b_acc = st->host.CreateBrush(p.accent);
    auto b_asub = st->host.CreateBrush(p.accent_subtle);
    auto b_grn = st->host.CreateBrush({0.18f, 0.78f, 0.44f, 1.0f});
    auto b_red = st->host.CreateBrush(p.danger);
    auto b_wht = st->host.CreateBrush({1.0f, 1.0f, 1.0f, 1.0f});

    st->hits.clear();
    auto hit = [&](D2D1_RECT_F r, ShareHitKind k, int param = 0) -> bool {
        const int idx = static_cast<int>(st->hits.size());
        st->hits.push_back({r, k, param});
        return idx == st->hover_idx;
    };
    auto txt = [&](const std::wstring& s, D2D1_RECT_F r, IDWriteTextFormat* f, ID2D1Brush* b) {
        dc->DrawTextW(s.c_str(), static_cast<UINT32>(s.size()), f, r, b, D2D1_DRAW_TEXT_OPTIONS_CLIP);
    };
    auto glass_card = [&](D2D1_RECT_F r) {
        dc->FillRoundedRectangle(D2D1::RoundedRect(r, 10, 10), b_card.Get());
        dc->DrawRoundedRectangle(D2D1::RoundedRect(r, 10, 10), b_bdr.Get(), 1.0f);
        dc->DrawLine(D2D1::Point2F(r.left + 10, r.top + 0.5f), D2D1::Point2F(r.right - 10, r.top + 0.5f), b_rim.Get(), 1.0f);
    };
    auto draw_toggle = [&](float x, float y, bool on, ShareHitKind k) {
        D2D1_RECT_F tr{x, y, x + 42.0f, y + 22.0f};
        hit(tr, k);
        dc->FillRoundedRectangle(D2D1::RoundedRect(tr, 11, 11), on ? b_acc.Get() : b_bdr.Get());
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(on ? x + 31.0f : x + 11.0f, y + 11.0f), 8, 8), b_wht.Get());
    };
    auto draw_pill = [&](D2D1_RECT_F r, const std::wstring& label, ShareHitKind k, int param, bool primary, bool danger = false) {
        const bool h = hit(r, k, param);
        ID2D1Brush* fill = primary ? b_acc.Get() : (h ? b_hov.Get() : b_card.Get());
        dc->FillRoundedRectangle(D2D1::RoundedRect(r, 7, 7), fill);
        if (!primary) dc->DrawRoundedRectangle(D2D1::RoundedRect(r, 7, 7), danger && h ? b_red.Get() : b_bdr.Get(), 1.0f);
        txt(label, r, st->f_center.Get(), primary ? b_wht.Get() : (danger ? b_red.Get() : b_txt.Get()));
    };
    auto draw_input = [&](D2D1_RECT_F r, int field_id, ShareHitKind k, const std::wstring& val, const std::wstring& ph, bool mask = false) {
        const bool focused = (st->active_field == field_id);
        const bool hov = hit(r, k);
        dc->FillRoundedRectangle(D2D1::RoundedRect(r, 7, 7), hov && !focused ? b_hov.Get() : b_in.Get());
        dc->DrawRoundedRectangle(D2D1::RoundedRect(r, 7, 7), focused ? b_acc.Get() : b_bdr.Get(), focused ? 1.5f : 1.0f);
        std::wstring shown = val.empty() ? ph : (mask ? std::wstring(val.size(), L'•') : val);
        if (focused && !val.empty()) shown += L"|";
        else if (focused) shown = L"|";
        txt(shown, D2D1::RectF(r.left + 10, r.top, r.right - 10, r.bottom), st->f_body.Get(),
            (val.empty() && !focused) ? b_mut.Get() : b_txt.Get());
    };

    // 1. Left Translucent Navigation Rail
    const float rail_w = 192.0f;
    const float foot_y = H - 58.0f;
    dc->FillRectangle(D2D1::RectF(0, 0, rail_w, H), b_rail.Get());
    dc->DrawLine(D2D1::Point2F(rail_w, 0), D2D1::Point2F(rail_w, H), b_bdr.Get(), 1.0f);

    txt(L"Blink 共享中心", D2D1::RectF(18, 16, rail_w - 10, 42), st->f_title.Get(), b_txt.Get());
    const D2D1_RECT_F st_pill{18, 48, rail_w - 18, 72};
    dc->FillRoundedRectangle(D2D1::RoundedRect(st_pill, 12, 12), b_card.Get());
    dc->DrawRoundedRectangle(D2D1::RoundedRect(st_pill, 12, 12), b_bdr.Get(), 0.8f);
    dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(30, 60), 4, 4), st->work.enabled ? b_grn.Get() : b_mut.Get());
    txt(st->work.enabled ? (L"运行中 · :" + std::to_wstring(st->work.port)) : L"服务未开启",
        D2D1::RectF(40, 48, st_pill.right - 8, 72), st->f_small.Get(), st->work.enabled ? b_txt.Get() : b_mut.Get());

    const wchar_t* nav_labels[] = {L"服务与网络", L"共享文件夹", L"账号与直链"};
    for (int i = 0; i < 3; ++i) {
        const float ny = 94.0f + i * 42.0f;
        const D2D1_RECT_F nr{12, ny, rail_w - 12, ny + 36.0f};
        const bool sel = (st->tab == i);
        const bool hov = hit(nr, ShareHitKind::TabNav, i);
        if (sel) {
            dc->FillRoundedRectangle(D2D1::RoundedRect(nr, 8, 8), b_asub.Get());
            dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(nr.left, nr.top + 8, nr.left + 3.5f, nr.bottom - 8), 2, 2), b_acc.Get());
        } else if (hov) {
            dc->FillRoundedRectangle(D2D1::RoundedRect(nr, 8, 8), b_hov.Get());
        }
        txt(nav_labels[i], D2D1::RectF(nr.left + 16, nr.top, nr.right - 8, nr.bottom), st->f_body.Get(), sel ? b_acc.Get() : b_txt.Get());
    }

    // Frameless Close Button (top-right, matching Blink main window)
    const D2D1_RECT_F close_r{W - 44.0f, 8.0f, W - 10.0f, 36.0f};
    const bool hov_close = hit(close_r, ShareHitKind::CaptionClose);
    if (hov_close) dc->FillRoundedRectangle(D2D1::RoundedRect(close_r, 6, 6), b_red.Get());
    txt(L"✕", close_r, st->f_center.Get(), hov_close ? b_wht.Get() : b_mut.Get());

    // 2. Right Content Panel
    const float cx = rail_w + 20.0f;
    const float cw = W - cx - 22.0f;

    if (st->tab == 0) {
        txt(L"服务与网络设置", D2D1::RectF(cx, 16, cx + cw - 48, 42), st->f_title.Get(), b_txt.Get());
        const D2D1_RECT_F c1{cx, 54, cx + cw, 118};
        glass_card(c1);
        txt(L"开启 Blink 文件共享服务", D2D1::RectF(c1.left + 16, c1.top + 12, c1.right - 70, c1.top + 34), st->f_h2.Get(), b_txt.Get());
        txt(L"仅开启后才监听端口并允许同局域网 Blink 设备搜索发现", D2D1::RectF(c1.left + 16, c1.top + 36, c1.right - 70, c1.bottom - 8), st->f_small.Get(), b_mut.Get());
        draw_toggle(c1.right - 58, c1.top + 21, st->work.enabled, ShareHitKind::ToggleEnable);

        const float half = (cw - 12.0f) * 0.5f;
        auto mode_card = [&](D2D1_RECT_F r, bool active, ShareHitKind k, const wchar_t* t, const wchar_t* sub) {
            const bool hov = hit(r, k);
            dc->FillRoundedRectangle(D2D1::RoundedRect(r, 10, 10), active ? b_asub.Get() : (hov ? b_hov.Get() : b_card.Get()));
            dc->DrawRoundedRectangle(D2D1::RoundedRect(r, 10, 10), active ? b_acc.Get() : b_bdr.Get(), active ? 1.5f : 1.0f);
            txt(t, D2D1::RectF(r.left + 14, r.top + 12, r.right - 14, r.top + 34), st->f_h2.Get(), active ? b_acc.Get() : b_txt.Get());
            txt(sub, D2D1::RectF(r.left + 14, r.top + 36, r.right - 14, r.bottom - 10), st->f_small.Get(), b_mut.Get());
        };
        mode_card({cx, 130, cx + half, 206}, st->work.enable_webdav, ShareHitKind::ModeWebDav,
                  L"完整文件共享（WebDAV + 浏览器）", L"Blink 互连 & Windows 资源管理器原生直连");
        mode_card({cx + half + 12, 130, cx + cw, 206}, !st->work.enable_webdav, ShareHitKind::ModeBrowserOnly,
                  L"仅浏览器下载模式", L"关闭 WebDAV，仅允许通过网页与临时直链下载");

        const D2D1_RECT_F c3{cx, 218, cx + cw, 318};
        glass_card(c3);
        txt(L"监听端口", D2D1::RectF(c3.left + 16, c3.top + 14, c3.left + 140, c3.top + 34), st->f_small.Get(), b_mut.Get());
        txt(L"公网 / 内网穿透域名（可选，如 https://nas.me:8443）", D2D1::RectF(c3.left + 156, c3.top + 14, c3.right - 16, c3.top + 34), st->f_small.Get(), b_mut.Get());
        draw_input({c3.left + 14, 266, c3.left + 138, 302}, 1, ShareHitKind::FieldPort, st->port_str, L"52440");
        draw_input({c3.left + 156, 266, c3.right - 14, 302}, 2, ShareHitKind::FieldDomain, st->work.public_domain, L"点击输入自定义域名或穿透地址…");

        const D2D1_RECT_F c4{cx, 330, cx + cw, 434};
        glass_card(c4);
        txt(L"快速访问地址", D2D1::RectF(c4.left + 16, c4.top + 12, c4.right - 16, c4.top + 34), st->f_h2.Get(), b_txt.Get());
        txt(L"局域网：" + remote::BuildShareLanUrl(st->work, L"", st->work.enable_webdav),
            D2D1::RectF(c4.left + 16, c4.top + 38, c4.right - 16, c4.top + 58), st->f_small.Get(), b_mut.Get());
        draw_pill({c4.left + 16, c4.top + 64, c4.left + 156, c4.top + 92}, L"复制局域网地址", ShareHitKind::CopyQuickLan, 0, false);
        draw_pill({c4.left + 166, c4.top + 64, c4.left + 306, c4.top + 92}, L"复制公网域名地址", ShareHitKind::CopyQuickPub, 0, false);
    } else if (st->tab == 1) {
        txt(L"共享文件夹 / 磁盘", D2D1::RectF(cx, 16, cx + cw - 178, 42), st->f_title.Get(), b_txt.Get());
        draw_pill({cx + cw - 174, 14, cx + cw - 44, 42}, L"+ 添加共享目录", ShareHitKind::AddFolderBtn, 0, true);
        float y = 58.0f;
        if (st->work.shares.empty()) {
            const D2D1_RECT_F emp{cx, y, cx + cw, y + 110};
            glass_card(emp);
            txt(L"尚未添加共享目录，点击上方「+ 添加共享目录」或右键文件夹/磁盘开启共享", emp, st->f_center.Get(), b_mut.Get());
        }
        for (int i = 0; i < static_cast<int>(st->work.shares.size()) && y + 66.0f < foot_y; ++i) {
            const auto& sh = st->work.shares[static_cast<size_t>(i)];
            const D2D1_RECT_F row{cx, y, cx + cw, y + 62.0f};
            glass_card(row);
            txt(sh.alias, D2D1::RectF(row.left + 14, row.top + 9, row.right - 260, row.top + 31), st->f_h2.Get(), b_txt.Get());
            txt(sh.local_path, D2D1::RectF(row.left + 14, row.top + 33, row.right - 260, row.bottom - 8), st->f_small.Get(), b_mut.Get());
            draw_pill({row.right - 252, row.top + 17, row.right - 196, row.top + 45}, sh.read_only ? L"只读" : L"读写", ShareHitKind::ShareToggleRo, i, !sh.read_only);
            draw_pill({row.right - 188, row.top + 17, row.right - 118, row.top + 45}, L"局域网", ShareHitKind::ShareCopyLan, i, false);
            draw_pill({row.right - 110, row.top + 17, row.right - 46, row.top + 45}, L"公网", ShareHitKind::ShareCopyPub, i, false);
            draw_pill({row.right - 38, row.top + 17, row.right - 10, row.top + 45}, L"×", ShareHitKind::ShareRemove, i, false, true);
            y += 70.0f;
        }
    } else {
        txt(L"独立账号与单文件临时直链", D2D1::RectF(cx, 16, cx + cw - 48, 42), st->f_title.Get(), b_txt.Get());
        const D2D1_RECT_F ac{cx, 54, cx + cw, st->work.require_auth ? 210.0f : 122.0f};
        glass_card(ac);
        txt(L"启用 Blink 独立账号密码验证", D2D1::RectF(ac.left + 16, ac.top + 12, ac.right - 70, ac.top + 34), st->f_h2.Get(), b_txt.Get());
        txt(L"与 Windows 账号完全隔离；关闭开关即允许局域网免密访问", D2D1::RectF(ac.left + 16, ac.top + 36, ac.right - 70, ac.top + 56), st->f_small.Get(), b_mut.Get());
        draw_toggle(ac.right - 58, ac.top + 20, st->work.require_auth, ShareHitKind::ToggleAuth);
        if (st->work.require_auth) {
            txt(L"独立用户名", D2D1::RectF(ac.left + 16, 134, ac.left + 220, 154), st->f_small.Get(), b_mut.Get());
            txt(L"独立密码", D2D1::RectF(ac.left + 242, 134, ac.right - 16, 154), st->f_small.Get(), b_mut.Get());
            draw_input({ac.left + 14, 158, ac.left + 224, 194}, 3, ShareHitKind::FieldUser, st->work.username, L"blink");
            draw_input({ac.left + 242, 158, ac.right - 14, 194}, 4, ShareHitKind::FieldPass, st->work.password, L"点击设置独立密码…", true);
        }

        float ty = ac.bottom + 16.0f;
        txt(L"单文件临时浏览器下载直链", D2D1::RectF(cx, ty, cx + cw, ty + 24), st->f_h2.Get(), b_txt.Get());
        ty += 28.0f;
        if (st->work.temp_links.empty()) {
            const D2D1_RECT_F emp{cx, ty, cx + cw, ty + 70};
            glass_card(emp);
            txt(L"右键任意单个文件 →「生成临时下载直链」即可快速分享给浏览器下载", emp, st->f_center.Get(), b_mut.Get());
        }
        for (int i = 0; i < static_cast<int>(st->work.temp_links.size()) && ty + 52.0f < foot_y; ++i) {
            const auto& tl = st->work.temp_links[static_cast<size_t>(i)];
            const D2D1_RECT_F row{cx, ty, cx + cw, ty + 48.0f};
            glass_card(row);
            txt(tl.file_name, D2D1::RectF(row.left + 12, row.top, row.right - 196, row.bottom), st->f_body.Get(), b_txt.Get());
            draw_pill({row.right - 188, row.top + 10, row.right - 118, row.top + 38}, L"局域网", ShareHitKind::TempCopyLan, i, false);
            draw_pill({row.right - 110, row.top + 10, row.right - 46, row.top + 38}, L"公网", ShareHitKind::TempCopyPub, i, false);
            draw_pill({row.right - 38, row.top + 10, row.right - 10, row.top + 38}, L"×", ShareHitKind::TempRevoke, i, false, true);
            ty += 56.0f;
        }
    }

    // 3. Pinned Glass Footer Bar
    dc->DrawLine(D2D1::Point2F(rail_w, foot_y), D2D1::Point2F(W, foot_y), b_bdr.Get(), 1.0f);
    if (!st->toast.empty()) {
        txt(st->toast, D2D1::RectF(cx, foot_y + 14, W - 230, foot_y + 44), st->f_small.Get(), b_acc.Get());
    }
    draw_pill({W - 216, foot_y + 13, W - 132, foot_y + 45}, L"取消", ShareHitKind::BtnCancel, 0, false);
    draw_pill({W - 122, foot_y + 13, W - 20, foot_y + 45}, L"保存并应用", ShareHitKind::BtnSave, 0, true);

    st->host.EndDraw(true);
}

void HandleShareClick(HWND hwnd, ShareDlgState* st, float x, float y) {
    bool hit_input = false;
    for (int i = static_cast<int>(st->hits.size()) - 1; i >= 0; --i) {
        const auto& h = st->hits[static_cast<size_t>(i)];
        if (x < h.r.left || x > h.r.right || y < h.r.top || y > h.r.bottom) continue;
        if (h.kind == ShareHitKind::FieldPort) { BeginFieldEdit(st, 1); hit_input = true; break; }
        if (h.kind == ShareHitKind::FieldDomain) { BeginFieldEdit(st, 2); hit_input = true; break; }
        if (h.kind == ShareHitKind::FieldUser) { BeginFieldEdit(st, 3); hit_input = true; break; }
        if (h.kind == ShareHitKind::FieldPass) { BeginFieldEdit(st, 4); hit_input = true; break; }
        CommitFieldEdit(st);
        switch (h.kind) {
            case ShareHitKind::CaptionClose:
            case ShareHitKind::BtnCancel:
                st->done = true;
                DestroyWindow(hwnd);
                return;
            case ShareHitKind::TabNav: st->tab = h.param; break;
            case ShareHitKind::ToggleEnable: st->work.enabled = !st->work.enabled; break;
            case ShareHitKind::ModeWebDav: st->work.enable_webdav = true; break;
            case ShareHitKind::ModeBrowserOnly: st->work.enable_webdav = false; break;
            case ShareHitKind::CopyQuickLan:
            case ShareHitKind::CopyQuickPub: {
                const std::wstring u = (h.kind == ShareHitKind::CopyQuickLan)
                    ? remote::BuildShareLanUrl(st->work, L"", st->work.enable_webdav)
                    : remote::BuildSharePublicUrl(st->work, L"", st->work.enable_webdav);
                if (u.empty()) st->toast = L"请先填写公网 / 穿透域名";
                else { CopyClipText(hwnd, u); st->toast = L"已复制：" + u; }
                break;
            }
            case ShareHitKind::AddFolderBtn: PickAndAddFolder(hwnd, st); break;
            case ShareHitKind::ShareToggleRo:
                if (h.param >= 0 && h.param < static_cast<int>(st->work.shares.size())) {
                    auto& s = st->work.shares[static_cast<size_t>(h.param)];
                    s.read_only = !s.read_only;
                    st->toast = s.alias + (s.read_only ? L" 已设为只读" : L" 已设为读写");
                }
                break;
            case ShareHitKind::ShareCopyLan:
            case ShareHitKind::ShareCopyPub:
                if (h.param >= 0 && h.param < static_cast<int>(st->work.shares.size())) {
                    const auto& al = st->work.shares[static_cast<size_t>(h.param)].alias;
                    const std::wstring u = (h.kind == ShareHitKind::ShareCopyLan)
                        ? remote::BuildShareLanUrl(st->work, al, st->work.enable_webdav)
                        : remote::BuildSharePublicUrl(st->work, al, st->work.enable_webdav);
                    if (u.empty()) st->toast = L"请先在「服务与网络」填写公网域名";
                    else { CopyClipText(hwnd, u); st->toast = L"已复制：" + u; }
                }
                break;
            case ShareHitKind::ShareRemove:
                if (h.param >= 0 && h.param < static_cast<int>(st->work.shares.size())) {
                    st->work.shares.erase(st->work.shares.begin() + h.param);
                    st->toast = L"已移除共享目录";
                }
                break;
            case ShareHitKind::ToggleAuth: st->work.require_auth = !st->work.require_auth; break;
            case ShareHitKind::TempCopyLan:
            case ShareHitKind::TempCopyPub:
                if (h.param >= 0 && h.param < static_cast<int>(st->work.temp_links.size())) {
                    const auto& tl = st->work.temp_links[static_cast<size_t>(h.param)];
                    const std::wstring u = (h.kind == ShareHitKind::TempCopyLan)
                        ? remote::BuildTempLinkLanUrl(st->work, tl)
                        : remote::BuildTempLinkPublicUrl(st->work, tl);
                    if (u.empty()) st->toast = L"请先在「服务与网络」填写公网域名";
                    else { CopyClipText(hwnd, u); st->toast = L"已复制直链：" + u; }
                }
                break;
            case ShareHitKind::TempRevoke:
                if (h.param >= 0 && h.param < static_cast<int>(st->work.temp_links.size())) {
                    st->work.temp_links.erase(st->work.temp_links.begin() + h.param);
                    st->toast = L"已撤销临时直链";
                }
                break;
            case ShareHitKind::BtnSave:
                if (st->work.enabled && st->work.require_auth && st->work.password.empty()) {
                    st->tab = 2;
                    st->toast = L"已开启独立账号验证，请设置独立密码（或关闭验证开关）";
                    break;
                }
                if (st->out) *st->out = st->work;
                st->accepted = true;
                st->done = true;
                DestroyWindow(hwnd);
                return;
            default: break;
        }
        RenderShareDlg(st);
        return;
    }
    if (!hit_input) CommitFieldEdit(st);
    RenderShareDlg(st);
}

LRESULT CALLBACK ShareEditProc(HWND ed, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = reinterpret_cast<ShareDlgState*>(GetWindowLongPtrW(ed, GWLP_USERDATA));
    if (msg == WM_KEYDOWN && (wp == VK_RETURN || wp == VK_ESCAPE)) {
        if (st) { CommitFieldEdit(st); RenderShareDlg(st); }
        return 0;
    }
    const LRESULT r = (st && st->orig_edit_proc) ? CallWindowProcW(st->orig_edit_proc, ed, msg, wp, lp)
                                                 : DefWindowProcW(ed, msg, wp, lp);
    if (st && (msg == WM_CHAR || msg == WM_KEYUP || msg == WM_PASTE || msg == WM_CUT || msg == WM_IME_COMPOSITION)) {
        SyncEditToField(st);
        RenderShareDlg(st);
    }
    return r;
}

LRESULT CALLBACK ShareDlgProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = reinterpret_cast<ShareDlgState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
        case WM_NCCREATE: {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
            return TRUE;
        }
        case WM_NCCALCSIZE:
            return wp ? 0 : DefWindowProcW(hwnd, msg, wp, lp);
        case WM_NCHITTEST: {
            if (!st) break;
            POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            ScreenToClient(hwnd, &pt);
            const float sc = 96.0f / st->host.Dpi();
            const float x = pt.x * sc, y = pt.y * sc;
            if (y < 44.0f) {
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
            RenderShareDlg(st);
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
                if (nh != st->hover_idx) { st->hover_idx = nh; RenderShareDlg(st); }
            }
            return 0;
        case WM_LBUTTONUP:
            if (st) {
                const float sc = 96.0f / st->host.Dpi();
                HandleShareClick(hwnd, st, GET_X_LPARAM(lp) * sc, GET_Y_LPARAM(lp) * sc);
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

bool ShowShareManagerDialog(HWND owner, remote::ShareConfig& cfg,
                            const core::ThemeConfig& theme, const core::ThemePalette& palette,
                            const std::wstring& initial_add_path) {
    static bool reg = false;
    if (!reg) {
        WNDCLASSEXW wc{sizeof(wc)};
        wc.lpfnWndProc = ShareDlgProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = L"BlinkShareGlassDlg";
        RegisterClassExW(&wc);
        reg = true;
    }

    ShareDlgState st;
    st.work = cfg;
    st.out = &cfg;
    st.theme = theme;
    st.pal = palette;
    st.port_str = std::to_wstring(cfg.port);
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

    const float dpi = static_cast<float>(owner ? GetDpiForWindow(owner) : 96);
    const int win_w = static_cast<int>(760.0f * dpi / 96.0f);
    const int win_h = static_cast<int>(530.0f * dpi / 96.0f);
    RECT orc{};
    if (owner) GetWindowRect(owner, &orc);
    const int wx = owner ? (orc.left + (orc.right - orc.left - win_w) / 2) : CW_USEDEFAULT;
    const int wy = owner ? (orc.top + (orc.bottom - orc.top - win_h) / 2) : CW_USEDEFAULT;

    const DWORD style = (WS_OVERLAPPEDWINDOW & ~WS_SYSMENU & ~WS_MAXIMIZEBOX & ~WS_MINIMIZEBOX & ~WS_THICKFRAME) | WS_CLIPCHILDREN;
    HWND dlg = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP, L"BlinkShareGlassDlg", L"Blink 共享中心", style,
                               wx, wy, win_w, win_h, owner, nullptr, GetModuleHandleW(nullptr), &st);
    if (!dlg) return false;
    st.hwnd = dlg;

    st.edit_hwnd = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | ES_AUTOHSCROLL, -2000, -2000, 200, 24,
                                   dlg, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (st.edit_hwnd) {
        SetWindowLongPtrW(st.edit_hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&st));
        st.orig_edit_proc = reinterpret_cast<WNDPROC>(
            SetWindowLongPtrW(st.edit_hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&ShareEditProc)));
    }

    if (!st.host.Initialize(dlg, static_cast<uint32_t>(win_w), static_cast<uint32_t>(win_h), dpi)) {
        DestroyWindow(dlg);
        return false;
    }
    st.host.ApplyWindowBackdrop(dlg, theme.backdrop, palette.is_dark, theme.glass_intensity, theme.surface_opacity, false);
    st.f_title = st.host.CreateTextFormat(L"Segoe UI Variable Text", 17.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    st.f_h2 = st.host.CreateTextFormat(L"Segoe UI Variable Text", 14.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    st.f_body = st.host.CreateTextFormat(L"Segoe UI Variable Text", 13.5f, DWRITE_FONT_WEIGHT_NORMAL);
    st.f_small = st.host.CreateTextFormat(L"Segoe UI Variable Text", 12.0f, DWRITE_FONT_WEIGHT_NORMAL);
    st.f_center = st.host.CreateTextFormat(L"Segoe UI Variable Text", 12.5f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_CENTER);

    SetWindowPos(dlg, nullptr, 0, 0, 0, 0, SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER);
    if (owner) EnableWindow(owner, FALSE);
    ShowWindow(dlg, SW_SHOW);
    RenderShareDlg(&st);

    MSG m{};
    while (!st.done && GetMessageW(&m, nullptr, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessage(&m);
    }
    if (owner) { EnableWindow(owner, TRUE); SetForegroundWindow(owner); }
    return st.accepted;
}

} // namespace blink::app

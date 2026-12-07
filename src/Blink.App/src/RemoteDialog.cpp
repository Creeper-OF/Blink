#include "RemoteDialog.h"
#include "Blink/UI/GlassTextInput.h"
#include "Blink/UI/DCompHost.h"

#include <commdlg.h>
#include <windowsx.h>

#include <algorithm>
#include <string>
#include <vector>

namespace blink::app {

namespace {

enum class RemHitKind : uint8_t {
    None = 0,
    CaptionClose,
    ProtoTab,
    FieldName,
    FieldHost,
    FieldPort,
    FieldPath,
    FieldUser,
    FieldPass,
    FieldKey,
    BtnBrowseKey,
    ToggleHttps,
    ToggleSelfSigned,
    BtnSave,
    BtnCancel
};

struct RemHit {
    D2D1_RECT_F r{};
    RemHitKind kind = RemHitKind::None;
    int param = 0;
};

struct RemoteDlgState {
    remote::RemoteProfile* out = nullptr;
    remote::RemoteProtocol proto = remote::RemoteProtocol::Sftp;
    bool is_edit = false;
    bool use_https = false;
    bool allow_self_signed = false;
    std::wstring name, host, port_str, path, user, pass, key_path, err_toast;
    // Independent per-protocol port & path slots (0=WebDav, 1=Sftp, 2=Smb) so switching tabs never leaks ports
    std::wstring port_by_proto[3] = {L"52440", L"22", L"445"};
    std::wstring path_by_proto[3] = {L"/", L"/", L"share"};
    int active_field = 0; // 1=name,2=host,3=port,4=path,5=user,6=pass,7=key
    int hover_idx = -1;
    bool accepted = false;
    bool done = false;
    std::vector<RemHit> hits;

    core::ThemeConfig theme;
    core::ThemePalette pal;
    HWND hwnd = nullptr;
    HWND edit_hwnd = nullptr;
    WNDPROC orig_edit_proc = nullptr;
    ui::GlassEditDragState edit_drag;
    ui::DCompHost host_ui;
    ui::ComPtr<IDWriteTextFormat> f_title, f_h2, f_body, f_small, f_small_wrap, f_center;
};

std::wstring StripSchemePrefix(std::wstring s) {
    const size_t pos = s.find(L"://");
    if (pos != std::wstring::npos) s = s.substr(pos + 3);
    while (!s.empty() && (s.front() == L'/' || s.front() == L'\\')) s.erase(s.begin());
    return s;
}

std::wstring* FieldPtr(RemoteDlgState* st, int f) {
    switch (f) {
        case 1: return &st->name;
        case 2: return &st->host;
        case 3: return &st->port_str;
        case 4: return &st->path;
        case 5: return &st->user;
        case 6: return &st->pass;
        case 7: return &st->key_path;
        default: return nullptr;
    }
}

void SyncEdit(RemoteDlgState* st) {
    if (!st || !st->edit_hwnd || st->active_field == 0) return;
    wchar_t buf[512]{};
    GetWindowTextW(st->edit_hwnd, buf, static_cast<int>(std::size(buf)));
    if (auto* dst = FieldPtr(st, st->active_field)) *dst = buf;
}

void SplitHostFieldIfNeeded(RemoteDlgState* st) {
    if (!st) return;
    std::wstring raw = st->host;
    while (!raw.empty() && (raw.front() == L' ' || raw.front() == L'\t')) raw.erase(raw.begin());
    while (!raw.empty() && (raw.back() == L' ' || raw.back() == L'\t')) raw.pop_back();
    if (raw.empty()) return;

    bool has_https = false;
    bool has_http = false;
    bool has_scheme = false;
    std::wstring rest = raw;
    if (_wcsnicmp(rest.c_str(), L"https://", 8) == 0) {
        has_https = true;
        has_scheme = true;
        rest = rest.substr(8);
    } else if (_wcsnicmp(rest.c_str(), L"http://", 7) == 0) {
        has_http = true;
        has_scheme = true;
        rest = rest.substr(7);
    } else if (const size_t pos = rest.find(L"://"); pos != std::wstring::npos) {
        has_scheme = true;
        rest = rest.substr(pos + 3);
    }

    const size_t slash = rest.find(L'/');
    std::wstring authority = (slash == std::wstring::npos) ? rest : rest.substr(0, slash);
    std::wstring url_path = (slash == std::wstring::npos) ? L"" : rest.substr(slash);

    std::wstring parsed_port;
    const size_t colon = authority.rfind(L':');
    const size_t rbr = authority.rfind(L']');
    if (colon != std::wstring::npos && (rbr == std::wstring::npos || colon > rbr)) {
        const std::wstring p = authority.substr(colon + 1);
        bool all_digits = !p.empty();
        for (wchar_t ch : p) {
            if (ch < L'0' || ch > L'9') { all_digits = false; break; }
        }
        if (all_digits) {
            parsed_port = p;
            authority = authority.substr(0, colon);
        }
    }

    if (!has_scheme && parsed_port.empty() && url_path.empty()) {
        st->host = authority;
        return;
    }

    if (!authority.empty()) {
        st->host = authority;
    }

    if (st->proto == remote::RemoteProtocol::WebDav) {
        if (has_https) st->use_https = true;
        else if (has_http) st->use_https = false;

        if (!parsed_port.empty()) {
            st->port_str = parsed_port;
        } else if (has_https) {
            if (st->port_str.empty() || st->port_str == L"52440" || st->port_str == L"80") {
                st->port_str = L"443";
            }
        } else if (has_http) {
            if (st->port_str.empty() || st->port_str == L"52440" || st->port_str == L"443") {
                st->port_str = L"80";
            }
        }

        if (!url_path.empty()) {
            if (url_path != L"/" && url_path.back() != L'/') {
                url_path.push_back(L'/');
            }
            st->path = url_path;
        }
    } else {
        if (!parsed_port.empty() && st->proto == remote::RemoteProtocol::Sftp) {
            st->port_str = parsed_port;
        }
        if (!url_path.empty()) {
            st->path = url_path;
        }
    }
}

void CommitEdit(RemoteDlgState* st) {
    if (!st || st->active_field == 0) return;
    const int prev_field = st->active_field;
    SyncEdit(st);
    st->active_field = 0;
    if (st->edit_hwnd) ShowWindow(st->edit_hwnd, SW_HIDE);
    if (prev_field == 2) {
        SplitHostFieldIfNeeded(st);
    }
    if (st->hwnd) SetFocus(st->hwnd);
}

void BeginEdit(RemoteDlgState* st, int f) {
    if (!st || !st->edit_hwnd) return;
    if (st->active_field == f) return;
    CommitEdit(st);
    st->active_field = f;
    const auto* src = FieldPtr(st, f);
    SetWindowTextW(st->edit_hwnd, src ? src->c_str() : L"");
    MoveWindow(st->edit_hwnd, -2000, -2000, 200, 24, FALSE);
    ShowWindow(st->edit_hwnd, SW_SHOW);
    SetFocus(st->edit_hwnd);
    const int len = src ? static_cast<int>(src->size()) : 0;
    SendMessageW(st->edit_hwnd, EM_SETSEL, len, len);
}

void SwitchProtocol(RemoteDlgState* st, remote::RemoteProtocol np) {
    if (st->proto == np) return;
    const size_t old_idx = static_cast<size_t>(st->proto);
    const size_t new_idx = static_cast<size_t>(np);
    if (old_idx < 3) {
        st->port_by_proto[old_idx] = st->port_str;
        st->path_by_proto[old_idx] = st->path;
    }
    st->proto = np;
    st->err_toast.clear();
    if (new_idx < 3) {
        st->port_str = st->port_by_proto[new_idx];
        st->path = st->path_by_proto[new_idx];
    }
}

void RenderRemoteDlg(RemoteDlgState* st) {
    if (!st) return;
    ID2D1DeviceContext* dc = st->host_ui.BeginDraw();
    if (!dc) return;

    const float W = st->host_ui.WidthDip();
    const float H = st->host_ui.HeightDip();
    const auto& p = st->pal;
    dc->Clear(D2D1::ColorF(p.window_tint.r, p.window_tint.g, p.window_tint.b, p.window_tint.a));

    auto b_card = st->host_ui.CreateBrush(p.card_bg);
    auto b_hov = st->host_ui.CreateBrush(p.card_hover);
    auto b_in = st->host_ui.CreateBrush(p.is_dark ? core::ColorRgba{0.05f, 0.06f, 0.09f, 0.58f}
                                                  : core::ColorRgba{1.0f, 1.0f, 1.0f, 0.78f});
    auto b_bdr = st->host_ui.CreateBrush(p.border);
    auto b_rim = st->host_ui.CreateBrush(p.is_dark ? core::ColorRgba{1.0f, 1.0f, 1.0f, 0.12f}
                                                   : core::ColorRgba{1.0f, 1.0f, 1.0f, 0.82f});
    auto b_txt = st->host_ui.CreateBrush(p.text_primary);
    auto b_mut = st->host_ui.CreateBrush(p.text_secondary);
    auto b_acc = st->host_ui.CreateBrush(p.accent);
    auto b_asub = st->host_ui.CreateBrush(p.accent_subtle);
    auto b_red = st->host_ui.CreateBrush(p.danger);
    auto b_wht = st->host_ui.CreateBrush({1.0f, 1.0f, 1.0f, 1.0f});

    st->hits.clear();
    auto hit = [&](D2D1_RECT_F r, RemHitKind k, int param = 0) -> bool {
        const int idx = static_cast<int>(st->hits.size());
        st->hits.push_back({r, k, param});
        return idx == st->hover_idx;
    };
    auto txt = [&](const std::wstring& s, D2D1_RECT_F r, IDWriteTextFormat* f, ID2D1Brush* b) {
        dc->DrawTextW(s.c_str(), static_cast<UINT32>(s.size()), f, r, b, D2D1_DRAW_TEXT_OPTIONS_CLIP);
    };
    auto pill = [&](D2D1_RECT_F r, const std::wstring& lbl, RemHitKind k, int param, bool primary, bool active = false) {
        const bool h = hit(r, k, param);
        ID2D1Brush* fill = primary ? b_acc.Get() : (active ? b_asub.Get() : (h ? b_hov.Get() : b_card.Get()));
        dc->FillRoundedRectangle(D2D1::RoundedRect(r, 7, 7), fill);
        if (!primary) dc->DrawRoundedRectangle(D2D1::RoundedRect(r, 7, 7), active ? b_acc.Get() : b_bdr.Get(), active ? 1.4f : 1.0f);
        txt(lbl, r, st->f_center.Get(), primary ? b_wht.Get() : (active ? b_acc.Get() : b_txt.Get()));
    };
    auto input = [&](D2D1_RECT_F r, int fid, RemHitKind k, const std::wstring& val, const std::wstring& ph, bool mask = false) {
        const bool foc = (st->active_field == fid);
        const bool hov = hit(r, k);
        dc->FillRoundedRectangle(D2D1::RoundedRect(r, 7, 7), hov && !foc ? b_hov.Get() : b_in.Get());
        dc->DrawRoundedRectangle(D2D1::RoundedRect(r, 7, 7), foc ? b_acc.Get() : b_bdr.Get(), foc ? 1.5f : 1.0f);
        float sx = 0.0f;
        ui::DrawGlassEditField(dc, st->host_ui.DWrite(), st->f_body.Get(), r, val, ph, foc, mask,
                               st->edit_hwnd, b_txt.Get(), b_mut.Get(), b_acc.Get(), b_asub.Get(), &sx);
        if (foc) {
            st->edit_drag.active_rect = r;
            st->edit_drag.active_scroll_x = sx;
            st->edit_drag.active_mask = mask;
        }
    };

    const float pad = 18.0f;
    const float cw = W - pad * 2.0f;

    // Frameless Title Bar
    txt(st->is_edit ? L"编辑远端存储连接" : L"添加远端存储连接", D2D1::RectF(pad, 10, W - 54, 38), st->f_title.Get(), b_txt.Get());
    const D2D1_RECT_F close_r{W - 44, 8, W - 10, 36};
    const bool hc = hit(close_r, RemHitKind::CaptionClose);
    if (hc) dc->FillRoundedRectangle(D2D1::RoundedRect(close_r, 6, 6), b_red.Get());
    txt(L"✕", close_r, st->f_center.Get(), hc ? b_wht.Get() : b_mut.Get());

    // Protocol Segmented Switcher (SFTP | WebDAV | SMB)
    const wchar_t* plabels[] = {L"SFTP (SSH)", L"WebDAV", L"SMB 共享"};
    const remote::RemoteProtocol pvals[] = {remote::RemoteProtocol::Sftp, remote::RemoteProtocol::WebDav, remote::RemoteProtocol::Smb};
    const float pw = (cw - 16.0f) / 3.0f;
    for (int i = 0; i < 3; ++i) {
        const float px = pad + i * (pw + 8.0f);
        pill({px, 48, px + pw, 80}, plabels[i], RemHitKind::ProtoTab, static_cast<int>(pvals[i]), false, st->proto == pvals[i]);
    }

    // Main Form Glass Card
    const D2D1_RECT_F card{pad, 92, pad + cw, H - 64};
    dc->FillRoundedRectangle(D2D1::RoundedRect(card, 10, 10), b_card.Get());
    dc->DrawRoundedRectangle(D2D1::RoundedRect(card, 10, 10), b_bdr.Get(), 1.0f);
    dc->DrawLine(D2D1::Point2F(card.left + 10, card.top + 0.5f), D2D1::Point2F(card.right - 10, card.top + 0.5f), b_rim.Get(), 1.0f);

    const bool is_sftp = (st->proto == remote::RemoteProtocol::Sftp);
    const bool is_dav = (st->proto == remote::RemoteProtocol::WebDav);
    const float lx = card.left + 16.0f;
    const float ix = card.left + 96.0f;
    const float rx = card.right - 16.0f;

    float y = card.top + 14.0f;
    txt(L"显示名称", D2D1::RectF(lx, y, ix - 6, y + 30), st->f_small.Get(), b_mut.Get());
    input({ix, y, rx, y + 30}, 1, RemHitKind::FieldName, st->name, L"如 家庭 NAS / 办公室电脑");

    y += 40.0f;
    txt(is_dav ? L"域名 / IP" : L"主机 / IP", D2D1::RectF(lx, y, ix - 6, y + 30), st->f_small.Get(), b_mut.Get());
    if (is_sftp || is_dav) {
        input({ix, y, rx - 114, y + 30}, 2, RemHitKind::FieldHost, st->host, is_dav ? L"10.0.0.237 或 http://..." : L"192.168.1.10");
        txt(L"端口", D2D1::RectF(rx - 106, y, rx - 72, y + 30), st->f_small.Get(), b_mut.Get());
        input({rx - 70, y, rx, y + 30}, 3, RemHitKind::FieldPort, st->port_str, is_dav ? L"52440" : L"22");
    } else {
        input({ix, y, rx, y + 30}, 2, RemHitKind::FieldHost, st->host, L"192.168.1.10");
    }

    y += 40.0f;
    txt(is_dav ? L"远端路径" : (is_sftp ? L"起始目录" : L"共享目录"), D2D1::RectF(lx, y, ix - 6, y + 30), st->f_small.Get(), b_mut.Get());
    if (is_dav) {
        input({ix, y, rx - 118, y + 30}, 4, RemHitKind::FieldPath, st->path, L"/");
        pill({rx - 110, y + 1, rx, y + 29}, st->use_https ? L"✓ HTTPS" : L"HTTP 明文", RemHitKind::ToggleHttps, 0, st->use_https);
    } else {
        input({ix, y, rx, y + 30}, 4, RemHitKind::FieldPath, st->path, is_sftp ? L"/" : L"share");
    }

    y += 40.0f;
    txt(L"用户名", D2D1::RectF(lx, y, ix - 6, y + 30), st->f_small.Get(), b_mut.Get());
    input({ix, y, rx, y + 30}, 5, RemHitKind::FieldUser, st->user, L"独立共享用户名或 SSH 用户名");

    y += 40.0f;
    txt(L"密码", D2D1::RectF(lx, y, ix - 6, y + 30), st->f_small.Get(), b_mut.Get());
    input({ix, y, rx, y + 30}, 6, RemHitKind::FieldPass, st->pass, L"将加密存入 Windows 凭据管理器", true);

    y += 40.0f;
    if (is_sftp) {
        txt(L"SSH 私钥", D2D1::RectF(lx, y, ix - 6, y + 30), st->f_small.Get(), b_mut.Get());
        input({ix, y, rx - 76, y + 30}, 7, RemHitKind::FieldKey, st->key_path, L"可选（留空使用密码登录）");
        pill({rx - 68, y + 1, rx, y + 29}, L"浏览…", RemHitKind::BtnBrowseKey, 0, false);
    } else if (is_dav) {
        if (st->use_https) {
            pill({ix, y + 1, ix + 240, y + 29}, st->allow_self_signed ? L"✓ 信任自签证书 / 私有 CA" : L"信任自签证书 / 私有 CA",
                 RemHitKind::ToggleSelfSigned, 0, false, st->allow_self_signed);
        } else {
            txt(L"局域网明文 HTTP 直连，自动绕过系统代理（零 SSL 证书要求）", D2D1::RectF(ix, y, rx, y + 30), st->f_small.Get(), b_mut.Get());
        }
    }

    const wchar_t* hint = is_sftp
        ? L"SFTP 原生 SSH 加密传输（无需 SSL 证书），首次连接弹窗确认主机指纹。"
        : (is_dav ? L"Blink 局域网共享默认走 HTTP 52440 端口；填纯 IP 或完整 URL 均会自动读取右侧端口框。"
                  : L"SMB 局域网原生共享（\\\\主机\\共享目录），系统 445 端口仅支持 Windows 账号。");
    txt(st->err_toast.empty() ? std::wstring(hint) : st->err_toast,
        D2D1::RectF(lx, card.bottom - 42, rx, card.bottom - 8),
        st->f_small_wrap.Get(), st->err_toast.empty() ? b_mut.Get() : b_red.Get());

    // Footer
    const float fy = H - 52.0f;
    pill({W - 216, fy + 8, W - 134, fy + 40}, L"取消", RemHitKind::BtnCancel, 0, false);
    pill({W - 124, fy + 8, W - pad, fy + 40}, L"保存并连接", RemHitKind::BtnSave, 0, true);

    st->host_ui.EndDraw(true);
}

void SaveRemoteForm(HWND hwnd, RemoteDlgState* st) {
    CommitEdit(st);
    auto trim = [](std::wstring s) {
        while (!s.empty() && (s.front() == L' ' || s.front() == L'\t')) s.erase(s.begin());
        while (!s.empty() && (s.back() == L' ' || s.back() == L'\t')) s.pop_back();
        return s;
    };
    std::wstring host = trim(st->host);
    if (host.empty()) {
        st->err_toast = L"请填写服务器域名或 IP 地址。";
        RenderRemoteDlg(st);
        return;
    }
    const uint16_t port = st->port_str.empty() ? 0 : static_cast<uint16_t>(_wtoi(st->port_str.c_str()));
    std::wstring path = trim(st->path);

    st->out->protocol = st->proto;
    st->out->username = trim(st->user);
    st->out->password = st->pass;
    st->out->key_path = trim(st->key_path);
    st->out->allow_self_signed = st->allow_self_signed;

    if (st->proto == remote::RemoteProtocol::Sftp) {
        host = StripSchemePrefix(host);
        const size_t sl = host.find(L'/');
        if (sl != std::wstring::npos) host = host.substr(0, sl);
        st->out->endpoint = host;
        st->out->port = (port == 0) ? 22 : port;
        st->out->remote_root = path.empty() ? L"/" : path;
        st->out->allow_http = false;
    } else if (st->proto == remote::RemoteProtocol::WebDav) {
        st->out->allow_http = !st->use_https;
        std::wstring clean_host = StripSchemePrefix(host);
        const size_t first_slash = clean_host.find(L'/');
        std::wstring authority = (first_slash == std::wstring::npos) ? clean_host : clean_host.substr(0, first_slash);
        std::wstring url_path = (first_slash == std::wstring::npos) ? L"" : clean_host.substr(first_slash);
        while (!authority.empty() && authority.back() == L'/') authority.pop_back();
        const bool non_default = (port > 0) && !((st->use_https && port == 443) || (!st->use_https && port == 80));
        if (non_default && authority.find(L':') == std::wstring::npos) {
            authority += L":" + std::to_wstring(port);
        }
        if (url_path.empty() && !path.empty() && path != L"/") {
            url_path = (path.front() == L'/') ? path : (L"/" + path);
        }
        st->out->endpoint = (st->use_https ? L"https://" : L"http://") + authority + url_path;
        st->out->port = port;
        st->out->remote_root = L"/";
    } else {
        host = StripSchemePrefix(host);
        st->out->endpoint = host;
        st->out->port = 445;
        st->out->remote_root = path;
        st->out->allow_http = false;
    }

    st->out->name = trim(st->name);
    if (st->out->name.empty()) {
        const wchar_t* tag = (st->proto == remote::RemoteProtocol::Sftp) ? L"SFTP · "
                           : (st->proto == remote::RemoteProtocol::Smb)  ? L"SMB · " : L"WebDAV · ";
        st->out->name = std::wstring(tag) + host;
    }
    st->accepted = true;
    st->done = true;
    DestroyWindow(hwnd);
}

void HandleRemoteClick(HWND hwnd, RemoteDlgState* st, float x, float y) {
    bool hit_in = false;
    for (int i = static_cast<int>(st->hits.size()) - 1; i >= 0; --i) {
        const auto& h = st->hits[static_cast<size_t>(i)];
        if (x < h.r.left || x > h.r.right || y < h.r.top || y > h.r.bottom) continue;
        if (h.kind >= RemHitKind::FieldName && h.kind <= RemHitKind::FieldKey) {
            BeginEdit(st, static_cast<int>(h.kind) - static_cast<int>(RemHitKind::FieldName) + 1);
            hit_in = true;
            break;
        }
        CommitEdit(st);
        switch (h.kind) {
            case RemHitKind::CaptionClose:
            case RemHitKind::BtnCancel:
                st->done = true; DestroyWindow(hwnd); return;
            case RemHitKind::ProtoTab:
                SwitchProtocol(st, static_cast<remote::RemoteProtocol>(h.param));
                break;
            case RemHitKind::ToggleHttps:
                st->use_https = !st->use_https;
                if (st->port_str.empty() || st->port_str == L"443" || st->port_str == L"80") {
                    st->port_str = st->use_https ? L"443" : L"80";
                }
                if (!st->use_https && _wcsnicmp(st->host.c_str(), L"https://", 8) == 0) {
                    st->host = L"http://" + st->host.substr(8);
                } else if (st->use_https && _wcsnicmp(st->host.c_str(), L"http://", 7) == 0) {
                    st->host = L"https://" + st->host.substr(7);
                }
                break;
            case RemHitKind::ToggleSelfSigned:
                st->allow_self_signed = !st->allow_self_signed;
                break;
            case RemHitKind::BtnBrowseKey: {
                wchar_t buf[MAX_PATH]{};
                OPENFILENAMEW ofn{sizeof(ofn)};
                ofn.hwndOwner = hwnd;
                ofn.lpstrFilter = L"SSH 私钥文件 (*.*)\0*.*\0";
                ofn.lpstrFile = buf;
                ofn.nMaxFile = MAX_PATH;
                ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
                if (GetOpenFileNameW(&ofn)) st->key_path = buf;
                break;
            }
            case RemHitKind::BtnSave:
                SaveRemoteForm(hwnd, st);
                return;
            default: break;
        }
        RenderRemoteDlg(st);
        return;
    }
    if (!hit_in) CommitEdit(st);
    RenderRemoteDlg(st);
}

LRESULT CALLBACK RemEditProc(HWND ed, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = reinterpret_cast<RemoteDlgState*>(GetWindowLongPtrW(ed, GWLP_USERDATA));
    if (msg == WM_KEYDOWN) {
        if (wp == VK_RETURN || wp == VK_ESCAPE) {
            if (st) { CommitEdit(st); RenderRemoteDlg(st); }
            return 0;
        }
        if (wp == 'A' && (GetKeyState(VK_CONTROL) & 0x8000)) {
            SendMessageW(ed, EM_SETSEL, 0, -1);
            if (st) RenderRemoteDlg(st);
            return 0;
        }
    }
    if (msg == WM_CHAR && wp == 1) return 0;
    const LRESULT r = (st && st->orig_edit_proc) ? CallWindowProcW(st->orig_edit_proc, ed, msg, wp, lp)
                                                 : DefWindowProcW(ed, msg, wp, lp);
    if (st && (msg == WM_CHAR || msg == WM_KEYDOWN || msg == WM_KEYUP ||
               msg == WM_PASTE || msg == WM_CUT || msg == WM_CLEAR || msg == WM_UNDO ||
               msg == EM_SETSEL || msg == WM_IME_COMPOSITION || msg == WM_IME_ENDCOMPOSITION)) {
        SyncEdit(st);
        RenderRemoteDlg(st);
    }
    return r;
}

LRESULT CALLBACK RemoteDlgProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = reinterpret_cast<RemoteDlgState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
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
            const float sc = 96.0f / st->host_ui.Dpi();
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
            RenderRemoteDlg(st);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_LBUTTONDOWN:
            if (st) {
                const float sc = 96.0f / st->host_ui.Dpi();
                const float x = GET_X_LPARAM(lp) * sc, y = GET_Y_LPARAM(lp) * sc;
                for (int i = static_cast<int>(st->hits.size()) - 1; i >= 0; --i) {
                    const auto& h = st->hits[static_cast<size_t>(i)];
                    if (x < h.r.left || x > h.r.right || y < h.r.top || y > h.r.bottom) continue;
                    int fid = 0;
                    bool mask = false;
                    if (h.kind == RemHitKind::FieldName) fid = 1;
                    else if (h.kind == RemHitKind::FieldHost) fid = 2;
                    else if (h.kind == RemHitKind::FieldPort) fid = 3;
                    else if (h.kind == RemHitKind::FieldPath) fid = 4;
                    else if (h.kind == RemHitKind::FieldUser) fid = 5;
                    else if (h.kind == RemHitKind::FieldPass) { fid = 6; mask = !st->show_pass; }
                    if (fid != 0) {
                        BeginEdit(st, fid);
                        st->edit_drag.active_rect = h.r;
                        st->edit_drag.active_mask = mask;
                        const auto* fp = FieldPtr(st, fid);
                        st->edit_drag.BeginMouseSelect(hwnd, st->edit_hwnd, st->host_ui.DWrite(),
                                                       st->f_body.Get(), fp ? *fp : L"", x);
                        RenderRemoteDlg(st);
                        return 0;
                    }
                    break;
                }
            }
            return 0;
        case WM_LBUTTONDBLCLK:
            if (st && st->active_field != 0) {
                const float sc = 96.0f / st->host_ui.Dpi();
                const float x = GET_X_LPARAM(lp) * sc, y = GET_Y_LPARAM(lp) * sc;
                const auto& ar = st->edit_drag.active_rect;
                if (x >= ar.left && x <= ar.right && y >= ar.top && y <= ar.bottom) {
                    const auto* fp = FieldPtr(st, st->active_field);
                    st->edit_drag.DoubleClickSelect(st->edit_hwnd, st->host_ui.DWrite(),
                                                    st->f_body.Get(), fp ? *fp : L"", x);
                    RenderRemoteDlg(st);
                    return 0;
                }
            }
            return 0;
        case WM_MOUSEMOVE:
            if (st) {
                const float sc = 96.0f / st->host_ui.Dpi();
                const float x = GET_X_LPARAM(lp) * sc, y = GET_Y_LPARAM(lp) * sc;
                if (st->edit_drag.dragging && st->active_field != 0) {
                    const auto* fp = FieldPtr(st, st->active_field);
                    if (st->edit_drag.UpdateMouseSelect(st->edit_hwnd, st->host_ui.DWrite(),
                                                        st->f_body.Get(), fp ? *fp : L"", x)) {
                        RenderRemoteDlg(st);
                    }
                    return 0;
                }
                int nh = -1;
                for (int i = static_cast<int>(st->hits.size()) - 1; i >= 0; --i) {
                    const auto& r = st->hits[static_cast<size_t>(i)].r;
                    if (x >= r.left && x <= r.right && y >= r.top && y <= r.bottom) { nh = i; break; }
                }
                if (nh != st->hover_idx) { st->hover_idx = nh; RenderRemoteDlg(st); }
            }
            return 0;
        case WM_CAPTURECHANGED:
            if (st) st->edit_drag.dragging = false;
            return 0;
        case WM_LBUTTONUP:
            if (st) {
                if (st->edit_drag.dragging) {
                    st->edit_drag.EndMouseSelect(hwnd);
                    RenderRemoteDlg(st);
                    return 0;
                }
                const float sc = 96.0f / st->host_ui.Dpi();
                HandleRemoteClick(hwnd, st, GET_X_LPARAM(lp) * sc, GET_Y_LPARAM(lp) * sc);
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

bool ShowAddRemoteConnectionDialog(HWND owner, remote::RemoteProfile& out_profile,
                                   bool is_edit, const core::ThemeConfig& theme,
                                   const core::ThemePalette& palette,
                                   const remote::LanPeerInfo* lan_peer) {
    static bool reg = false;
    if (!reg) {
        WNDCLASSEXW wc{sizeof(wc)};
        wc.style = CS_DBLCLKS;
        wc.lpfnWndProc = RemoteDlgProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = L"BlinkRemoteGlassDlg";
        RegisterClassExW(&wc);
        reg = true;
    }

    RemoteDlgState st;
    st.out = &out_profile;
    st.is_edit = is_edit;
    st.theme = theme;
    st.pal = palette;
    // Seed per-protocol port slots with the selected LAN peer's advertised ports when available
    if (lan_peer) {
        if (lan_peer->port > 0) st.port_by_proto[static_cast<size_t>(remote::RemoteProtocol::WebDav)] = std::to_wstring(lan_peer->port);
        if (lan_peer->sftp_port > 0) st.port_by_proto[static_cast<size_t>(remote::RemoteProtocol::Sftp)] = std::to_wstring(lan_peer->sftp_port);
        st.port_by_proto[static_cast<size_t>(remote::RemoteProtocol::Smb)] = L"445";
    }
    if (is_edit || !out_profile.endpoint.empty()) {
        st.proto = out_profile.protocol;
        st.name = out_profile.name;
        st.host = out_profile.endpoint;
        st.port_str = (out_profile.port > 0) ? std::to_wstring(out_profile.port) : st.port_by_proto[static_cast<size_t>(st.proto)];
        st.path = out_profile.remote_root;
        st.user = out_profile.username;
        st.pass = out_profile.password;
        st.key_path = out_profile.key_path;
        st.allow_self_signed = out_profile.allow_self_signed;
        st.use_https = (out_profile.protocol == remote::RemoteProtocol::WebDav) &&
                       !out_profile.allow_http &&
                       (_wcsnicmp(out_profile.endpoint.c_str(), L"http://", 7) != 0);
        if (out_profile.protocol == remote::RemoteProtocol::WebDav) {
            std::wstring raw = StripSchemePrefix(out_profile.endpoint);
            const size_t sl = raw.find(L'/');
            std::wstring authority = (sl == std::wstring::npos) ? raw : raw.substr(0, sl);
            std::wstring url_path = (sl == std::wstring::npos) ? L"" : raw.substr(sl);
            const size_t colon = authority.rfind(L':');
            if (colon != std::wstring::npos && authority.find(L']') == std::wstring::npos) {
                const std::wstring pstr = authority.substr(colon + 1);
                if (!pstr.empty() && out_profile.port == 0) st.port_str = pstr;
                authority = authority.substr(0, colon);
            } else if (out_profile.port == 0) {
                st.port_str = st.use_https ? L"443" : L"80";
            }
            st.host = authority;
            if (!url_path.empty() && url_path != L"/") {
                if (url_path.back() != L'/') url_path.push_back(L'/');
                st.path = url_path;
            } else if (st.path.empty()) {
                st.path = L"/";
            }
        }
        const size_t cur_idx = static_cast<size_t>(st.proto);
        if (cur_idx < 3) {
            st.port_by_proto[cur_idx] = st.port_str;
            st.path_by_proto[cur_idx] = st.path;
        }
    } else {
        st.proto = remote::RemoteProtocol::Sftp;
        st.port_str = st.port_by_proto[static_cast<size_t>(remote::RemoteProtocol::Sftp)];
        st.path = st.path_by_proto[static_cast<size_t>(remote::RemoteProtocol::Sftp)];
    }

    const float dpi = static_cast<float>(owner ? GetDpiForWindow(owner) : 96);
    const int win_w = static_cast<int>(510.0f * dpi / 96.0f);
    const int win_h = static_cast<int>(458.0f * dpi / 96.0f);
    RECT orc{};
    if (owner) GetWindowRect(owner, &orc);
    const int wx = owner ? (orc.left + (orc.right - orc.left - win_w) / 2) : CW_USEDEFAULT;
    const int wy = owner ? (orc.top + (orc.bottom - orc.top - win_h) / 2) : CW_USEDEFAULT;

    const DWORD style = (WS_OVERLAPPEDWINDOW & ~WS_SYSMENU & ~WS_MAXIMIZEBOX & ~WS_MINIMIZEBOX & ~WS_THICKFRAME) | WS_CLIPCHILDREN;
    HWND dlg = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP, L"BlinkRemoteGlassDlg", L"远端存储连接", style,
                               wx, wy, win_w, win_h, owner, nullptr, GetModuleHandleW(nullptr), &st);
    if (!dlg) return false;
    st.hwnd = dlg;

    st.edit_hwnd = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | ES_AUTOHSCROLL, -2000, -2000, 200, 24,
                                   dlg, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (st.edit_hwnd) {
        SetWindowLongPtrW(st.edit_hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&st));
        st.orig_edit_proc = reinterpret_cast<WNDPROC>(
            SetWindowLongPtrW(st.edit_hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&RemEditProc)));
    }

    if (!st.host_ui.Initialize(dlg, static_cast<uint32_t>(win_w), static_cast<uint32_t>(win_h), dpi)) {
        DestroyWindow(dlg);
        return false;
    }
    st.host_ui.ApplyWindowBackdrop(dlg, theme.backdrop, palette.is_dark, theme.glass_intensity, theme.surface_opacity, false);
    st.f_title = st.host_ui.CreateTextFormat(L"Segoe UI Variable Text", 16.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    st.f_h2 = st.host_ui.CreateTextFormat(L"Segoe UI Variable Text", 13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    st.f_body = st.host_ui.CreateTextFormat(L"Segoe UI Variable Text", 13.0f, DWRITE_FONT_WEIGHT_NORMAL);
    st.f_small = st.host_ui.CreateTextFormat(L"Segoe UI Variable Text", 12.0f, DWRITE_FONT_WEIGHT_NORMAL);
    st.f_small_wrap = st.host_ui.CreateTextFormat(L"Segoe UI Variable Text", 11.8f, DWRITE_FONT_WEIGHT_NORMAL,
                                                  DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
    if (st.f_small_wrap) st.f_small_wrap->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
    st.f_center = st.host_ui.CreateTextFormat(L"Segoe UI Variable Text", 12.5f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_CENTER);

    SetWindowPos(dlg, nullptr, 0, 0, 0, 0, SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER);
    if (owner) EnableWindow(owner, FALSE);
    ui::ShowGlassWindow(dlg, SW_SHOW, [&st]() { RenderRemoteDlg(&st); }, &st.host_ui);

    MSG m{};
    while (!st.done && GetMessageW(&m, nullptr, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessage(&m);
    }
    if (owner) { EnableWindow(owner, TRUE); SetForegroundWindow(owner); }
    return st.accepted;
}

} // namespace blink::app

#include <winsock2.h>
#include <ws2tcpip.h>
#include "ShareManagerDialog.h"
#include "Blink/UI/GlassTextInput.h"
#include "FolderPickerDialog.h"
#include "Blink/Remote/ClipboardSync.h"
#include "Blink/UI/DCompHost.h"

#include <dwmapi.h>
#include <shellapi.h>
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
    ProtoTab,
    ProtoToggle,
    ProtoJumpFolders,
    FieldPort,
    FieldDomain,
    FieldPasvRange,
    FieldIdleSec,
    CopyConnLeft,
    CopyConnRight,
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
    SelectNicAuto,
    SelectNicItem,
    RefreshNicBtn,
    ToggleClipSync,
    ClipProbePeersBtn,
    ClipTestSendBtn,
    FieldClipPort,
    FieldClipRoom,
    FieldClipRelay,
    ToggleDavHttp,
    ToggleDavHttps,
    FieldDavHttpsPort,
    FieldDavCert,
    BtnAllowFirewall,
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
    std::function<void(const remote::ShareConfig&)> on_save;
    bool modeless = true;
    core::ThemeConfig theme;
    core::ThemePalette pal;
    bool accepted = false;
    bool done = false;
    int tab = 0;          // 0=服务与网络, 1=共享文件夹, 2=账号与直链
    int proto_tab = 1;    // 0=SMB, 1=WebDAV, 2=SFTP, 3=NFS, 4=DLNA
    int active_field = 0; // 0=none, 1=port, 2=domain, 3=user, 4=pass, 5=pasv, 6=idle
    std::wstring port_str;
    std::wstring pasv_str;
    std::wstring idle_str;
    std::wstring clip_port_str;
    std::wstring dav_https_port_str;
    uint16_t saved_ports[5] = {445, 52440, 2222, 2049, 8200};
    uint16_t saved_dav_https_port = 52443;
    uint16_t saved_clip_port = 52442;
    bool port_in_use = false;
    bool dav_https_in_use = false;
    bool clip_port_in_use = false;
    std::wstring port_warn_text;
    std::wstring conn_left_url;
    std::wstring conn_right_url;
    int hover_idx = -1;
    std::wstring toast;
    std::vector<remote::LanAdapterInfo> adapters;
    std::vector<ShareHit> hits;

    HWND hwnd = nullptr;
    HWND edit_hwnd = nullptr;
    WNDPROC orig_edit_proc = nullptr;
    ui::GlassEditDragState edit_drag;
    ui::DCompHost host;
    ui::ComPtr<IDWriteTextFormat> f_title, f_h2, f_body, f_small, f_small_wrap, f_center, f_tab_active;
};

bool& ProtoEnabledRef(remote::ShareConfig& c, int ptab) {
    switch (ptab) {
        case 0: return c.enable_smb;
        case 1: return c.enable_webdav;
        case 2: return c.enable_sftp;
        case 3: return c.enable_nfs;
        default: return c.enable_dlna;
    }
}

uint16_t& ProtoPortRef(remote::ShareConfig& c, int ptab) {
    switch (ptab) {
        case 0: return c.smb_port;
        case 1: return c.port;
        case 2: return c.sftp_port;
        case 3: return c.nfs_port;
        default: return c.dlna_port;
    }
}

bool IsLocalTcpPortOccupied(uint16_t port, uint16_t own_listening_port) {
    if (port == 0 || port == own_listening_port) return false;
    WSADATA wsa{};
    static bool wsa_ok = (WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
    (void)wsa_ok;
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return false;
    BOOL excl = TRUE;
    setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&excl), sizeof(excl));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);
    const int rc = bind(s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr));
    const int err = (rc == SOCKET_ERROR) ? WSAGetLastError() : 0;
    closesocket(s);
    return (rc == SOCKET_ERROR) && (err == WSAEADDRINUSE || err == WSAEACCES);
}

void UpdatePortOccupancy(ShareDlgState* st) {
    if (!st) return;
    const bool cur_proto_on = (st->proto_tab >= 0 && st->proto_tab < 5) && ProtoEnabledRef(st->work, st->proto_tab);
    const bool check_main_port = cur_proto_on && (st->proto_tab != 1 || st->work.webdav_http_enabled);
    const uint16_t p = static_cast<uint16_t>(std::clamp(_wtoi(st->port_str.c_str()), 0, 65535));
    const uint16_t own_p = check_main_port ? st->saved_ports[st->proto_tab] : 0;
    st->port_in_use = check_main_port && IsLocalTcpPortOccupied(p, own_p);

    const bool check_https_port = (st->proto_tab == 1) && st->work.enable_webdav && st->work.webdav_https_enabled;
    const uint16_t hp = static_cast<uint16_t>(std::clamp(_wtoi(st->dav_https_port_str.c_str()), 0, 65535));
    const uint16_t own_hp = check_https_port ? st->saved_dav_https_port : 0;
    st->dav_https_in_use = check_https_port && IsLocalTcpPortOccupied(hp, own_hp);

    const uint16_t cp = static_cast<uint16_t>(std::clamp(_wtoi(st->clip_port_str.c_str()), 0, 65535));
    const uint16_t own_cp = st->work.clipboard_sync_enabled ? st->saved_clip_port : 0;
    st->clip_port_in_use = st->work.clipboard_sync_enabled && IsLocalTcpPortOccupied(cp, own_cp);

    st->port_warn_text.clear();
    if (st->port_in_use) {
        st->port_warn_text = L"⚠ 端口 " + std::to_wstring(p) + L" 已被占用";
    } else if (st->dav_https_in_use) {
        st->port_warn_text = L"⚠ HTTPS 端口 " + std::to_wstring(hp) + L" 已被占用";
    }
}

void LoadProtoStrings(ShareDlgState* st) {
    st->port_str = std::to_wstring(ProtoPortRef(st->work, st->proto_tab));
    st->pasv_str = std::to_wstring(st->work.ftp_pasv_min) + L"-" + std::to_wstring(st->work.ftp_pasv_max);
    st->idle_str = std::to_wstring(st->work.ftp_idle_sec);
    UpdatePortOccupancy(st);
}

void SyncMasterEnabled(remote::ShareConfig& c) {
    c.enable_ftp = false;
    c.enabled = c.enable_smb || c.enable_webdav || c.enable_sftp || c.enable_nfs || c.enable_dlna;
}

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
    if (field == 5) return &st->pasv_str;
    if (field == 6) return &st->idle_str;
    if (field == 7) return &st->clip_port_str;
    if (field == 8) return &st->work.clipboard_room_key;
    if (field == 9) return &st->work.clipboard_relay_url;
    if (field == 10) return &st->dav_https_port_str;
    if (field == 11) return &st->work.webdav_cert_source;
    return nullptr;
}

void SyncEditToField(ShareDlgState* st) {
    if (!st || !st->edit_hwnd || st->active_field == 0) return;
    wchar_t buf[512]{};
    GetWindowTextW(st->edit_hwnd, buf, static_cast<int>(std::size(buf)));
    if (auto* dst = FieldStorage(st, st->active_field)) *dst = buf;
    if (st->active_field == 1) {
        const int p = _wtoi(st->port_str.c_str());
        if (p >= 1 && p <= 65535) ProtoPortRef(st->work, st->proto_tab) = static_cast<uint16_t>(p);
    } else if (st->active_field == 5) {
        const size_t dash = st->pasv_str.find(L'-');
        if (dash != std::wstring::npos) {
            const int lo = _wtoi(st->pasv_str.substr(0, dash).c_str());
            const int hi = _wtoi(st->pasv_str.substr(dash + 1).c_str());
            if (lo >= 1024 && hi >= lo && hi <= 65535) {
                st->work.ftp_pasv_min = static_cast<uint16_t>(lo);
                st->work.ftp_pasv_max = static_cast<uint16_t>(hi);
            }
        }
    } else if (st->active_field == 6) {
        const int s = _wtoi(st->idle_str.c_str());
        if (s >= 30 && s <= 86400) st->work.ftp_idle_sec = static_cast<uint32_t>(s);
    } else if (st->active_field == 7) {
        const int cp = _wtoi(st->clip_port_str.c_str());
        if (cp >= 1024 && cp <= 65535) st->work.clipboard_port = static_cast<uint16_t>(cp);
    } else if (st->active_field == 10) {
        const int hp = _wtoi(st->dav_https_port_str.c_str());
        if (hp >= 1 && hp <= 65535) st->work.webdav_https_port = static_cast<uint16_t>(hp);
    }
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
    std::wstring path;
    if (ShowBlinkFolderPicker(hwnd, st->theme, st->pal, path, L"选择共享目录")) {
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
        st->toast = L"已添加共享目录：" + path;
    }
}

void AllowBlinkFirewallRulesUac(HWND owner, ShareDlgState* st) {
    if (!st) return;
    wchar_t exe_buf[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe_buf, MAX_PATH);
    const std::wstring self_exe(exe_buf);

    const uint16_t dav_port = st->work.port ? st->work.port : 52440;
    const uint16_t sftp_port = st->work.sftp_port ? st->work.sftp_port : 2222;
    const uint16_t clip_port = st->work.clipboard_port ? st->work.clipboard_port : 52442;
    const uint16_t https_port = st->work.webdav_https_port ? st->work.webdav_https_port : 52443;

    const std::wstring udp_ports = L"52441,52451,52461," + std::to_wstring(clip_port);
    std::wstring tcp_ports = std::to_wstring(dav_port) + L"," +
                             std::to_wstring(sftp_port) + L"," +
                             std::to_wstring(clip_port);
    if (st->work.webdav_https_enabled && https_port != dav_port) {
        tcp_ports += L"," + std::to_wstring(https_port);
    }

    std::wstring cmd = L"/c "
        L"netsh advfirewall firewall delete rule name="Blink File Manager (Program)" >nul 2>&1 & "
        L"netsh advfirewall firewall delete rule name="Blink LAN Discovery & Clipboard (UDP)" >nul 2>&1 & "
        L"netsh advfirewall firewall delete rule name="Blink File Share & Clipboard (TCP)" >nul 2>&1 & ";
    if (!self_exe.empty()) {
        cmd += L"netsh advfirewall firewall add rule name="Blink File Manager (Program)" "
               L"dir=in action=allow program="" + self_exe + L"" enable=yes profile=any >nul & ";
    }
    cmd += L"netsh advfirewall firewall add rule name="Blink LAN Discovery & Clipboard (UDP)" "
           L"dir=in action=allow protocol=UDP localport=" + udp_ports + L" profile=any >nul & "
           L"netsh advfirewall firewall add rule name="Blink File Share & Clipboard (TCP)" "
           L"dir=in action=allow protocol=TCP localport=" + tcp_ports + L" profile=any >nul";

    SHELLEXECUTEINFOW sei{sizeof(sei)};
    sei.fMask = SEE_MASK_NOCLOSEPROCESS;
    sei.hwnd = owner;
    sei.lpVerb = L"runas";
    sei.lpFile = L"cmd.exe";
    sei.lpParameters = cmd.c_str();
    sei.nShow = SW_HIDE;

    if (!ShellExecuteExW(&sei) || !sei.hProcess) {
        const DWORD err = GetLastError();
        st->toast = (err == ERROR_CANCELLED)
            ? L"已取消管理员授权，未修改防火墙规则"
            : L"无法启动防火墙授权命令";
        return;
    }

    WaitForSingleObject(sei.hProcess, 10000);
    DWORD exit_code = 1;
    GetExitCodeProcess(sei.hProcess, &exit_code);
    CloseHandle(sei.hProcess);
    if (exit_code == 0) {
        st->toast = L"✓ 已放行防火墙规则（UDP " + udp_ports + L" / TCP " + tcp_ports + L" 及 Blink.exe）";
    } else {
        st->toast = L"防火墙规则配置返回码 " + std::to_wstring(exit_code);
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
        float sx = 0.0f;
        ui::DrawGlassEditField(dc, st->host.DWrite(), st->f_body.Get(), r, val, ph, focused, mask,
                               st->edit_hwnd, b_txt.Get(), b_mut.Get(), b_acc.Get(), b_asub.Get(), &sx);
        if (focused) {
            st->edit_drag.active_rect = r;
            st->edit_drag.active_scroll_x = sx;
            st->edit_drag.active_mask = mask;
        }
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

    const wchar_t* nav_labels[] = {L"服务与网络", L"共享文件夹", L"账号与直链", L"网卡选择", L"剪贴板共享"};
    for (int i = 0; i < 5; ++i) {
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
        // fnOS-style top 5-protocol horizontal tab bar: SMB | WebDAV | SFTP | NFS | DLNA
        const wchar_t* pnames[] = {L"SMB", L"WebDAV", L"SFTP", L"NFS", L"DLNA"};
        const wchar_t* ptitles[] = {L"SMB 服务", L"WebDAV 服务", L"SFTP 服务", L"NFS 服务", L"DLNA 服务"};
        const wchar_t* pdescs[] = {
            L"提示：Windows 系统独占 445 端口且资源管理器不支持改端口；建议双方都使用 Blink，或直接使用 WebDAV 服务",
            L"【内置服务端已就绪】支持 Blink 局域网互连（左侧一键搜索设备）、资源管理器直连及浏览器下载",
            L"【内置 SFTP 服务端已就绪】支持同局域网 Blink 或任意 SFTP 客户端（WinSCP / FileZilla）加密直连",
            L"【配置已预留 · 暂未内置 NFS 服务端】当前已保存端口配置，推荐先使用内置 WebDAV 服务",
            L"【配置已预留 · 暂未内置 DLNA 服务端】当前已保存端口配置，局域网影音播放推荐先使用 WebDAV"
        };
        float px = cx;
        for (int i = 0; i < 5; ++i) {
            const float tw = (i == 1) ? 74.0f : 58.0f;
            const D2D1_RECT_F tr{px, 12.0f, px + tw, 44.0f};
            const bool active = (st->proto_tab == i);
            const bool hov = hit(tr, ShareHitKind::ProtoTab, i);
            txt(pnames[i], tr, active ? st->f_tab_active.Get() : st->f_center.Get(),
                active ? b_txt.Get() : (hov ? b_acc.Get() : b_mut.Get()));
            if (active) {
                dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(px + 10, 42, px + tw - 10, 45), 1.5f, 1.5f), b_acc.Get());
            }
            px += tw + 6.0f;
        }
        dc->DrawLine(D2D1::Point2F(cx, 45.0f), D2D1::Point2F(cx + cw, 45.0f), b_bdr.Get(), 1.0f);

        // 1. Main Protocol Service Card (toggle + auto-wrapping hint + port + folder range link)
        const bool p_on = ProtoEnabledRef(st->work, st->proto_tab);
        const uint16_t p_port = ProtoPortRef(st->work, st->proto_tab);
        const float c1_bot = (st->proto_tab == 1) ? 264.0f : 232.0f;
        const D2D1_RECT_F c1{cx, 54, cx + cw, c1_bot};
        glass_card(c1);
        txt(ptitles[st->proto_tab], D2D1::RectF(c1.left + 16, c1.top + 10, c1.right - 72, c1.top + 32), st->f_h2.Get(), b_txt.Get());
        txt(pdescs[st->proto_tab], D2D1::RectF(c1.left + 16, c1.top + 33, c1.right - 72, c1.top + 69), st->f_small_wrap.Get(), b_mut.Get());
        draw_toggle(c1.right - 58, c1.top + 18, p_on, ShareHitKind::ProtoToggle);

        dc->DrawLine(D2D1::Point2F(c1.left + 16, c1.top + 74), D2D1::Point2F(c1.right - 16, c1.top + 74), b_bdr.Get(), 0.8f);
        if (st->proto_tab == 1) {
            // Built-in WebDAV listens on HTTP; HTTPS requires an external reverse proxy (Caddy/Nginx/frp)
            draw_pill({c1.left + 16, c1.top + 82, c1.left + 126, c1.top + 108},
                      st->work.webdav_http_enabled ? L"✓ 内置 HTTP" : L"内置 HTTP", ShareHitKind::ToggleDavHttp, 0, st->work.webdav_http_enabled);
            draw_pill({c1.left + 134, c1.top + 82, c1.left + 296, c1.top + 108},
                      st->work.webdav_https_enabled ? L"✓ HTTPS（需反代）" : L"HTTPS（需反代）", ShareHitKind::ToggleDavHttps, 0, st->work.webdav_https_enabled);
            draw_pill({c1.right - 166, c1.top + 82, c1.right - 16, c1.top + 108}, L"设置可见文件夹范围 ↗", ShareHitKind::ProtoJumpFolders, 0, false);

            auto b_warn = st->host.CreateBrush({0.95f, 0.34f, 0.34f, 1.0f});
            txt(st->port_in_use ? L"HTTP ⚠占用" : L"HTTP 端口",
                D2D1::RectF(c1.left + 16, c1.top + 114, c1.left + 104, c1.top + 132),
                st->f_small.Get(), st->port_in_use ? b_warn.Get() : b_mut.Get());
            draw_input({c1.left + 16, c1.top + 134, c1.left + 100, c1.top + 162}, 1, ShareHitKind::FieldPort, st->port_str, L"52440");
            txt(st->dav_https_in_use ? L"反代HTTPS ⚠" : L"HTTPS端口(需反代)",
                D2D1::RectF(c1.left + 110, c1.top + 114, c1.left + 206, c1.top + 132),
                st->f_small.Get(), st->dav_https_in_use ? b_warn.Get() : b_mut.Get());
            draw_input({c1.left + 110, c1.top + 134, c1.left + 198, c1.top + 162}, 10, ShareHitKind::FieldDavHttpsPort, st->dav_https_port_str, L"52443");
            txt(L"公网 / 反代域名（可选）", D2D1::RectF(c1.left + 208, c1.top + 114, c1.right - 16, c1.top + 132), st->f_small.Get(), b_mut.Get());
            draw_input({c1.left + 208, c1.top + 134, c1.right - 16, c1.top + 162}, 2, ShareHitKind::FieldDomain, st->work.public_domain, L"如 https://nas.me:8443");

            txt(L"反代证书备注（内置服务仅监听 HTTP，HTTPS 需由 Caddy / Nginx / frp 终结 TLS）", D2D1::RectF(c1.left + 16, c1.top + 166, c1.right - 16, c1.top + 184), st->f_small.Get(), b_mut.Get());
            draw_input({c1.left + 16, c1.top + 184, c1.right - 16, c1.top + 204}, 11, ShareHitKind::FieldDavCert, st->work.webdav_cert_source, L"反代证书路径备注（可选）");
        } else {
            txt(L"服务端口", D2D1::RectF(c1.left + 16, c1.top + 80, c1.left + 124, c1.top + 100), st->f_small.Get(), b_mut.Get());
            draw_input({c1.left + 16, c1.top + 102, c1.left + 126, c1.top + 134}, 1, ShareHitKind::FieldPort, st->port_str, L"端口");
            txt(L"公网 / 内网穿透域名（可选，如 https://nas.me:8443）", D2D1::RectF(c1.left + 142, c1.top + 80, c1.right - 16, c1.top + 100), st->f_small.Get(), b_mut.Get());
            draw_input({c1.left + 142, c1.top + 102, c1.right - 16, c1.top + 134}, 2, ShareHitKind::FieldDomain, st->work.public_domain, L"点击输入自定义域名或穿透地址…");
            draw_pill({c1.left + 16, c1.top + 142, c1.left + 168, c1.top + 168}, L"设置可见文件夹范围 ↗", ShareHitKind::ProtoJumpFolders, 0, false);
            if (!st->port_warn_text.empty()) {
                auto b_warn = st->host.CreateBrush({0.95f, 0.34f, 0.34f, 1.0f});
                txt(st->port_warn_text, D2D1::RectF(c1.left + 178, c1.top + 144, c1.right - 16, c1.top + 168), st->f_small.Get(), b_warn.Get());
            }
        }

        // 2. 「连接方式」双卡片 (fnOS style)
        const float conn_y = c1_bot + 8.0f;
        txt(L"连接方式", D2D1::RectF(cx, conn_y, cx + 140, conn_y + 20), st->f_h2.Get(), b_txt.Get());
        const std::wstring ip = remote::PickPrimaryLanIp(st->work.bind_ip);
        const std::wstring port_s = std::to_wstring(p_port);
        std::wstring left_title, left_hint, right_title, right_hint;
        if (st->proto_tab == 0) {
            left_title = L"Mac / 跨平台"; left_hint = L"访达 → 前往 → 连接服务器";
            st->conn_left_url = L"smb://" + ip + (p_port == 445 ? L"" : (L":" + port_s));
            right_title = L"Windows 资源管理器"; right_hint = L"文件资源管理器地址栏输入";
            st->conn_right_url = L"\\\\" + ip;
        } else if (st->proto_tab == 1) {
            left_title = L"局域网 WebDAV（资源管理器 / Blink）"; left_hint = L"可直接粘贴至资源管理器或 Blink 远端";
            st->conn_left_url = L"http://" + ip + L":" + port_s + L"/dav/";
            right_title = L"浏览器网页 / 公网穿透"; right_hint = L"打开网页浏览下载或走自定义域名";
            const std::wstring pub = remote::BuildSharePublicUrl(st->work, L"", true);
            st->conn_right_url = pub.empty() ? (L"http://" + ip + L":" + port_s + L"/browse/") : pub;
        } else {
            const wchar_t* sch[] = {L"smb", L"http", L"sftp", L"nfs", L"http"};
            left_title = L"局域网地址"; left_hint = L"同局域网设备直接访问";
            st->conn_left_url = std::wstring(sch[st->proto_tab]) + L"://" + ip + L":" + port_s + L"/";
            right_title = L"公网 / 穿透地址"; right_hint = L"配置公网域名后可直接复制";
            st->conn_right_url = st->work.public_domain.empty() ? L"未配置公网域名" : st->work.public_domain;
        }
        const float half = (cw - 12.0f) * 0.5f;
        auto conn_card = [&](D2D1_RECT_F r, const std::wstring& t, const std::wstring& h, const std::wstring& url, ShareHitKind k) {
            glass_card(r);
            txt(t, D2D1::RectF(r.left + 14, r.top + 10, r.right - 14, r.top + 30), st->f_small.Get(), b_mut.Get());
            txt(h, D2D1::RectF(r.left + 14, r.top + 32, r.right - 14, r.top + 52), st->f_small.Get(), b_txt.Get());
            txt(url, D2D1::RectF(r.left + 14, r.top + 60, r.right - 64, r.top + 86), st->f_body.Get(), b_acc.Get());
            draw_pill({r.right - 56, r.top + 60, r.right - 12, r.top + 86}, L"复制", k, 0, false);
        };
        conn_card({cx, conn_y + 24, cx + half, conn_y + 118}, left_title, left_hint, st->conn_left_url, ShareHitKind::CopyConnLeft);
        conn_card({cx + half + 12, conn_y + 24, cx + cw, conn_y + 118}, right_title, right_hint, st->conn_right_url, ShareHitKind::CopyConnRight);

        // 3. 「其他连接方式」底部信息条 (IP / 端口 / 主机名)
        const float info_y = conn_y + 126;
        if (info_y + 52 < foot_y) {
            const D2D1_RECT_F c4{cx, info_y, cx + cw, std::min(foot_y - 8.0f, info_y + 66.0f)};
            glass_card(c4);
            txt(L"其他连接方式", D2D1::RectF(c4.left + 16, c4.top + 8, c4.right - 16, c4.top + 26), st->f_small.Get(), b_mut.Get());
            txt(L"IP 地址   " + ip, D2D1::RectF(c4.left + 16, c4.top + 30, c4.left + cw * 0.42f, c4.top + 54), st->f_body.Get(), b_txt.Get());
            txt(L"端口   " + port_s, D2D1::RectF(c4.left + cw * 0.43f, c4.top + 30, c4.left + cw * 0.68f, c4.top + 54), st->f_body.Get(), b_txt.Get());
            txt(L"主机名   " + (st->work.device_name.empty() ? L"Blink-PC" : st->work.device_name),
                D2D1::RectF(c4.left + cw * 0.69f, c4.top + 30, c4.right - 14, c4.top + 54), st->f_body.Get(), b_txt.Get());
        }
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
    } else if (st->tab == 2) {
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
    } else if (st->tab == 3) {
        // Tab 3: 网卡选择（指定局域网共享与链接生成的首选网卡）
        txt(L"网卡与局域网 IP 选择", D2D1::RectF(cx, 16, cx + cw - 150, 42), st->f_title.Get(), b_txt.Get());
        draw_pill({cx + cw - 144, 14, cx + cw - 44, 42}, L"刷新网卡", ShareHitKind::RefreshNicBtn, 0, false);

        float ny = 56.0f;
        const bool is_auto = st->work.bind_ip.empty();
        const D2D1_RECT_F auto_r{cx, ny, cx + cw, ny + 56.0f};
        const bool hov_auto = hit(auto_r, ShareHitKind::SelectNicAuto);
        dc->FillRoundedRectangle(D2D1::RoundedRect(auto_r, 10, 10), is_auto ? b_asub.Get() : (hov_auto ? b_hov.Get() : b_card.Get()));
        dc->DrawRoundedRectangle(D2D1::RoundedRect(auto_r, 10, 10), is_auto ? b_acc.Get() : b_bdr.Get(), is_auto ? 1.5f : 1.0f);
        txt(L"自动选择（优先含默认网关的物理网卡）", D2D1::RectF(auto_r.left + 14, auto_r.top + 8, auto_r.right - 90, auto_r.top + 28),
            st->f_h2.Get(), is_auto ? b_acc.Get() : b_txt.Get());
        txt(L"当前自动识别：" + remote::PickPrimaryLanIp(L""), D2D1::RectF(auto_r.left + 14, auto_r.top + 30, auto_r.right - 90, auto_r.bottom - 6),
            st->f_small.Get(), b_mut.Get());
        if (is_auto) txt(L"✓ 已选用", D2D1::RectF(auto_r.right - 84, auto_r.top, auto_r.right - 12, auto_r.bottom), st->f_center.Get(), b_acc.Get());
        ny += 64.0f;

        for (int i = 0; i < static_cast<int>(st->adapters.size()) && ny + 58.0f < foot_y; ++i) {
            const auto& ad = st->adapters[static_cast<size_t>(i)];
            const bool sel = (!is_auto && st->work.bind_ip == ad.ip);
            const D2D1_RECT_F ar{cx, ny, cx + cw, ny + 56.0f};
            const bool hov = hit(ar, ShareHitKind::SelectNicItem, i);
            dc->FillRoundedRectangle(D2D1::RoundedRect(ar, 10, 10), sel ? b_asub.Get() : (hov ? b_hov.Get() : b_card.Get()));
            dc->DrawRoundedRectangle(D2D1::RoundedRect(ar, 10, 10), sel ? b_acc.Get() : b_bdr.Get(), sel ? 1.5f : 1.0f);
            const std::wstring tag = ad.is_virtual ? L" [虚拟网卡]" : (ad.has_gateway ? L" [物理网卡 · 网关]" : L" [物理网卡]");
            txt(ad.name + tag, D2D1::RectF(ar.left + 14, ar.top + 8, ar.right - 150, ar.top + 28),
                st->f_h2.Get(), sel ? b_acc.Get() : b_txt.Get());
            txt(ad.description, D2D1::RectF(ar.left + 14, ar.top + 30, ar.right - 150, ar.bottom - 6),
                st->f_small.Get(), b_mut.Get());
            txt(ad.ip, D2D1::RectF(ar.right - 144, ar.top, ar.right - 14, ar.bottom),
                st->f_center.Get(), sel ? b_acc.Get() : b_txt.Get());
            ny += 64.0f;
        }
    } else {
        // Tab 4: 跨设备剪贴板共享（含 4 层防广播风暴保护）
        txt(L"跨设备剪贴板共享", D2D1::RectF(cx, 16, cx + cw - 48, 42), st->f_title.Get(), b_txt.Get());
        const D2D1_RECT_F cc{cx, 54, cx + cw, 134};
        glass_card(cc);
        txt(L"开启局域网剪贴板同步（UDP + 256 KB TCP 可靠互通）", D2D1::RectF(cc.left + 16, cc.top + 12, cc.right - 72, cc.top + 34), st->f_h2.Get(), b_txt.Get());
        txt(L"短文本走 UDP 秒级广播，长文本（最高 256 KB）自动走 TCP 可靠传输；内置 4 层防广播风暴与回环抑制",
            D2D1::RectF(cc.left + 16, cc.top + 36, cc.right - 72, cc.bottom - 8), st->f_small_wrap.Get(), b_mut.Get());
        draw_toggle(cc.right - 58, cc.top + 22, st->work.clipboard_sync_enabled, ShareHitKind::ToggleClipSync);

        const D2D1_RECT_F cp{cx, 146, cx + cw, 316};
        glass_card(cp);
        txt(L"UDP / TCP 端口", D2D1::RectF(cp.left + 16, cp.top + 14, cp.left + 146, cp.top + 34), st->f_small.Get(), b_mut.Get());
        txt(L"设备配对口令（留空=局域网公开；填写相同口令的 Blink 才互通）", D2D1::RectF(cp.left + 158, cp.top + 14, cp.right - 16, cp.top + 34), st->f_small.Get(), b_mut.Get());
        draw_input({cp.left + 16, cp.top + 38, cp.left + 140, cp.top + 72}, 7, ShareHitKind::FieldClipPort, st->clip_port_str, L"52442");
        draw_input({cp.left + 158, cp.top + 38, cp.right - 16, cp.top + 72}, 8, ShareHitKind::FieldClipRoom, st->work.clipboard_room_key, L"可选配对口令…");

        txt(L"公网中继服务器地址（暂未启用，留空默认走局域网广播 + 点对点单播）", D2D1::RectF(cp.left + 16, cp.top + 88, cp.right - 16, cp.top + 108), st->f_small.Get(), b_mut.Get());
        draw_input({cp.left + 16, cp.top + 112, cp.right - 16, cp.top + 146}, 9, ShareHitKind::FieldClipRelay, st->work.clipboard_relay_url, L"留空走局域网互通…");

        // Live LAN Clipboard Connection Status & Online Peers Card
        const D2D1_RECT_F cs{cx, 328, cx + cw, foot_y - 14};
        glass_card(cs);
        const bool running = remote::IsClipboardSyncRunning();
        const std::wstring last_err = remote::GetClipboardSyncLastError();
        const auto peers = remote::GetOnlineClipboardPeers();
        const std::wstring lan_ip = remote::PickPrimaryLanIp(st->work.bind_ip);

        std::wstring status_line;
        core::ColorRgba dot_col{0.55f, 0.58f, 0.65f, 1.0f};
        if (!last_err.empty()) {
            status_line = L"监听异常：" + last_err;
            dot_col = p.danger;
        } else if (running) {
            status_line = L"已监听 UDP/TCP " + std::to_wstring(st->work.clipboard_port) +
                          L"（本机 " + lan_ip + L"）· 在线同口令设备：" + std::to_wstring(peers.size()) + L" 台";
            dot_col = {0.22f, 0.78f, 0.45f, 1.0f};
        } else {
            status_line = st->work.clipboard_sync_enabled
                ? L"待保存生效（请点击右下角「保存并应用」启动监听）"
                : L"未开启局域网剪贴板监听";
        }
        auto br_dot = st->host.CreateBrush(dot_col);
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cs.left + 22, cs.top + 23), 4.5f, 4.5f), br_dot.Get());
        txt(status_line, D2D1::RectF(cs.left + 34, cs.top + 13, cs.right - 210, cs.top + 35), st->f_small.Get(), b_txt.Get());

        draw_pill({cs.right - 202, cs.top + 10, cs.right - 114, cs.top + 36}, L"探测设备", ShareHitKind::ClipProbePeersBtn, 0, false);
        draw_pill({cs.right - 106, cs.top + 10, cs.right - 14, cs.top + 36}, L"测试发送", ShareHitKind::ClipTestSendBtn, 0, false);

        if (peers.empty()) {
            txt(running ? L"暂未发现其他在线 Blink 设备（请确保对方也已开启「剪贴板共享」、端口与口令一致，且防火墙放行 UDP）"
                        : L"开启并保存后，将自动发现同局域网内的其他 Blink 设备并建立点对点直连。",
                D2D1::RectF(cs.left + 16, cs.top + 44, cs.right - 16, cs.bottom - 10),
                st->f_small_wrap.Get(), b_mut.Get());
        } else {
            std::wstring peer_list;
            for (size_t pi = 0; pi < peers.size(); ++pi) {
                if (pi > 0) peer_list += L"   |   ";
                peer_list += peers[pi].device_name + L" (" + peers[pi].ip + L":" + std::to_wstring(peers[pi].port) + L")";
            }
            txt(L"在线列表：" + peer_list,
                D2D1::RectF(cs.left + 16, cs.top + 44, cs.right - 16, cs.bottom - 10),
                st->f_small_wrap.Get(), b_acc.Get());
        }
    }

    // 3. Pinned Glass Footer Bar + One-Click UAC Firewall Port Rule Button in Left Rail
    dc->DrawLine(D2D1::Point2F(0, foot_y), D2D1::Point2F(W, foot_y), b_bdr.Get(), 1.0f);
    draw_pill({12, foot_y + 13, rail_w - 12, foot_y + 45}, L"🛡 放行防火墙端口", ShareHitKind::BtnAllowFirewall, 0, false);
    if (!st->toast.empty()) {
        txt(st->toast, D2D1::RectF(cx, foot_y + 14, W - 230, foot_y + 44), st->f_small.Get(), b_acc.Get());
    }
    draw_pill({W - 216, foot_y + 13, W - 132, foot_y + 45}, L"关闭", ShareHitKind::BtnCancel, 0, false);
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
        if (h.kind == ShareHitKind::FieldPasvRange) { BeginFieldEdit(st, 5); hit_input = true; break; }
        if (h.kind == ShareHitKind::FieldIdleSec) { BeginFieldEdit(st, 6); hit_input = true; break; }
        if (h.kind == ShareHitKind::FieldClipPort) { BeginFieldEdit(st, 7); hit_input = true; break; }
        if (h.kind == ShareHitKind::FieldClipRoom) { BeginFieldEdit(st, 8); hit_input = true; break; }
        if (h.kind == ShareHitKind::FieldClipRelay) { BeginFieldEdit(st, 9); hit_input = true; break; }
        if (h.kind == ShareHitKind::FieldDavHttpsPort) { BeginFieldEdit(st, 10); hit_input = true; break; }
        if (h.kind == ShareHitKind::FieldDavCert) { BeginFieldEdit(st, 11); hit_input = true; break; }
        CommitFieldEdit(st);
        switch (h.kind) {
            case ShareHitKind::CaptionClose:
            case ShareHitKind::BtnCancel:
                st->done = true;
                DestroyWindow(hwnd);
                return;
            case ShareHitKind::TabNav: st->tab = h.param; break;
            case ShareHitKind::ProtoTab:
                st->proto_tab = h.param;
                LoadProtoStrings(st);
                break;
            case ShareHitKind::ProtoToggle: {
                bool& en = ProtoEnabledRef(st->work, st->proto_tab);
                en = !en;
                SyncMasterEnabled(st->work);
                UpdatePortOccupancy(st);
                break;
            }
            case ShareHitKind::ProtoJumpFolders:
                st->tab = 1;
                break;
            case ShareHitKind::CopyConnLeft:
            case ShareHitKind::CopyConnRight: {
                const std::wstring& u = (h.kind == ShareHitKind::CopyConnLeft) ? st->conn_left_url : st->conn_right_url;
                if (u.empty() || u == L"未配置公网域名") st->toast = L"请先填写公网 / 穿透域名";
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
            case ShareHitKind::SelectNicAuto:
                st->work.bind_ip.clear();
                st->toast = L"已切换为自动选择物理网卡 (" + remote::PickPrimaryLanIp(L"") + L")";
                break;
            case ShareHitKind::SelectNicItem:
                if (h.param >= 0 && h.param < static_cast<int>(st->adapters.size())) {
                    const auto& ad = st->adapters[static_cast<size_t>(h.param)];
                    st->work.bind_ip = ad.ip;
                    st->toast = L"已指定网卡：" + ad.name + L" (" + ad.ip + L")";
                }
                break;
            case ShareHitKind::RefreshNicBtn:
                st->adapters = remote::EnumerateLanAdapters();
                st->toast = L"已刷新本机网卡列表（共 " + std::to_wstring(st->adapters.size()) + L" 项）";
                break;
            case ShareHitKind::ToggleClipSync:
                st->work.clipboard_sync_enabled = !st->work.clipboard_sync_enabled;
                st->toast = st->work.clipboard_sync_enabled ? L"已开启局域网剪贴板同步（点击保存生效）" : L"已关闭剪贴板同步";
                UpdatePortOccupancy(st);
                break;
            case ShareHitKind::ClipProbePeersBtn:
                if (!remote::IsClipboardSyncRunning()) {
                    st->toast = L"请先点击右下角「保存并应用」启动剪贴板监听后再探测";
                } else {
                    remote::ProbeClipboardPeers();
                    const auto cnt = remote::GetOnlineClipboardPeers().size();
                    st->toast = L"已发送局域网探测，当前在线设备：" + std::to_wstring(cnt) + L" 台";
                }
                break;
            case ShareHitKind::ClipTestSendBtn:
                if (!remote::IsClipboardSyncRunning()) {
                    st->toast = L"请先点击右下角「保存并应用」启动剪贴板监听";
                } else {
                    const std::wstring sample = L"[Blink 剪贴板测试] 来自 " +
                        (st->work.device_name.empty() ? L"Blink-PC" : st->work.device_name) +
                        L" (" + std::to_wstring(GetTickCount64() % 10000) + L")";
                    remote::NotifyLocalClipboardText(sample);
                    st->toast = L"已向局域网发送测试剪贴板文本";
                }
                break;
            case ShareHitKind::ToggleDavHttp:
                st->work.webdav_http_enabled = true;
                UpdatePortOccupancy(st);
                st->toast = L"内置 WebDAV 服务固定通过 HTTP 监听（开启 WebDAV 开关即保持监听）";
                break;
            case ShareHitKind::ToggleDavHttps:
                st->work.webdav_https_enabled = !st->work.webdav_https_enabled;
                UpdatePortOccupancy(st);
                st->toast = st->work.webdav_https_enabled
                    ? L"已标记 HTTPS 反代端口（内置 WebDAV 仅监听 HTTP，TLS 需配置 Caddy/Nginx 反代）"
                    : L"已关闭 WebDAV HTTPS 反代端口标记";
                break;
            case ShareHitKind::BtnAllowFirewall:
                AllowBlinkFirewallRulesUac(hwnd, st);
                break;
            case ShareHitKind::BtnSave:
                if (st->work.enabled && st->work.require_auth && st->work.password.empty()) {
                    st->tab = 2;
                    st->toast = L"已开启独立账号验证，请设置独立密码（或关闭验证开关）";
                    break;
                }
                UpdatePortOccupancy(st);
                if (st->port_in_use || st->dav_https_in_use) {
                    st->toast = st->port_warn_text + L"（仍可保存，但建议更换可用端口）";
                } else {
                    st->toast = L"✓ 已保存并应用共享配置";
                }
                if (st->out) *st->out = st->work;
                if (st->on_save) st->on_save(st->work);
                st->saved_ports[0] = st->work.smb_port;
                st->saved_ports[1] = st->work.port;
                st->saved_ports[2] = st->work.sftp_port;
                st->saved_ports[3] = st->work.nfs_port;
                st->saved_ports[4] = st->work.dlna_port;
                st->saved_dav_https_port = st->work.webdav_https_port;
                st->saved_clip_port = st->work.clipboard_port;
                st->accepted = true;
                RenderShareDlg(st);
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
    if (msg == WM_KEYDOWN) {
        if (wp == VK_RETURN || wp == VK_ESCAPE) {
            if (st) { CommitFieldEdit(st); RenderShareDlg(st); }
            return 0;
        }
        if (wp == 'A' && (GetKeyState(VK_CONTROL) & 0x8000)) {
            SendMessageW(ed, EM_SETSEL, 0, -1);
            if (st) RenderShareDlg(st);
            return 0;
        }
    }
    if (msg == WM_CHAR && wp == 1) return 0;
    const LRESULT r = (st && st->orig_edit_proc) ? CallWindowProcW(st->orig_edit_proc, ed, msg, wp, lp)
                                                 : DefWindowProcW(ed, msg, wp, lp);
    if (st && (msg == WM_CHAR || msg == WM_KEYDOWN || msg == WM_KEYUP ||
               msg == WM_PASTE || msg == WM_CUT || msg == WM_CLEAR || msg == WM_UNDO ||
               msg == EM_SETSEL || msg == WM_IME_COMPOSITION || msg == WM_IME_ENDCOMPOSITION)) {
        SyncEditToField(st);
        if (st->active_field == 1 || st->active_field == 10 || st->active_field == 7) {
            UpdatePortOccupancy(st);
            if (!st->port_warn_text.empty()) {
                st->toast = st->port_warn_text;
            } else if (st->toast.rfind(L"⚠", 0) == 0) {
                st->toast.clear();
            }
        }
        RenderShareDlg(st);
    }
    return r;
}

HWND g_share_hwnd = nullptr;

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
        case WM_NCACTIVATE:
            return DefWindowProcW(hwnd, msg, TRUE, lp); // Keep Win11 Acrylic/Mica alive when unfocused!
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
        case WM_LBUTTONDOWN:
            if (st) {
                const float sc = 96.0f / st->host.Dpi();
                const float x = GET_X_LPARAM(lp) * sc, y = GET_Y_LPARAM(lp) * sc;
                for (int i = static_cast<int>(st->hits.size()) - 1; i >= 0; --i) {
                    const auto& h = st->hits[static_cast<size_t>(i)];
                    if (x < h.r.left || x > h.r.right || y < h.r.top || y > h.r.bottom) continue;
                    int fid = 0;
                    bool mask = false;
                    if (h.kind == ShareHitKind::FieldPort) fid = 1;
                    else if (h.kind == ShareHitKind::FieldDomain) fid = 2;
                    else if (h.kind == ShareHitKind::FieldUser) fid = 3;
                    else if (h.kind == ShareHitKind::FieldPass) { fid = 4; mask = true; }
                    else if (h.kind == ShareHitKind::FieldPasvRange) fid = 5;
                    else if (h.kind == ShareHitKind::FieldIdleSec) fid = 6;
                    else if (h.kind == ShareHitKind::FieldClipPort) fid = 7;
                    else if (h.kind == ShareHitKind::FieldClipRoom) fid = 8;
                    else if (h.kind == ShareHitKind::FieldClipRelay) fid = 9;
                    else if (h.kind == ShareHitKind::FieldDavHttpsPort) fid = 10;
                    else if (h.kind == ShareHitKind::FieldDavCert) fid = 11;
                    if (fid != 0) {
                        BeginFieldEdit(st, fid);
                        st->edit_drag.active_rect = h.r;
                        st->edit_drag.active_mask = mask;
                        const auto* fp = FieldStorage(st, fid);
                        st->edit_drag.BeginMouseSelect(hwnd, st->edit_hwnd, st->host.DWrite(),
                                                       st->f_body.Get(), fp ? *fp : L"", x);
                        RenderShareDlg(st);
                        return 0;
                    }
                    break;
                }
            }
            return 0;
        case WM_LBUTTONDBLCLK:
            if (st && st->active_field != 0) {
                const float sc = 96.0f / st->host.Dpi();
                const float x = GET_X_LPARAM(lp) * sc, y = GET_Y_LPARAM(lp) * sc;
                const auto& ar = st->edit_drag.active_rect;
                if (x >= ar.left && x <= ar.right && y >= ar.top && y <= ar.bottom) {
                    const auto* fp = FieldStorage(st, st->active_field);
                    st->edit_drag.DoubleClickSelect(st->edit_hwnd, st->host.DWrite(),
                                                    st->f_body.Get(), fp ? *fp : L"", x);
                    RenderShareDlg(st);
                    return 0;
                }
            }
            return 0;
        case WM_MOUSEMOVE:
            if (st) {
                const float sc = 96.0f / st->host.Dpi();
                const float x = GET_X_LPARAM(lp) * sc, y = GET_Y_LPARAM(lp) * sc;
                if (st->edit_drag.dragging && st->active_field != 0) {
                    const auto* fp = FieldStorage(st, st->active_field);
                    if (st->edit_drag.UpdateMouseSelect(st->edit_hwnd, st->host.DWrite(),
                                                        st->f_body.Get(), fp ? *fp : L"", x)) {
                        RenderShareDlg(st);
                    }
                    return 0;
                }
                int nh = -1;
                for (int i = static_cast<int>(st->hits.size()) - 1; i >= 0; --i) {
                    const auto& r = st->hits[static_cast<size_t>(i)].r;
                    if (x >= r.left && x <= r.right && y >= r.top && y <= r.bottom) { nh = i; break; }
                }
                if (nh != st->hover_idx) { st->hover_idx = nh; RenderShareDlg(st); }
            }
            return 0;
        case WM_CAPTURECHANGED:
            if (st) st->edit_drag.dragging = false;
            return 0;
        case WM_LBUTTONUP:
            if (st) {
                if (st->edit_drag.dragging) {
                    st->edit_drag.EndMouseSelect(hwnd);
                    RenderShareDlg(st);
                    return 0;
                }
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
        case WM_NCDESTROY:
            if (g_share_hwnd == hwnd) g_share_hwnd = nullptr;
            if (st && st->modeless) {
                SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
                delete st;
            }
            return 0;
        default: break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace

void SyncShareManagerDialogTheme(const core::ThemeConfig& theme, const core::ThemePalette& palette) {
    if (!g_share_hwnd || !IsWindow(g_share_hwnd)) return;
    if (auto* st = reinterpret_cast<ShareDlgState*>(GetWindowLongPtrW(g_share_hwnd, GWLP_USERDATA))) {
        st->theme = theme;
        st->pal = palette;
        st->host.ApplyWindowBackdrop(g_share_hwnd, theme.backdrop, palette.is_dark,
                                     theme.glass_intensity, theme.surface_opacity);
        RenderShareDlg(st);
    }
}

void CloseShareManagerDialogIfOpen() {
    if (g_share_hwnd && IsWindow(g_share_hwnd)) {
        DestroyWindow(g_share_hwnd);
    }
    g_share_hwnd = nullptr;
}

void OpenModelessShareManagerDialog(
    HWND owner,
    const remote::ShareConfig& cfg,
    const core::ThemeConfig& theme,
    const core::ThemePalette& palette,
    std::function<void(const remote::ShareConfig& updated)> on_save,
    const std::wstring& initial_add_path) {
    if (g_share_hwnd && IsWindow(g_share_hwnd)) {
        auto* existing = reinterpret_cast<ShareDlgState*>(GetWindowLongPtrW(g_share_hwnd, GWLP_USERDATA));
        if (existing && !initial_add_path.empty()) {
            existing->tab = 1;
            bool dup = false;
            for (const auto& s : existing->work.shares) {
                if (_wcsicmp(s.local_path.c_str(), initial_add_path.c_str()) == 0) { dup = true; break; }
            }
            if (!dup) {
                existing->work.shares.push_back({remote::SanitizeShareAlias(initial_add_path), initial_add_path, true, true});
                existing->toast = L"已自动加入选中目录，点击「保存并应用」生效";
            }
            RenderShareDlg(existing);
        }
        ShowWindow(g_share_hwnd, SW_RESTORE);
        SetForegroundWindow(g_share_hwnd);
        return;
    }

    HINSTANCE inst = GetModuleHandleW(nullptr);
    static bool reg = false;
    if (!reg) {
        WNDCLASSEXW wc{sizeof(wc)};
        wc.style = CS_DBLCLKS;
        wc.lpfnWndProc = ShareDlgProc;
        wc.hInstance = inst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hIcon = static_cast<HICON>(LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, 32, 32, LR_DEFAULTCOLOR));
        wc.lpszClassName = L"BlinkShareGlassDlg";
        RegisterClassExW(&wc);
        reg = true;
    }

    auto* st = new ShareDlgState();
    st->work = cfg;
    st->out = nullptr;
    st->on_save = std::move(on_save);
    st->modeless = true;
    st->theme = theme;
    st->pal = palette;
    st->proto_tab = 0;
    LoadProtoStrings(st);
    st->clip_port_str = std::to_wstring(cfg.clipboard_port);
    st->dav_https_port_str = std::to_wstring(cfg.webdav_https_port);
    st->saved_ports[0] = st->work.smb_port;
    st->saved_ports[1] = st->work.port;
    st->saved_ports[2] = st->work.sftp_port;
    st->saved_ports[3] = st->work.nfs_port;
    st->saved_ports[4] = st->work.dlna_port;
    st->saved_dav_https_port = st->work.webdav_https_port;
    st->saved_clip_port = st->work.clipboard_port;
    st->adapters = remote::EnumerateLanAdapters();
    if (!initial_add_path.empty()) {
        st->tab = 1;
        bool dup = false;
        for (const auto& s : st->work.shares) {
            if (_wcsicmp(s.local_path.c_str(), initial_add_path.c_str()) == 0) { dup = true; break; }
        }
        if (!dup) {
            st->work.shares.push_back({remote::SanitizeShareAlias(initial_add_path), initial_add_path, true, true});
            st->toast = L"已自动加入选中目录，点击「保存并应用」生效";
        }
    }

    const float dpi = static_cast<float>(owner ? GetDpiForWindow(owner) : 96);
    const int win_w = static_cast<int>(760.0f * dpi / 96.0f);
    const int win_h = static_cast<int>(530.0f * dpi / 96.0f);
    RECT orc{};
    if (owner) GetWindowRect(owner, &orc);
    const int wx = owner ? (orc.left + (orc.right - orc.left - win_w) / 2 + 24) : CW_USEDEFAULT;
    const int wy = owner ? (orc.top + (orc.bottom - orc.top - win_h) / 2 + 20) : CW_USEDEFAULT;

    // Strip WS_SYSMENU so Win11 DWM never draws duplicate native _ / □ / × over our custom close button!
    const DWORD style = (WS_OVERLAPPEDWINDOW & ~WS_SYSMENU & ~WS_MAXIMIZEBOX & ~WS_THICKFRAME) | WS_CLIPCHILDREN;
    HWND dlg = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP, L"BlinkShareGlassDlg", L"Blink 共享中心", style,
                               wx, wy, win_w, win_h, nullptr, nullptr, inst, st);
    if (!dlg) {
        delete st;
        return;
    }
    st->hwnd = dlg;
    g_share_hwnd = dlg;

    st->edit_hwnd = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | ES_AUTOHSCROLL, -2000, -2000, 200, 24,
                                    dlg, nullptr, inst, nullptr);
    if (st->edit_hwnd) {
        SetWindowLongPtrW(st->edit_hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
        st->orig_edit_proc = reinterpret_cast<WNDPROC>(
            SetWindowLongPtrW(st->edit_hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&ShareEditProc)));
    }

    if (!st->host.Initialize(dlg, static_cast<uint32_t>(win_w), static_cast<uint32_t>(win_h), dpi)) {
        DestroyWindow(dlg);
        return;
    }
    st->host.ApplyWindowBackdrop(dlg, theme.backdrop, palette.is_dark, theme.glass_intensity, theme.surface_opacity, false);
    st->f_title = st->host.CreateTextFormat(L"Segoe UI Variable Text", 17.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    st->f_h2 = st->host.CreateTextFormat(L"Segoe UI Variable Text", 14.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    st->f_body = st->host.CreateTextFormat(L"Segoe UI Variable Text", 13.5f, DWRITE_FONT_WEIGHT_NORMAL);
    st->f_small = st->host.CreateTextFormat(L"Segoe UI Variable Text", 12.0f, DWRITE_FONT_WEIGHT_NORMAL);
    st->f_small_wrap = st->host.CreateTextFormat(L"Segoe UI Variable Text", 11.8f, DWRITE_FONT_WEIGHT_NORMAL,
                                                 DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
    if (st->f_small_wrap) st->f_small_wrap->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
    st->f_center = st->host.CreateTextFormat(L"Segoe UI Variable Text", 12.5f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_CENTER);
    st->f_tab_active = st->host.CreateTextFormat(L"Segoe UI Variable Text", 13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);

    SetWindowPos(dlg, nullptr, 0, 0, 0, 0, SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER);
    {
        RECT nrc{};
        GetClientRect(dlg, &nrc);
        st->host.Resize(static_cast<uint32_t>(std::max<LONG>(1, nrc.right - nrc.left)),
                        static_cast<uint32_t>(std::max<LONG>(1, nrc.bottom - nrc.top)), dpi);
    }
    ui::ShowGlassWindow(dlg, SW_SHOW, [st]() { RenderShareDlg(st); }, &st->host);
}

} // namespace blink::app

#include "RemoteDialog.h"

#include <commdlg.h>
#include <dwmapi.h>
#include <string>

namespace blink::app {

namespace {

constexpr int kIdName = 1001;
constexpr int kIdProtoSftp = 1002;
constexpr int kIdProtoWebDav = 1003;
constexpr int kIdProtoSmb = 1004;
constexpr int kIdUseHttps = 1005;
constexpr int kIdLblHost = 1006;
constexpr int kIdHost = 1007;
constexpr int kIdLblPort = 1008;
constexpr int kIdPort = 1009;
constexpr int kIdLblPath = 1010;
constexpr int kIdPath = 1011;
constexpr int kIdUser = 1012;
constexpr int kIdPass = 1013;
constexpr int kIdLblKey = 1014;
constexpr int kIdKey = 1015;
constexpr int kIdKeyBrowse = 1016;
constexpr int kIdAllowSelfSigned = 1017;
constexpr int kIdHint = 1018;
constexpr int kIdOk = IDOK;
constexpr int kIdCancel = IDCANCEL;

struct DialogState {
    remote::RemoteProfile* out = nullptr;
    remote::RemoteProtocol proto = remote::RemoteProtocol::Sftp;
    bool is_edit = false;
    bool is_dark = true;
    bool accepted = false;
    bool done = false;
    HFONT font = nullptr;
    HBRUSH br_bg = nullptr;
    HBRUSH br_edit = nullptr;
};

std::wstring GetItemText(HWND hwnd, int id) {
    wchar_t buf[1024]{};
    GetDlgItemTextW(hwnd, id, buf, static_cast<int>(std::size(buf)));
    std::wstring s(buf);
    while (!s.empty() && (s.front() == L' ' || s.front() == L'\t')) s.erase(s.begin());
    while (!s.empty() && (s.back() == L' ' || s.back() == L'\t')) s.pop_back();
    return s;
}

std::wstring StripSchemePrefix(std::wstring s) {
    const size_t pos = s.find(L"://");
    if (pos != std::wstring::npos) {
        s = s.substr(pos + 3);
    }
    while (!s.empty() && (s.front() == L'/' || s.front() == L'\\')) s.erase(s.begin());
    return s;
}

void ShowCtrl(HWND hwnd, int id, bool visible) {
    HWND c = GetDlgItem(hwnd, id);
    if (c) ShowWindow(c, visible ? SW_SHOW : SW_HIDE);
}

void SyncProtocolLayout(HWND hwnd, DialogState* st) {
    if (!st) return;
    const bool is_sftp = (st->proto == remote::RemoteProtocol::Sftp);
    const bool is_dav  = (st->proto == remote::RemoteProtocol::WebDav);
    const bool is_smb  = (st->proto == remote::RemoteProtocol::Smb);

    ShowCtrl(hwnd, kIdUseHttps, is_dav);
    ShowCtrl(hwnd, kIdLblPort, !is_smb);
    ShowCtrl(hwnd, kIdPort, !is_smb);
    ShowCtrl(hwnd, kIdLblKey, is_sftp);
    ShowCtrl(hwnd, kIdKey, is_sftp);
    ShowCtrl(hwnd, kIdKeyBrowse, is_sftp);
    ShowCtrl(hwnd, kIdAllowSelfSigned, is_dav);

    if (is_sftp) {
        SetDlgItemTextW(hwnd, kIdLblHost, L"主机 / IP:");
        SetDlgItemTextW(hwnd, kIdLblPath, L"起始目录:");
        SetDlgItemTextW(hwnd, kIdPort, L"22");
        SetDlgItemTextW(hwnd, kIdPath, L"/");
        SetDlgItemTextW(hwnd, kIdHint,
                        L"SFTP 基于 SSH 加密协议（默认端口 22，无需填写 http/https），默认挂载根目录 /。");
    } else if (is_dav) {
        const bool https = (IsDlgButtonChecked(hwnd, kIdUseHttps) == BST_CHECKED);
        SetDlgItemTextW(hwnd, kIdLblHost, L"域名 / IP:");
        SetDlgItemTextW(hwnd, kIdLblPath, L"远端路径:");
        SetDlgItemTextW(hwnd, kIdPort, https ? L"443" : L"80");
        SetDlgItemTextW(hwnd, kIdPath, L"/dav");
        SetDlgItemTextW(hwnd, kIdHint,
                        L"参考 RaiDrive：勾选 HTTPS 自动走 https://，无需手打协议头，仅填域名或 IP。");
    } else {
        SetDlgItemTextW(hwnd, kIdLblHost, L"主机 / IP:");
        SetDlgItemTextW(hwnd, kIdLblPath, L"共享目录:");
        SetDlgItemTextW(hwnd, kIdPath, L"share");
        SetDlgItemTextW(hwnd, kIdHint,
                        L"SMB 局域网共享（自动连接 \\\\主机\\共享目录，原生满速浏览，支持拖拽与预览）。");
    }
}

LRESULT CALLBACK RemoteDlgProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = reinterpret_cast<DialogState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));

    switch (msg) {
        case WM_CREATE: {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            st = static_cast<DialogState*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));

            st->font = CreateFontW(-14, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                   DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                   CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS,
                                   L"Segoe UI Variable Text");
            st->br_bg = CreateSolidBrush(st->is_dark ? RGB(28, 30, 38) : RGB(246, 248, 252));
            st->br_edit = CreateSolidBrush(st->is_dark ? RGB(42, 45, 56) : RGB(255, 255, 255));
            const BOOL dark_attr = st->is_dark ? TRUE : FALSE;
            DwmSetWindowAttribute(hwnd, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &dark_attr, sizeof(dark_attr));
            const DWORD corner = 2 /*DWMWCP_ROUND*/;
            DwmSetWindowAttribute(hwnd, 33 /*DWMWA_WINDOW_CORNER_PREFERENCE*/, &corner, sizeof(corner));

            auto add = [&](const wchar_t* cls, const wchar_t* txt, DWORD style,
                           int x, int y, int w, int h, int id, DWORD ex = 0) {
                HWND c = CreateWindowExW(ex, cls, txt, WS_CHILD | WS_VISIBLE | style,
                                         x, y, w, h, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                                         cs->hInstance, nullptr);
                if (c && st->font) SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(st->font), TRUE);
                return c;
            };

            // Row 1: Protocol Tabs (RaiDrive-style clear separation: SFTP / WebDAV / SMB)
            add(L"STATIC", L"选择协议:", 0, 18, 18, 76, 22, 0);
            HWND rb_sftp = add(L"BUTTON", L"SFTP (SSH)", WS_TABSTOP | BS_AUTORADIOBUTTON | WS_GROUP,
                               102, 16, 108, 24, kIdProtoSftp);
            add(L"BUTTON", L"WebDAV", WS_TABSTOP | BS_AUTORADIOBUTTON, 218, 16, 92, 24, kIdProtoWebDav);
            add(L"BUTTON", L"SMB 局域网", WS_TABSTOP | BS_AUTORADIOBUTTON, 320, 16, 120, 24, kIdProtoSmb);
            SendMessageW(rb_sftp, BM_SETCHECK, BST_CHECKED, 0);

            // Row 2: Display Name
            add(L"STATIC", L"连接名称:", 0, 18, 52, 76, 22, 0);
            add(L"EDIT", L"", WS_TABSTOP | ES_AUTOHSCROLL, 102, 48, 344, 26, kIdName, WS_EX_CLIENTEDGE);

            // Row 3: Host / IP + Port (no need to type http:// or sftp://)
            add(L"STATIC", L"主机 / IP:", 0, 18, 88, 76, 22, kIdLblHost);
            add(L"EDIT", L"", WS_TABSTOP | ES_AUTOHSCROLL, 102, 84, 246, 26, kIdHost, WS_EX_CLIENTEDGE);
            add(L"STATIC", L"端口:", 0, 356, 88, 34, 22, kIdLblPort);
            add(L"EDIT", L"22", WS_TABSTOP | ES_NUMBER, 392, 84, 54, 26, kIdPort, WS_EX_CLIENTEDGE);

            // Row 4: Path / Share + HTTPS toggle (WebDAV)
            add(L"STATIC", L"起始目录:", 0, 18, 124, 76, 22, kIdLblPath);
            add(L"EDIT", L"/", WS_TABSTOP | ES_AUTOHSCROLL, 102, 120, 232, 26, kIdPath, WS_EX_CLIENTEDGE);
            HWND cb_https = add(L"BUTTON", L"启用 HTTPS", WS_TABSTOP | BS_AUTOCHECKBOX,
                                344, 122, 104, 22, kIdUseHttps);
            SendMessageW(cb_https, BM_SETCHECK, BST_CHECKED, 0);

            // Row 5: Username
            add(L"STATIC", L"用户名:", 0, 18, 160, 76, 22, 0);
            add(L"EDIT", L"", WS_TABSTOP | ES_AUTOHSCROLL, 102, 156, 344, 26, kIdUser, WS_EX_CLIENTEDGE);

            // Row 6: Password (encrypted in Windows Credential Manager)
            add(L"STATIC", L"密码:", 0, 18, 196, 76, 22, 0);
            add(L"EDIT", L"", WS_TABSTOP | ES_AUTOHSCROLL | ES_PASSWORD, 102, 192, 344, 26, kIdPass, WS_EX_CLIENTEDGE);

            // Row 7: Protocol-specific optional row (SSH Key for SFTP / Self-Signed for WebDAV)
            add(L"STATIC", L"SSH 私钥:", 0, 18, 232, 76, 22, kIdLblKey);
            add(L"EDIT", L"", WS_TABSTOP | ES_AUTOHSCROLL, 102, 228, 266, 26, kIdKey, WS_EX_CLIENTEDGE);
            add(L"BUTTON", L"浏览...", WS_TABSTOP, 374, 228, 72, 26, kIdKeyBrowse);
            add(L"BUTTON", L"信任自签证书 / 私有 CA（HTTPS）",
                WS_TABSTOP | BS_AUTOCHECKBOX, 102, 230, 340, 22, kIdAllowSelfSigned);

            // Row 8: Protocol hint (generous height so 2 lines never clip!)
            add(L"STATIC", L"", 0, 18, 266, 442, 44, kIdHint);

            // Row 9: Action buttons
            add(L"BUTTON", L"保存并连接", WS_TABSTOP | BS_DEFPUSHBUTTON, 254, 322, 106, 32, kIdOk);
            add(L"BUTTON", L"取消", WS_TABSTOP, 368, 322, 88, 32, kIdCancel);

            SyncProtocolLayout(hwnd, st);
            if (st->out && (st->is_edit || !st->out->endpoint.empty())) {
                const auto& p = *st->out;
                st->proto = p.protocol;
                CheckRadioButton(hwnd, kIdProtoSftp, kIdProtoSmb,
                                 p.protocol == remote::RemoteProtocol::Sftp ? kIdProtoSftp
                                 : (p.protocol == remote::RemoteProtocol::Smb ? kIdProtoSmb : kIdProtoWebDav));
                if (p.protocol == remote::RemoteProtocol::WebDav) {
                    const bool is_http = (_wcsnicmp(p.endpoint.c_str(), L"http://", 7) == 0) || p.allow_http;
                    CheckDlgButton(hwnd, kIdUseHttps, is_http ? BST_UNCHECKED : BST_CHECKED);
                    EnableWindow(GetDlgItem(hwnd, kIdAllowSelfSigned), !is_http);
                }
                SyncProtocolLayout(hwnd, st);
                SetDlgItemTextW(hwnd, kIdName, p.name.c_str());
                SetDlgItemTextW(hwnd, kIdHost, p.endpoint.c_str());
                if (p.port > 0) SetDlgItemTextW(hwnd, kIdPort, std::to_wstring(p.port).c_str());
                if (!p.remote_root.empty()) SetDlgItemTextW(hwnd, kIdPath, p.remote_root.c_str());
                SetDlgItemTextW(hwnd, kIdUser, p.username.c_str());
                SetDlgItemTextW(hwnd, kIdPass, p.password.c_str());
                SetDlgItemTextW(hwnd, kIdKey, p.key_path.c_str());
                CheckDlgButton(hwnd, kIdAllowSelfSigned, p.allow_self_signed ? BST_CHECKED : BST_UNCHECKED);
            }
            SetFocus(GetDlgItem(hwnd, (st->out && !st->out->endpoint.empty() && st->out->password.empty()) ? kIdPass : kIdHost));
            return 0;
        }
        case WM_COMMAND: {
            const int id = LOWORD(wp);
            if (id == kIdProtoSftp && st) {
                st->proto = remote::RemoteProtocol::Sftp;
                SyncProtocolLayout(hwnd, st);
                return 0;
            }
            if (id == kIdProtoWebDav && st) {
                st->proto = remote::RemoteProtocol::WebDav;
                SyncProtocolLayout(hwnd, st);
                return 0;
            }
            if (id == kIdProtoSmb && st) {
                st->proto = remote::RemoteProtocol::Smb;
                SyncProtocolLayout(hwnd, st);
                return 0;
            }
            if (id == kIdUseHttps && st && st->proto == remote::RemoteProtocol::WebDav) {
                const bool https = (IsDlgButtonChecked(hwnd, kIdUseHttps) == BST_CHECKED);
                EnableWindow(GetDlgItem(hwnd, kIdAllowSelfSigned), https);
                const std::wstring cur_port = GetItemText(hwnd, kIdPort);
                if (cur_port.empty() || cur_port == L"443" || cur_port == L"80") {
                    SetDlgItemTextW(hwnd, kIdPort, https ? L"443" : L"80");
                }
                std::wstring cur_host = GetItemText(hwnd, kIdHost);
                if (!https && cur_host.rfind(L"https://", 0) == 0) {
                    SetDlgItemTextW(hwnd, kIdHost, (L"http://" + cur_host.substr(8)).c_str());
                } else if (https && cur_host.rfind(L"http://", 0) == 0) {
                    SetDlgItemTextW(hwnd, kIdHost, (L"https://" + cur_host.substr(7)).c_str());
                }
                return 0;
            }
            if (id == kIdKeyBrowse) {
                wchar_t buf[MAX_PATH]{};
                OPENFILENAMEW ofn{sizeof(ofn)};
                ofn.hwndOwner = hwnd;
                ofn.lpstrFilter = L"SSH 私钥文件 (*.*)\0*.*\0";
                ofn.lpstrFile = buf;
                ofn.nMaxFile = MAX_PATH;
                ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
                if (GetOpenFileNameW(&ofn)) {
                    SetDlgItemTextW(hwnd, kIdKey, buf);
                }
                return 0;
            }
            if (id == kIdOk && st && st->out) {
                std::wstring host = GetItemText(hwnd, kIdHost);
                if (host.empty()) {
                    MessageBoxW(hwnd, L"请填写服务器域名或 IP 地址。", L"Blink", MB_OK | MB_ICONWARNING);
                    return 0;
                }
                const std::wstring port_s = GetItemText(hwnd, kIdPort);
                const uint16_t port = port_s.empty() ? 0 : static_cast<uint16_t>(_wtoi(port_s.c_str()));
                std::wstring path = GetItemText(hwnd, kIdPath);

                st->out->protocol = st->proto;
                st->out->username = GetItemText(hwnd, kIdUser);
                st->out->password = GetItemText(hwnd, kIdPass);
                st->out->key_path = GetItemText(hwnd, kIdKey);
                st->out->allow_self_signed = (IsDlgButtonChecked(hwnd, kIdAllowSelfSigned) == BST_CHECKED);

                if (st->proto == remote::RemoteProtocol::Sftp) {
                    host = StripSchemePrefix(host);
                    const size_t slash = host.find(L'/');
                    if (slash != std::wstring::npos) host = host.substr(0, slash);
                    st->out->endpoint = host;
                    st->out->port = (port == 0) ? 22 : port;
                    st->out->remote_root = path.empty() ? L"/" : path;
                    st->out->allow_http = false;
                } else if (st->proto == remote::RemoteProtocol::WebDav) {
                    const bool https = (IsDlgButtonChecked(hwnd, kIdUseHttps) == BST_CHECKED);
                    st->out->allow_http = !https;
                    // Allow either bare host/IP (RaiDrive style) OR full pasted URL, always honoring HTTPS checkbox!
                    if (host.rfind(L"http://", 0) == 0 || host.rfind(L"https://", 0) == 0) {
                        std::wstring rest = (host.rfind(L"https://", 0) == 0) ? host.substr(8) : host.substr(7);
                        st->out->endpoint = (https ? L"https://" : L"http://") + rest;
                    } else {
                        std::wstring clean_host = StripSchemePrefix(host);
                        while (!clean_host.empty() && clean_host.back() == L'/') clean_host.pop_back();
                        std::wstring url = (https ? L"https://" : L"http://") + clean_host;
                        const bool non_default_port =
                            (port > 0) && !((https && port == 443) || (!https && port == 80));
                        if (non_default_port && clean_host.find(L':') == std::wstring::npos) {
                            url += L":" + std::to_wstring(port);
                        }
                        if (!path.empty() && path != L"/") {
                            if (path.front() != L'/') url.push_back(L'/');
                            url += path;
                        }
                        st->out->endpoint = url;
                    }
                    st->out->port = port;
                    st->out->remote_root = L"/";
                } else {
                    // SMB: bare host + share name
                    host = StripSchemePrefix(host);
                    st->out->endpoint = host;
                    st->out->port = 445;
                    st->out->remote_root = path;
                    st->out->allow_http = false;
                }

                st->out->name = GetItemText(hwnd, kIdName);
                if (st->out->name.empty()) {
                    const wchar_t* tag = (st->proto == remote::RemoteProtocol::Sftp) ? L"SFTP · "
                                       : (st->proto == remote::RemoteProtocol::Smb)  ? L"SMB · "
                                                                                     : L"WebDAV · ";
                    st->out->name = std::wstring(tag) + host;
                }

                st->accepted = true;
                st->done = true;
                DestroyWindow(hwnd);
                return 0;
            }
            if (id == kIdCancel && st) {
                st->done = true;
                DestroyWindow(hwnd);
                return 0;
            }
            return 0;
        }
        case WM_ERASEBKGND:
            if (st && st->br_bg) {
                RECT rc{};
                GetClientRect(hwnd, &rc);
                FillRect(reinterpret_cast<HDC>(wp), &rc, st->br_bg);
                return 1;
            }
            break;
        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLORBTN:
            if (st && st->br_bg) {
                HDC hdc = reinterpret_cast<HDC>(wp);
                SetTextColor(hdc, st->is_dark ? RGB(234, 238, 246) : RGB(24, 28, 36));
                SetBkColor(hdc, st->is_dark ? RGB(28, 30, 38) : RGB(246, 248, 252));
                return reinterpret_cast<LRESULT>(st->br_bg);
            }
            break;
        case WM_CTLCOLOREDIT:
            if (st && st->br_edit) {
                HDC hdc = reinterpret_cast<HDC>(wp);
                SetTextColor(hdc, st->is_dark ? RGB(242, 245, 252) : RGB(20, 24, 32));
                SetBkColor(hdc, st->is_dark ? RGB(42, 45, 56) : RGB(255, 255, 255));
                return reinterpret_cast<LRESULT>(st->br_edit);
            }
            break;
        case WM_CLOSE:
            if (st) st->done = true;
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            if (st) {
                if (st->font) { DeleteObject(st->font); st->font = nullptr; }
                if (st->br_bg) { DeleteObject(st->br_bg); st->br_bg = nullptr; }
                if (st->br_edit) { DeleteObject(st->br_edit); st->br_edit = nullptr; }
            }
            return 0;
        default:
            return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

} // namespace

bool ShowAddRemoteConnectionDialog(HWND owner, remote::RemoteProfile& out_profile,
                                   bool is_edit, bool is_dark) {
    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = RemoteDlgProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
    wc.lpszClassName = L"BlinkV2AddRemoteDialog";
    RegisterClassExW(&wc);

    DialogState st;
    st.out = &out_profile;
    st.is_edit = is_edit;
    st.is_dark = is_dark;

    RECT pr{};
    GetWindowRect(owner, &pr);
    const int w = 492;
    const int h = 414;
    const int x = pr.left + ((pr.right - pr.left) - w) / 2;
    const int y = pr.top + ((pr.bottom - pr.top) - h) / 2;

    EnableWindow(owner, FALSE);
    HWND dlg = CreateWindowExW(
        WS_EX_DLGMODALFRAME,
        wc.lpszClassName,
        is_edit ? L"编辑远端存储连接 (SFTP / WebDAV / SMB)" : L"添加远端存储 (SFTP / WebDAV / SMB)",
        WS_CAPTION | WS_SYSMENU | WS_VISIBLE,
        x, y, w, h,
        owner, nullptr, wc.hInstance, &st);

    MSG msg{};
    while (!st.done && IsWindow(dlg) && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (!IsDialogMessageW(dlg, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    EnableWindow(owner, TRUE);
    SetForegroundWindow(owner);
    return st.accepted;
}

} // namespace blink::app

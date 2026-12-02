#include "RemoteDialog.h"

#include <commdlg.h>
#include <string>

namespace blink::app {

namespace {

constexpr int kIdName = 1001;
constexpr int kIdProtoWebDav = 1002;
constexpr int kIdProtoSftp = 1003;
constexpr int kIdEndpoint = 1004;
constexpr int kIdPort = 1005;
constexpr int kIdUser = 1006;
constexpr int kIdPass = 1007;
constexpr int kIdKey = 1008;
constexpr int kIdKeyBrowse = 1009;
constexpr int kIdAllowHttp = 1010;
constexpr int kIdAllowSelfSigned = 1011;
constexpr int kIdOk = IDOK;
constexpr int kIdCancel = IDCANCEL;

struct DialogState {
    remote::RemoteProfile* out = nullptr;
    bool accepted = false;
    bool done = false;
    HFONT font = nullptr;
};

std::wstring GetItemText(HWND hwnd, int id) {
    wchar_t buf[1024]{};
    GetDlgItemTextW(hwnd, id, buf, static_cast<int>(std::size(buf)));
    return buf;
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

            auto add = [&](const wchar_t* cls, const wchar_t* txt, DWORD style,
                           int x, int y, int w, int h, int id, DWORD ex = 0) {
                HWND c = CreateWindowExW(ex, cls, txt, WS_CHILD | WS_VISIBLE | style,
                                         x, y, w, h, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                                         cs->hInstance, nullptr);
                if (c && st->font) SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(st->font), TRUE);
                return c;
            };

            add(L"STATIC", L"连接名称:", 0, 18, 18, 86, 22, 0);
            add(L"EDIT", L"我的 NAS / 服务器", WS_TABSTOP | ES_AUTOHSCROLL, 110, 14, 330, 26, kIdName, WS_EX_CLIENTEDGE);

            add(L"STATIC", L"协议类型:", 0, 18, 52, 86, 22, 0);
            HWND rb_dav = add(L"BUTTON", L"WebDAV (HTTP/HTTPS)", WS_TABSTOP | BS_AUTORADIOBUTTON | WS_GROUP,
                              110, 50, 180, 22, kIdProtoWebDav);
            add(L"BUTTON", L"SFTP (SSH)", WS_TABSTOP | BS_AUTORADIOBUTTON, 300, 50, 120, 22, kIdProtoSftp);
            SendMessageW(rb_dav, BM_SETCHECK, BST_CHECKED, 0);

            add(L"STATIC", L"地址 / 主机:", 0, 18, 86, 86, 22, 0);
            add(L"EDIT", L"http://192.168.1.10:5244/dav", WS_TABSTOP | ES_AUTOHSCROLL, 110, 82, 240, 26, kIdEndpoint, WS_EX_CLIENTEDGE);
            add(L"STATIC", L"端口:", 0, 358, 86, 36, 22, 0);
            add(L"EDIT", L"", WS_TABSTOP | ES_NUMBER, 396, 82, 44, 26, kIdPort, WS_EX_CLIENTEDGE);

            add(L"STATIC", L"用户名:", 0, 18, 120, 86, 22, 0);
            add(L"EDIT", L"", WS_TABSTOP | ES_AUTOHSCROLL, 110, 116, 330, 26, kIdUser, WS_EX_CLIENTEDGE);

            add(L"STATIC", L"密码:", 0, 18, 154, 86, 22, 0);
            add(L"EDIT", L"", WS_TABSTOP | ES_AUTOHSCROLL | ES_PASSWORD, 110, 150, 330, 26, kIdPass, WS_EX_CLIENTEDGE);

            add(L"STATIC", L"SSH 私钥:", 0, 18, 188, 86, 22, 0);
            add(L"EDIT", L"", WS_TABSTOP | ES_AUTOHSCROLL, 110, 184, 250, 26, kIdKey, WS_EX_CLIENTEDGE);
            add(L"BUTTON", L"浏览...", WS_TABSTOP, 368, 184, 72, 26, kIdKeyBrowse);

            HWND cb_http = add(L"BUTTON", L"允许局域网 HTTP 登录（家用 NAS / Alist）",
                               WS_TABSTOP | BS_AUTOCHECKBOX, 110, 222, 330, 22, kIdAllowHttp);
            SendMessageW(cb_http, BM_SETCHECK, BST_CHECKED, 0);
            add(L"BUTTON", L"信任自签证书 / 私有 CA（HTTPS）",
                WS_TABSTOP | BS_AUTOCHECKBOX, 110, 248, 330, 22, kIdAllowSelfSigned);

            add(L"BUTTON", L"保存并连接", WS_TABSTOP | BS_DEFPUSHBUTTON, 240, 288, 102, 30, kIdOk);
            add(L"BUTTON", L"取消", WS_TABSTOP, 352, 288, 88, 30, kIdCancel);
            return 0;
        }
        case WM_COMMAND: {
            const int id = LOWORD(wp);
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
                const std::wstring ep = GetItemText(hwnd, kIdEndpoint);
                if (ep.empty()) {
                    MessageBoxW(hwnd, L"请填写 WebDAV 地址或 SFTP 主机名。", L"Blink", MB_OK | MB_ICONWARNING);
                    return 0;
                }
                st->out->name = GetItemText(hwnd, kIdName);
                if (st->out->name.empty()) st->out->name = ep;
                st->out->protocol = (IsDlgButtonChecked(hwnd, kIdProtoSftp) == BST_CHECKED)
                    ? remote::RemoteProtocol::Sftp : remote::RemoteProtocol::WebDav;
                st->out->endpoint = ep;
                const std::wstring port_s = GetItemText(hwnd, kIdPort);
                st->out->port = port_s.empty() ? 0 : static_cast<uint16_t>(_wtoi(port_s.c_str()));
                st->out->username = GetItemText(hwnd, kIdUser);
                st->out->password = GetItemText(hwnd, kIdPass);
                st->out->key_path = GetItemText(hwnd, kIdKey);
                st->out->allow_http = (IsDlgButtonChecked(hwnd, kIdAllowHttp) == BST_CHECKED);
                st->out->allow_self_signed = (IsDlgButtonChecked(hwnd, kIdAllowSelfSigned) == BST_CHECKED);
                st->out->remote_root = (st->out->protocol == remote::RemoteProtocol::Sftp) ? L"." : L"/";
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
        case WM_CLOSE:
            if (st) st->done = true;
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            if (st && st->font) {
                DeleteObject(st->font);
                st->font = nullptr;
            }
            return 0;
        default:
            return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

} // namespace

bool ShowAddRemoteConnectionDialog(HWND owner, remote::RemoteProfile& out_profile) {
    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = RemoteDlgProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
    wc.lpszClassName = L"BlinkV2AddRemoteDialog";
    RegisterClassExW(&wc);

    DialogState st;
    st.out = &out_profile;

    RECT pr{};
    GetWindowRect(owner, &pr);
    const int w = 472;
    const int h = 368;
    const int x = pr.left + ((pr.right - pr.left) - w) / 2;
    const int y = pr.top + ((pr.bottom - pr.top) - h) / 2;

    EnableWindow(owner, FALSE);
    HWND dlg = CreateWindowExW(
        WS_EX_DLGMODALFRAME,
        wc.lpszClassName,
        L"添加远端存储连接 (WebDAV / SFTP)",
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

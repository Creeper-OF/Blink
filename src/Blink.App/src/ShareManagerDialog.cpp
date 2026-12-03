#include "ShareManagerDialog.h"

#include <dwmapi.h>
#include <shlobj.h>

#include <algorithm>
#include <ctime>
#include <string>

namespace blink::app {

namespace {

constexpr int kIdEnable = 2001;
constexpr int kIdWebDav = 2002;
constexpr int kIdPort = 2003;
constexpr int kIdDomain = 2004;
constexpr int kIdRequireAuth = 2005;
constexpr int kIdUser = 2006;
constexpr int kIdPass = 2007;
constexpr int kIdShareList = 2010;
constexpr int kIdAddFolder = 2011;
constexpr int kIdToggleRo = 2012;
constexpr int kIdRemoveShare = 2013;
constexpr int kIdCopyLan = 2014;
constexpr int kIdCopyPub = 2015;
constexpr int kIdTempList = 2020;
constexpr int kIdCopyTempLan = 2021;
constexpr int kIdCopyTempPub = 2022;
constexpr int kIdRevokeTemp = 2023;
constexpr int kIdStatus = 2030;

struct ShareDlgState {
    remote::ShareConfig work;
    remote::ShareConfig* out = nullptr;
    bool is_dark = true;
    bool accepted = false;
    bool done = false;
    HFONT font = nullptr;
    HBRUSH br_bg = nullptr;
    HBRUSH br_edit = nullptr;
};

void CopyTextToClipboard(HWND owner, const std::wstring& text) {
    if (text.empty()) return;
    if (OpenClipboard(owner)) {
        EmptyClipboard();
        const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
        if (HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, bytes)) {
            if (void* p = GlobalLock(h)) {
                std::memcpy(p, text.c_str(), bytes);
                GlobalUnlock(h);
                if (!SetClipboardData(CF_UNICODETEXT, h)) GlobalFree(h);
            } else {
                GlobalFree(h);
            }
        }
        CloseClipboard();
    }
}

std::wstring GetCtrlText(HWND hwnd, int id) {
    wchar_t buf[1024]{};
    GetDlgItemTextW(hwnd, id, buf, static_cast<int>(std::size(buf)));
    return buf;
}

void PullFormIntoConfig(HWND hwnd, remote::ShareConfig& cfg) {
    cfg.enabled = (IsDlgButtonChecked(hwnd, kIdEnable) == BST_CHECKED);
    cfg.enable_webdav = (IsDlgButtonChecked(hwnd, kIdWebDav) == BST_CHECKED);
    const int p = _wtoi(GetCtrlText(hwnd, kIdPort).c_str());
    if (p >= 1024 && p <= 65535) cfg.port = static_cast<uint16_t>(p);
    cfg.public_domain = GetCtrlText(hwnd, kIdDomain);
    cfg.require_auth = (IsDlgButtonChecked(hwnd, kIdRequireAuth) == BST_CHECKED);
    const std::wstring u = GetCtrlText(hwnd, kIdUser);
    cfg.username = u.empty() ? L"blink" : u;
    cfg.password = GetCtrlText(hwnd, kIdPass);
}

void RefreshLists(HWND hwnd, ShareDlgState* st) {
    HWND lb = GetDlgItem(hwnd, kIdShareList);
    if (lb) {
        SendMessageW(lb, LB_RESETCONTENT, 0, 0);
        for (const auto& s : st->work.shares) {
            std::wstring row = L"[" + std::wstring(s.read_only ? L"只读" : L"读写") + L"]  " +
                               s.alias + L"   →   " + s.local_path;
            SendMessageW(lb, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(row.c_str()));
        }
    }
    HWND tb = GetDlgItem(hwnd, kIdTempList);
    if (tb) {
        SendMessageW(tb, LB_RESETCONTENT, 0, 0);
        for (const auto& t : st->work.temp_links) {
            std::wstring row = t.file_name + L"   (/t/" + t.token.substr(0, 8) + L"…)";
            SendMessageW(tb, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(row.c_str()));
        }
    }
    const bool auth_on = (IsDlgButtonChecked(hwnd, kIdRequireAuth) == BST_CHECKED);
    EnableWindow(GetDlgItem(hwnd, kIdUser), auth_on);
    EnableWindow(GetDlgItem(hwnd, kIdPass), auth_on);
    const std::wstring lan_ip = remote::PickPrimaryLanIp();
    const std::wstring info = L"本机局域网 IP：" + lan_ip + L"  ·  WebDAV（资源管理器可直连）：http://" +
                              lan_ip + L":" + std::to_wstring(st->work.port) + L"/dav/";
    SetDlgItemTextW(hwnd, kIdStatus, info.c_str());
}

void AddFolderViaPicker(HWND hwnd, ShareDlgState* st) {
    IFileDialog* fd = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&fd)))) {
        DWORD opts = 0;
        fd->GetOptions(&opts);
        fd->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
        fd->SetTitle(L"选择要共享的文件夹或磁盘");
        if (SUCCEEDED(fd->Show(hwnd))) {
            IShellItem* item = nullptr;
            if (SUCCEEDED(fd->GetResult(&item)) && item) {
                PWSTR path = nullptr;
                if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path) {
                    remote::ShareItem si;
                    si.local_path = path;
                    si.alias = remote::SanitizeShareAlias(path);
                    si.read_only = true;
                    si.enabled = true;
                    // Deduplicate alias
                    int suffix = 2;
                    std::wstring base = si.alias;
                    auto exists = [&](const std::wstring& a) {
                        for (const auto& x : st->work.shares) {
                            if (_wcsicmp(x.alias.c_str(), a.c_str()) == 0) return true;
                        }
                        return false;
                    };
                    while (exists(si.alias)) si.alias = base + L"_" + std::to_wstring(suffix++);
                    st->work.shares.push_back(std::move(si));
                    CoTaskMemFree(path);
                    RefreshLists(hwnd, st);
                }
                item->Release();
            }
        }
        fd->Release();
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
        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLORBTN:
        case WM_CTLCOLORDLG:
            if (st && st->is_dark) {
                HDC hdc = reinterpret_cast<HDC>(wp);
                SetTextColor(hdc, RGB(236, 240, 248));
                SetBkColor(hdc, RGB(26, 29, 36));
                return reinterpret_cast<LRESULT>(st->br_bg);
            }
            break;
        case WM_CTLCOLOREDIT:
        case WM_CTLCOLORLISTBOX:
            if (st && st->is_dark) {
                HDC hdc = reinterpret_cast<HDC>(wp);
                SetTextColor(hdc, RGB(242, 245, 250));
                SetBkColor(hdc, RGB(38, 42, 52));
                return reinterpret_cast<LRESULT>(st->br_edit);
            }
            break;
        case WM_COMMAND: {
            const int id = LOWORD(wp);
            if (!st) break;
            if (id == kIdRequireAuth) {
                RefreshLists(hwnd, st);
            } else if (id == kIdAddFolder) {
                AddFolderViaPicker(hwnd, st);
            } else if (id == kIdToggleRo) {
                const int sel = static_cast<int>(SendDlgItemMessageW(hwnd, kIdShareList, LB_GETCURSEL, 0, 0));
                if (sel >= 0 && sel < static_cast<int>(st->work.shares.size())) {
                    st->work.shares[static_cast<size_t>(sel)].read_only = !st->work.shares[static_cast<size_t>(sel)].read_only;
                    RefreshLists(hwnd, st);
                    SendDlgItemMessageW(hwnd, kIdShareList, LB_SETCURSEL, sel, 0);
                }
            } else if (id == kIdRemoveShare) {
                const int sel = static_cast<int>(SendDlgItemMessageW(hwnd, kIdShareList, LB_GETCURSEL, 0, 0));
                if (sel >= 0 && sel < static_cast<int>(st->work.shares.size())) {
                    st->work.shares.erase(st->work.shares.begin() + sel);
                    RefreshLists(hwnd, st);
                }
            } else if (id == kIdCopyLan || id == kIdCopyPub) {
                PullFormIntoConfig(hwnd, st->work);
                const int sel = static_cast<int>(SendDlgItemMessageW(hwnd, kIdShareList, LB_GETCURSEL, 0, 0));
                const std::wstring sub = (sel >= 0 && sel < static_cast<int>(st->work.shares.size()))
                    ? st->work.shares[static_cast<size_t>(sel)].alias
                    : L"";
                const std::wstring url = (id == kIdCopyLan)
                    ? remote::BuildShareLanUrl(st->work, sub, st->work.enable_webdav)
                    : remote::BuildSharePublicUrl(st->work, sub, st->work.enable_webdav);
                if (url.empty()) {
                    MessageBoxW(hwnd, L"请先填写「公网/穿透域名」后再复制公网链接。", L"Blink 共享中心", MB_OK | MB_ICONINFORMATION);
                } else {
                    CopyTextToClipboard(hwnd, url);
                    SetDlgItemTextW(hwnd, kIdStatus, (L"已复制链接：" + url).c_str());
                }
            } else if (id == kIdCopyTempLan || id == kIdCopyTempPub) {
                PullFormIntoConfig(hwnd, st->work);
                const int sel = static_cast<int>(SendDlgItemMessageW(hwnd, kIdTempList, LB_GETCURSEL, 0, 0));
                if (sel >= 0 && sel < static_cast<int>(st->work.temp_links.size())) {
                    const auto& tl = st->work.temp_links[static_cast<size_t>(sel)];
                    const std::wstring url = (id == kIdCopyTempLan)
                        ? remote::BuildTempLinkLanUrl(st->work, tl)
                        : remote::BuildTempLinkPublicUrl(st->work, tl);
                    if (url.empty()) {
                        MessageBoxW(hwnd, L"请先填写「公网/穿透域名」。", L"Blink 共享中心", MB_OK | MB_ICONINFORMATION);
                    } else {
                        CopyTextToClipboard(hwnd, url);
                        SetDlgItemTextW(hwnd, kIdStatus, (L"已复制临时直链：" + url).c_str());
                    }
                }
            } else if (id == kIdRevokeTemp) {
                const int sel = static_cast<int>(SendDlgItemMessageW(hwnd, kIdTempList, LB_GETCURSEL, 0, 0));
                if (sel >= 0 && sel < static_cast<int>(st->work.temp_links.size())) {
                    st->work.temp_links.erase(st->work.temp_links.begin() + sel);
                    RefreshLists(hwnd, st);
                }
            } else if (id == IDOK) {
                PullFormIntoConfig(hwnd, st->work);
                if (st->work.enabled && st->work.require_auth && st->work.password.empty()) {
                    MessageBoxW(hwnd, L"已开启独立账号密码验证，请设置共享密码（或手动取消勾选以允许无密码共享）。",
                                L"Blink 共享中心", MB_OK | MB_ICONWARNING);
                    return 0;
                }
                if (st->out) *st->out = st->work;
                st->accepted = true;
                st->done = true;
                DestroyWindow(hwnd);
            } else if (id == IDCANCEL) {
                st->done = true;
                DestroyWindow(hwnd);
            }
            return 0;
        }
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

bool ShowShareManagerDialog(HWND owner, remote::ShareConfig& cfg, bool is_dark, const std::wstring& initial_add_path) {
    static bool reg = false;
    if (!reg) {
        WNDCLASSEXW wc{sizeof(wc)};
        wc.lpfnWndProc = ShareDlgProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
        wc.lpszClassName = L"BlinkShareManagerDlg";
        RegisterClassExW(&wc);
        reg = true;
    }

    ShareDlgState st;
    st.work = cfg;
    st.out = &cfg;
    st.is_dark = is_dark;
    if (!initial_add_path.empty()) {
        bool dup = false;
        for (const auto& s : st.work.shares) {
            if (_wcsicmp(s.local_path.c_str(), initial_add_path.c_str()) == 0) { dup = true; break; }
        }
        if (!dup) {
            remote::ShareItem si;
            si.local_path = initial_add_path;
            si.alias = remote::SanitizeShareAlias(initial_add_path);
            si.read_only = true;
            si.enabled = true;
            st.work.shares.push_back(std::move(si));
        }
    }

    const int W = 620, H = 560;
    RECT rc{};
    if (owner) GetWindowRect(owner, &rc);
    const int x = owner ? (rc.left + (rc.right - rc.left - W) / 2) : CW_USEDEFAULT;
    const int y = owner ? (rc.top + (rc.bottom - rc.top - H) / 2) : CW_USEDEFAULT;

    HWND dlg = CreateWindowExW(WS_EX_DLGMODALFRAME, L"BlinkShareManagerDlg", L"Blink 共享管理中心（NAS 局域网 / 内网穿透）",
                               WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU, x, y, W, H, owner, nullptr,
                               GetModuleHandleW(nullptr), &st);
    if (!dlg) return false;
    BOOL dark_attr = is_dark ? TRUE : FALSE;
    DwmSetWindowAttribute(dlg, 20, &dark_attr, sizeof(dark_attr));
    st.font = CreateFontW(-14, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                          OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS,
                          L"Segoe UI Variable Text");
    if (is_dark) {
        st.br_bg = CreateSolidBrush(RGB(26, 29, 36));
        st.br_edit = CreateSolidBrush(RGB(38, 42, 52));
    }

    auto mk = [&](const wchar_t* cls, const wchar_t* txt, DWORD style, int cx, int cy, int cw, int ch, int id, DWORD ex = 0) {
        HWND c = CreateWindowExW(ex, cls, txt, WS_CHILD | WS_VISIBLE | style, cx, cy, cw, ch, dlg,
                                 reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), GetModuleHandleW(nullptr), nullptr);
        if (c && st.font) SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(st.font), TRUE);
        return c;
    };

    mk(L"BUTTON", L"开启 Blink 文件共享服务（仅开启后可被同局域网设备搜到）", BS_AUTOCHECKBOX, 18, 14, 560, 22, kIdEnable);
    CheckDlgButton(dlg, kIdEnable, st.work.enabled ? BST_CHECKED : BST_UNCHECKED);
    mk(L"BUTTON", L"启用完整文件共享（WebDAV + 浏览器；取消勾选则仅浏览器下载）", BS_AUTOCHECKBOX, 18, 40, 560, 22, kIdWebDav);
    CheckDlgButton(dlg, kIdWebDav, st.work.enable_webdav ? BST_CHECKED : BST_UNCHECKED);

    mk(L"STATIC", L"自定义端口：", 0, 18, 72, 92, 22, 0);
    mk(L"EDIT", std::to_wstring(st.work.port).c_str(), ES_NUMBER | WS_TABSTOP, 112, 69, 80, 24, kIdPort, WS_EX_CLIENTEDGE);
    mk(L"STATIC", L"公网/穿透域名：", 0, 206, 72, 108, 22, 0);
    mk(L"EDIT", st.work.public_domain.c_str(), ES_AUTOHSCROLL | WS_TABSTOP, 316, 69, 276, 24, kIdDomain, WS_EX_CLIENTEDGE);

    mk(L"BUTTON", L"启用 Blink 独立账号密码验证（与 Windows 账号独立；取消勾选允许无密码共享）", BS_AUTOCHECKBOX, 18, 104, 574, 22, kIdRequireAuth);
    CheckDlgButton(dlg, kIdRequireAuth, st.work.require_auth ? BST_CHECKED : BST_UNCHECKED);
    mk(L"STATIC", L"独立用户名：", 0, 18, 134, 92, 22, 0);
    mk(L"EDIT", st.work.username.c_str(), ES_AUTOHSCROLL | WS_TABSTOP, 112, 131, 160, 24, kIdUser, WS_EX_CLIENTEDGE);
    mk(L"STATIC", L"独立密码：", 0, 290, 134, 78, 22, 0);
    mk(L"EDIT", st.work.password.c_str(), ES_PASSWORD | ES_AUTOHSCROLL | WS_TABSTOP, 370, 131, 222, 24, kIdPass, WS_EX_CLIENTEDGE);

    mk(L"STATIC", L"已共享文件夹 / 磁盘（集中管理，支持 Windows 资源管理器原生 WebDAV 直连）：", 0, 18, 166, 574, 20, 0);
    mk(L"LISTBOX", L"", LBS_NOTIFY | WS_VSCROLL | WS_BORDER | WS_TABSTOP, 18, 188, 574, 112, kIdShareList);
    mk(L"BUTTON", L"添加文件夹…", BS_PUSHBUTTON, 18, 306, 98, 26, kIdAddFolder);
    mk(L"BUTTON", L"切换只读/读写", BS_PUSHBUTTON, 122, 306, 106, 26, kIdToggleRo);
    mk(L"BUTTON", L"移除共享", BS_PUSHBUTTON, 234, 306, 82, 26, kIdRemoveShare);
    mk(L"BUTTON", L"复制局域网链接", BS_PUSHBUTTON, 326, 306, 128, 26, kIdCopyLan);
    mk(L"BUTTON", L"复制公网链接", BS_PUSHBUTTON, 460, 306, 132, 26, kIdCopyPub);

    mk(L"STATIC", L"单文件临时浏览器直链（不污染共享目录，随时一键撤销）：", 0, 18, 344, 574, 20, 0);
    mk(L"LISTBOX", L"", LBS_NOTIFY | WS_VSCROLL | WS_BORDER | WS_TABSTOP, 18, 366, 574, 78, kIdTempList);
    mk(L"BUTTON", L"复制局域网直链", BS_PUSHBUTTON, 18, 450, 124, 26, kIdCopyTempLan);
    mk(L"BUTTON", L"复制公网直链", BS_PUSHBUTTON, 148, 450, 118, 26, kIdCopyTempPub);
    mk(L"BUTTON", L"撤销此直链", BS_PUSHBUTTON, 272, 450, 102, 26, kIdRevokeTemp);

    mk(L"STATIC", L"", 0, 18, 484, 574, 20, kIdStatus);
    mk(L"BUTTON", L"保存并应用", BS_DEFPUSHBUTTON, 404, 506, 100, 28, IDOK);
    mk(L"BUTTON", L"取消", BS_PUSHBUTTON, 512, 506, 80, 28, IDCANCEL);

    RefreshLists(dlg, &st);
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
    if (st.font) DeleteObject(st.font);
    if (st.br_bg) DeleteObject(st.br_bg);
    if (st.br_edit) DeleteObject(st.br_edit);
    return st.accepted;
}

} // namespace blink::app

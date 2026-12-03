#include "PropertiesDialog.h"
#include "Blink/Core/FileBrowser.h"

#include <dwmapi.h>
#include <shellapi.h>

#include <atomic>
#include <cstdio>
#include <ctime>
#include <string>
#include <thread>
#include <vector>

namespace blink::app {

namespace {

constexpr UINT kMsgSizeReady = WM_APP + 61;
constexpr int kIdSizeVal = 3001;
constexpr int kIdAttrRo = 3002;
constexpr int kIdAttrHidden = 3003;
constexpr int kIdShareToggle = 3010;
constexpr int kIdShareAlias = 3011;
constexpr int kIdShareRo = 3012;
constexpr int kIdCopyLan = 3013;
constexpr int kIdCopyPub = 3014;
constexpr int kIdOpenMgr = 3015;
constexpr int kIdGenTemp = 3016;
constexpr int kIdRevokeTemp = 3017;
constexpr int kIdShareHint = 3018;
constexpr int kIdSysProps = 3020;

struct PropsDlgState {
    std::wstring path;
    bool is_dir = false;
    bool is_drive = false;
    bool is_dark = true;
    DWORD orig_attr = 0;
    remote::ShareConfig* share_cfg = nullptr;
    bool share_dirty = false;
    bool done = false;
    std::function<void()> on_sys_props;
    std::function<void()> on_open_mgr;
    std::atomic<bool> cancel_scan{false};
    std::wstring size_text;
    std::thread scan_thread;
    HFONT font = nullptr;
    HFONT font_bold = nullptr;
    HBRUSH br_bg = nullptr;
    HBRUSH br_edit = nullptr;
};

void CopyClip(HWND owner, const std::wstring& text) {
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

std::wstring FormatFullFileTime(const FILETIME& ft) {
    FILETIME lft{};
    SYSTEMTIME st{};
    if (!FileTimeToLocalFileTime(&ft, &lft) || !FileTimeToSystemTime(&lft, &st)) return L"—";
    wchar_t buf[64]{};
    swprintf_s(buf, L"%04u-%02u-%02u %02u:%02u:%02u",
               st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    return buf;
}

int FindShareIndex(const remote::ShareConfig& cfg, const std::wstring& path) {
    for (int i = 0; i < static_cast<int>(cfg.shares.size()); ++i) {
        if (_wcsicmp(cfg.shares[static_cast<size_t>(i)].local_path.c_str(), path.c_str()) == 0) return i;
    }
    return -1;
}

int FindTempLinkIndex(const remote::ShareConfig& cfg, const std::wstring& path) {
    for (int i = 0; i < static_cast<int>(cfg.temp_links.size()); ++i) {
        if (_wcsicmp(cfg.temp_links[static_cast<size_t>(i)].local_path.c_str(), path.c_str()) == 0) return i;
    }
    return -1;
}

void UpdateShareSectionUi(HWND hwnd, PropsDlgState* st) {
    if (!st || !st->share_cfg) return;
    if (st->is_dir || st->is_drive) {
        const int idx = FindShareIndex(*st->share_cfg, st->path);
        const bool shared = (idx >= 0 && st->share_cfg->shares[static_cast<size_t>(idx)].enabled);
        CheckDlgButton(hwnd, kIdShareToggle, shared ? BST_CHECKED : BST_UNCHECKED);
        if (idx >= 0) {
            SetDlgItemTextW(hwnd, kIdShareAlias, st->share_cfg->shares[static_cast<size_t>(idx)].alias.c_str());
            CheckDlgButton(hwnd, kIdShareRo, st->share_cfg->shares[static_cast<size_t>(idx)].read_only ? BST_CHECKED : BST_UNCHECKED);
        } else {
            SetDlgItemTextW(hwnd, kIdShareAlias, remote::SanitizeShareAlias(st->path).c_str());
            CheckDlgButton(hwnd, kIdShareRo, BST_CHECKED);
        }
        EnableWindow(GetDlgItem(hwnd, kIdShareAlias), shared);
        EnableWindow(GetDlgItem(hwnd, kIdShareRo), shared);
        EnableWindow(GetDlgItem(hwnd, kIdCopyLan), shared);
        EnableWindow(GetDlgItem(hwnd, kIdCopyPub), shared);
        const std::wstring hint = shared
            ? (st->share_cfg->enabled
                ? (L"已共享（服务运行中）· 局域网地址：" + remote::BuildShareLanUrl(*st->share_cfg, st->share_cfg->shares[static_cast<size_t>(idx)].alias, st->share_cfg->enable_webdav))
                : L"已加入共享列表（点击确定将自动启动 Blink 共享服务）")
            : L"勾选上方即可将此文件夹/磁盘加入 Blink 集中共享中心";
        SetDlgItemTextW(hwnd, kIdShareHint, hint.c_str());
    } else {
        const int idx = FindTempLinkIndex(*st->share_cfg, st->path);
        const bool has = (idx >= 0);
        EnableWindow(GetDlgItem(hwnd, kIdCopyLan), has);
        EnableWindow(GetDlgItem(hwnd, kIdCopyPub), has);
        EnableWindow(GetDlgItem(hwnd, kIdRevokeTemp), has);
        const std::wstring hint = has
            ? (L"临时直链已生成：" + remote::BuildTempLinkLanUrl(*st->share_cfg, st->share_cfg->temp_links[static_cast<size_t>(idx)]))
            : L"可为单个文件生成临时浏览器下载直链，不污染共享目录列表";
        SetDlgItemTextW(hwnd, kIdShareHint, hint.c_str());
    }
}

void CommitFolderShareControls(HWND hwnd, PropsDlgState* st) {
    if (!st || !st->share_cfg || (!st->is_dir && !st->is_drive)) return;
    const bool want = (IsDlgButtonChecked(hwnd, kIdShareToggle) == BST_CHECKED);
    const bool ro = (IsDlgButtonChecked(hwnd, kIdShareRo) == BST_CHECKED);
    wchar_t abuf[256]{};
    GetDlgItemTextW(hwnd, kIdShareAlias, abuf, 256);
    std::wstring alias = remote::SanitizeShareAlias(abuf[0] ? std::wstring(abuf) : st->path);

    const int idx = FindShareIndex(*st->share_cfg, st->path);
    if (want) {
        if (idx >= 0) {
            st->share_cfg->shares[static_cast<size_t>(idx)].alias = alias;
            st->share_cfg->shares[static_cast<size_t>(idx)].read_only = ro;
            st->share_cfg->shares[static_cast<size_t>(idx)].enabled = true;
        } else {
            st->share_cfg->shares.push_back({alias, st->path, ro, true});
        }
        st->share_cfg->enabled = true;
        st->share_dirty = true;
    } else if (idx >= 0) {
        st->share_cfg->shares.erase(st->share_cfg->shares.begin() + idx);
        st->share_dirty = true;
    }
}

LRESULT CALLBACK PropsDlgProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = reinterpret_cast<PropsDlgState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
        case WM_NCCREATE: {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
            return TRUE;
        }
        case kMsgSizeReady:
            if (st) SetDlgItemTextW(hwnd, kIdSizeVal, st->size_text.c_str());
            return 0;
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
            if (id == kIdShareToggle) {
                CommitFolderShareControls(hwnd, st);
                UpdateShareSectionUi(hwnd, st);
            } else if (id == kIdGenTemp && !st->is_dir && !st->is_drive) {
                if (FindTempLinkIndex(*st->share_cfg, st->path) < 0) {
                    const size_t sep = st->path.find_last_of(L"\\/");
                    const std::wstring fname = (sep == std::wstring::npos) ? st->path : st->path.substr(sep + 1);
                    st->share_cfg->temp_links.push_back({
                        remote::GenerateShareToken(), fname, st->path, static_cast<int64_t>(std::time(nullptr))
                    });
                }
                st->share_cfg->enabled = true;
                st->share_dirty = true;
                remote::SaveShareConfig(*st->share_cfg);
                remote::StartOrUpdateShareServer(*st->share_cfg);
                UpdateShareSectionUi(hwnd, st);
            } else if (id == kIdRevokeTemp) {
                const int idx = FindTempLinkIndex(*st->share_cfg, st->path);
                if (idx >= 0) {
                    st->share_cfg->temp_links.erase(st->share_cfg->temp_links.begin() + idx);
                    st->share_dirty = true;
                    remote::SaveShareConfig(*st->share_cfg);
                    remote::StartOrUpdateShareServer(*st->share_cfg);
                    UpdateShareSectionUi(hwnd, st);
                }
            } else if (id == kIdCopyLan || id == kIdCopyPub) {
                std::wstring url;
                if (st->is_dir || st->is_drive) {
                    CommitFolderShareControls(hwnd, st);
                    const int idx = FindShareIndex(*st->share_cfg, st->path);
                    if (idx >= 0) {
                        const auto& al = st->share_cfg->shares[static_cast<size_t>(idx)].alias;
                        url = (id == kIdCopyLan)
                            ? remote::BuildShareLanUrl(*st->share_cfg, al, st->share_cfg->enable_webdav)
                            : remote::BuildSharePublicUrl(*st->share_cfg, al, st->share_cfg->enable_webdav);
                    }
                } else {
                    const int idx = FindTempLinkIndex(*st->share_cfg, st->path);
                    if (idx >= 0) {
                        const auto& tl = st->share_cfg->temp_links[static_cast<size_t>(idx)];
                        url = (id == kIdCopyLan)
                            ? remote::BuildTempLinkLanUrl(*st->share_cfg, tl)
                            : remote::BuildTempLinkPublicUrl(*st->share_cfg, tl);
                    }
                }
                if (url.empty()) {
                    MessageBoxW(hwnd, L"请先在「共享管理中心」设置公网/穿透域名。", L"Blink 属性", MB_OK | MB_ICONINFORMATION);
                } else {
                    CopyClip(hwnd, url);
                    SetDlgItemTextW(hwnd, kIdShareHint, (L"已复制：" + url).c_str());
                }
            } else if (id == kIdOpenMgr) {
                if (st->on_open_mgr) st->on_open_mgr();
                UpdateShareSectionUi(hwnd, st);
            } else if (id == kIdSysProps) {
                if (st->on_sys_props) st->on_sys_props();
            } else if (id == IDOK) {
                if (!st->is_drive) {
                    DWORD new_attr = st->orig_attr;
                    if (IsDlgButtonChecked(hwnd, kIdAttrRo) == BST_CHECKED) new_attr |= FILE_ATTRIBUTE_READONLY;
                    else new_attr &= ~FILE_ATTRIBUTE_READONLY;
                    if (IsDlgButtonChecked(hwnd, kIdAttrHidden) == BST_CHECKED) new_attr |= FILE_ATTRIBUTE_HIDDEN;
                    else new_attr &= ~FILE_ATTRIBUTE_HIDDEN;
                    if (new_attr != st->orig_attr) SetFileAttributesW(st->path.c_str(), new_attr);
                }
                if (st->is_dir || st->is_drive) CommitFolderShareControls(hwnd, st);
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

bool ShowBlinkPropertiesDialog(
    HWND owner, const std::wstring& path, remote::ShareConfig& share_cfg, bool is_dark,
    const std::function<void()>& on_open_system_props, const std::function<void()>& on_open_share_manager) {
    if (path.empty()) return false;
    static bool reg = false;
    if (!reg) {
        WNDCLASSEXW wc{sizeof(wc)};
        wc.lpfnWndProc = PropsDlgProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
        wc.lpszClassName = L"BlinkPropertiesDlg";
        RegisterClassExW(&wc);
        reg = true;
    }

    PropsDlgState st;
    st.path = path;
    st.is_dark = is_dark;
    st.share_cfg = &share_cfg;
    st.on_sys_props = on_open_system_props;
    st.on_open_mgr = on_open_share_manager;
    st.is_drive = (path.size() == 3 && path[1] == L':' && (path[2] == L'\\' || path[2] == L'/'));

    WIN32_FILE_ATTRIBUTE_DATA fad{};
    const bool has_attr = GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad) != 0;
    st.orig_attr = has_attr ? fad.dwFileAttributes : 0;
    st.is_dir = st.is_drive || ((st.orig_attr & FILE_ATTRIBUTE_DIRECTORY) != 0);

    const size_t sep = path.find_last_of(L"\\/");
    const std::wstring name = st.is_drive ? path : ((sep == std::wstring::npos) ? path : path.substr(sep + 1));
    SHFILEINFOW sfi{};
    SHGetFileInfoW(path.c_str(), st.orig_attr, &sfi, sizeof(sfi), SHGFI_TYPENAME);
    const std::wstring type_str = sfi.szTypeName[0] ? sfi.szTypeName : (st.is_drive ? L"本地磁盘" : (st.is_dir ? L"文件夹" : L"文件"));

    const int W = 500, H = 435;
    RECT rc{};
    if (owner) GetWindowRect(owner, &rc);
    const int x = owner ? (rc.left + (rc.right - rc.left - W) / 2) : CW_USEDEFAULT;
    const int y = owner ? (rc.top + (rc.bottom - rc.top - H) / 2) : CW_USEDEFAULT;

    HWND dlg = CreateWindowExW(WS_EX_DLGMODALFRAME, L"BlinkPropertiesDlg", (name + L" — Blink 属性").c_str(),
                               WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU, x, y, W, H, owner, nullptr,
                               GetModuleHandleW(nullptr), &st);
    if (!dlg) return false;
    BOOL dark_attr = is_dark ? TRUE : FALSE;
    DwmSetWindowAttribute(dlg, 20, &dark_attr, sizeof(dark_attr));
    st.font = CreateFontW(-14, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                          OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS,
                          L"Segoe UI Variable Text");
    st.font_bold = CreateFontW(-15, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                               OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS,
                               L"Segoe UI Variable Text");
    if (is_dark) {
        st.br_bg = CreateSolidBrush(RGB(26, 29, 36));
        st.br_edit = CreateSolidBrush(RGB(38, 42, 52));
    }

    auto mk = [&](const wchar_t* cls, const wchar_t* txt, DWORD style, int cx, int cy, int cw, int ch, int id, DWORD ex = 0, bool bold = false) {
        HWND c = CreateWindowExW(ex, cls, txt, WS_CHILD | WS_VISIBLE | style, cx, cy, cw, ch, dlg,
                                 reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), GetModuleHandleW(nullptr), nullptr);
        if (c) SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(bold ? st.font_bold : st.font), TRUE);
        return c;
    };

    mk(L"STATIC", name.c_str(), SS_ENDELLIPSIS, 18, 14, 456, 24, 0, 0, true);
    mk(L"STATIC", L"类型：", 0, 18, 46, 68, 20, 0);
    mk(L"STATIC", type_str.c_str(), SS_ENDELLIPSIS, 88, 46, 386, 20, 0);
    mk(L"STATIC", L"位置：", 0, 18, 70, 68, 20, 0);
    mk(L"STATIC", path.c_str(), SS_PATHELLIPSIS, 88, 70, 386, 20, 0);
    mk(L"STATIC", L"大小：", 0, 18, 94, 68, 20, 0);

    std::wstring init_sz = L"正在计算…";
    if (st.is_drive) {
        ULARGE_INTEGER avail{}, tot{}, fre{};
        if (GetDiskFreeSpaceExW(path.c_str(), &avail, &tot, &fre)) {
            init_sz = L"已用 " + core::FormatFileSize(tot.QuadPart - fre.QuadPart) +
                      L" / 总容量 " + core::FormatFileSize(tot.QuadPart) +
                      L"（可用 " + core::FormatFileSize(fre.QuadPart) + L"）";
        }
    } else if (!st.is_dir && has_attr) {
        const uint64_t fsz = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
        init_sz = core::FormatFileSize(fsz) + L" (" + std::to_wstring(fsz) + L" 字节)";
    }
    mk(L"STATIC", init_sz.c_str(), SS_ENDELLIPSIS, 88, 94, 386, 20, kIdSizeVal);

    mk(L"STATIC", L"创建时间：", 0, 18, 120, 68, 20, 0);
    mk(L"STATIC", has_attr ? FormatFullFileTime(fad.ftCreationTime).c_str() : L"—", 0, 88, 120, 160, 20, 0);
    mk(L"STATIC", L"修改时间：", 0, 256, 120, 68, 20, 0);
    mk(L"STATIC", has_attr ? FormatFullFileTime(fad.ftLastWriteTime).c_str() : L"—", 0, 326, 120, 150, 20, 0);

    mk(L"STATIC", L"属性：", 0, 18, 148, 68, 20, 0);
    HWND cb_ro = mk(L"BUTTON", L"只读", BS_AUTOCHECKBOX, 88, 146, 76, 22, kIdAttrRo);
    HWND cb_hd = mk(L"BUTTON", L"隐藏", BS_AUTOCHECKBOX, 174, 146, 76, 22, kIdAttrHidden);
    CheckDlgButton(dlg, kIdAttrRo, (st.orig_attr & FILE_ATTRIBUTE_READONLY) ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(dlg, kIdAttrHidden, (st.orig_attr & FILE_ATTRIBUTE_HIDDEN) ? BST_CHECKED : BST_UNCHECKED);
    if (st.is_drive) { EnableWindow(cb_ro, FALSE); EnableWindow(cb_hd, FALSE); }

    // Integrated Blink Sharing Card
    mk(L"STATIC", L"Blink 局域网 / 内网穿透文件共享", 0, 18, 186, 456, 22, 0, 0, true);
    if (st.is_dir || st.is_drive) {
        mk(L"BUTTON", L"将此文件夹 / 磁盘加入 Blink 集中共享", BS_AUTOCHECKBOX, 18, 214, 310, 22, kIdShareToggle);
        mk(L"BUTTON", L"只读共享", BS_AUTOCHECKBOX, 344, 214, 120, 22, kIdShareRo);
        mk(L"STATIC", L"共享别名：", 0, 18, 246, 74, 20, 0);
        mk(L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, 94, 243, 220, 24, kIdShareAlias, WS_EX_CLIENTEDGE);
        mk(L"BUTTON", L"共享管理中心…", BS_PUSHBUTTON, 326, 242, 144, 26, kIdOpenMgr);
        mk(L"BUTTON", L"复制局域网链接", BS_PUSHBUTTON, 18, 278, 144, 26, kIdCopyLan);
        mk(L"BUTTON", L"复制公网域名链接", BS_PUSHBUTTON, 170, 278, 144, 26, kIdCopyPub);
    } else {
        mk(L"BUTTON", L"生成浏览器临时下载直链", BS_PUSHBUTTON, 18, 216, 174, 26, kIdGenTemp);
        mk(L"BUTTON", L"撤销此直链", BS_PUSHBUTTON, 200, 216, 108, 26, kIdRevokeTemp);
        mk(L"BUTTON", L"共享管理中心…", BS_PUSHBUTTON, 326, 216, 144, 26, kIdOpenMgr);
        mk(L"BUTTON", L"复制局域网直链", BS_PUSHBUTTON, 18, 252, 144, 26, kIdCopyLan);
        mk(L"BUTTON", L"复制公网域名直链", BS_PUSHBUTTON, 170, 252, 144, 26, kIdCopyPub);
    }
    mk(L"STATIC", L"", SS_ENDELLIPSIS, 18, 314, 456, 34, kIdShareHint);

    mk(L"BUTTON", L"系统高级属性…", BS_PUSHBUTTON, 18, 358, 124, 28, kIdSysProps);
    mk(L"BUTTON", L"确定", BS_DEFPUSHBUTTON, 296, 358, 84, 28, IDOK);
    mk(L"BUTTON", L"取消", BS_PUSHBUTTON, 388, 358, 84, 28, IDCANCEL);

    UpdateShareSectionUi(dlg, &st);

    // Async background folder size calculation (never blocks UI!)
    if (st.is_dir && !st.is_drive) {
        st.scan_thread = std::thread([dlg, &st]() {
            uint64_t total_bytes = 0, files = 0, dirs = 0;
            std::vector<std::wstring> stack{st.path};
            while (!stack.empty() && !st.cancel_scan.load()) {
                std::wstring cur = std::move(stack.back());
                stack.pop_back();
                std::wstring pat = cur.ends_with(L"\\") ? (cur + L"*") : (cur + L"\\*");
                WIN32_FIND_DATAW fd{};
                HANDLE hf = FindFirstFileExW(pat.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
                if (hf == INVALID_HANDLE_VALUE) continue;
                do {
                    if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
                    if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue;
                    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                        ++dirs;
                        if (dirs < 25000) stack.push_back(cur.ends_with(L"\\") ? (cur + fd.cFileName) : (cur + L"\\" + fd.cFileName));
                    } else {
                        ++files;
                        total_bytes += (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
                    }
                } while (!st.cancel_scan.load() && FindNextFileW(hf, &fd));
                FindClose(hf);
            }
            if (!st.cancel_scan.load()) {
                st.size_text = core::FormatFileSize(total_bytes) + L"（" + std::to_wstring(files) +
                               L" 个文件，" + std::to_wstring(dirs) + L" 个文件夹）";
                PostMessageW(dlg, kMsgSizeReady, 0, 0);
            }
        });
    }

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
    st.cancel_scan.store(true);
    if (st.scan_thread.joinable()) st.scan_thread.join();
    if (owner) {
        EnableWindow(owner, TRUE);
        SetForegroundWindow(owner);
    }
    if (st.font) DeleteObject(st.font);
    if (st.font_bold) DeleteObject(st.font_bold);
    if (st.br_bg) DeleteObject(st.br_bg);
    if (st.br_edit) DeleteObject(st.br_edit);
    return st.share_dirty;
}

} // namespace blink::app

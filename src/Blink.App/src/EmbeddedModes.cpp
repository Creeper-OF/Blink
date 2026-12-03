#include "EmbeddedModes.h"
#include "Blink/Core/BlkIndex.h"
#include "Blink/Core/FileBrowser.h"
#include "Blink/Core/ThreadPool.h"

#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <sstream>
#include <string>
#include <vector>
#include <wrl/client.h>

namespace blink::app {

namespace {

using Microsoft::WRL::ComPtr;

std::wstring Utf8ToWideLocal(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::vector<std::wstring> ReadPathsFromStdinPipe() {
    std::vector<std::wstring> paths;
    HANDLE hIn = GetStdHandle(STD_INPUT_HANDLE);
    if (!hIn || hIn == INVALID_HANDLE_VALUE) return paths;

    std::string raw;
    char buf[4096];
    DWORD got = 0;
    while (ReadFile(hIn, buf, sizeof(buf), &got, nullptr) && got > 0) {
        raw.append(buf, got);
        if (raw.size() > 1024 * 1024) break;
    }

    std::istringstream iss(raw);
    std::string line;
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!line.empty()) paths.push_back(Utf8ToWideLocal(line));
    }
    return paths;
}

void EnableWin10DarkContextMenuIfNeeded() {
    HMODULE ux = LoadLibraryExW(L"uxtheme.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!ux) return;
    using FnSetPreferredAppMode = int(WINAPI*)(int);
    using FnFlushMenuThemes = void(WINAPI*)();
    auto set_mode = reinterpret_cast<FnSetPreferredAppMode>(GetProcAddress(ux, MAKEINTRESOURCEA(135)));
    auto flush_themes = reinterpret_cast<FnFlushMenuThemes>(GetProcAddress(ux, MAKEINTRESOURCEA(136)));
    if (set_mode) set_mode(1);
    if (flush_themes) flush_themes();
}

bool HasVisibleProcessWindow(HWND ignore_hwnd) {
    struct Probe {
        DWORD pid;
        HWND ignore;
        bool found;
    } probe{GetCurrentProcessId(), ignore_hwnd, false};

    EnumWindows([](HWND hwnd, LPARAM lp) -> BOOL {
        auto* p = reinterpret_cast<Probe*>(lp);
        if (hwnd == p->ignore || !IsWindowVisible(hwnd)) return TRUE;
        DWORD wpid = 0;
        GetWindowThreadProcessId(hwnd, &wpid);
        if (wpid == p->pid) {
            p->found = true;
            return FALSE;
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&probe));
    return probe.found;
}

void WaitForModelessShellDialogs(HWND ignore_hwnd, DWORD grace_ms = 1200) {
    const ULONGLONG start = GetTickCount64();
    bool ever_seen = false;
    for (;;) {
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        const bool vis = HasVisibleProcessWindow(ignore_hwnd);
        if (vis) ever_seen = true;
        const ULONGLONG elapsed = GetTickCount64() - start;
        if (ever_seen && !vis) break;
        if (!ever_seen && elapsed >= grace_ms) break;
        Sleep(40);
    }
}

ComPtr<IContextMenu3> g_sh_cm3;
ComPtr<IContextMenu2> g_sh_cm2;

LRESULT CALLBACK EmbeddedShellWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (g_sh_cm3) {
        LRESULT res = 0;
        if (SUCCEEDED(g_sh_cm3->HandleMenuMsg2(msg, wp, lp, &res))) return res;
    } else if (g_sh_cm2) {
        if (SUCCEEDED(g_sh_cm2->HandleMenuMsg(msg, wp, lp))) return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int ShowPropertiesEmbedded(const std::vector<std::wstring>& paths) {
    if (paths.empty()) return 1;
    if (paths.size() == 1) {
        if (!SHObjectProperties(nullptr, SHOP_FILEPATH, paths[0].c_str(), nullptr)) {
            SHELLEXECUTEINFOW sei{sizeof(sei)};
            sei.fMask = SEE_MASK_INVOKEIDLIST;
            sei.lpVerb = L"properties";
            sei.lpFile = paths[0].c_str();
            sei.nShow = SW_SHOW;
            if (!ShellExecuteExW(&sei)) return 1;
        }
        WaitForModelessShellDialogs(nullptr, 2000);
        return 0;
    }

    std::vector<PIDLIST_ABSOLUTE> pidls;
    for (const auto& p : paths) {
        PIDLIST_ABSOLUTE pidl = nullptr;
        if (SUCCEEDED(SHParseDisplayName(p.c_str(), nullptr, &pidl, 0, nullptr)) && pidl) {
            pidls.push_back(pidl);
        }
    }
    int rc = 1;
    if (!pidls.empty()) {
        ComPtr<IDataObject> dobj;
        if (SUCCEEDED(SHCreateDataObject(nullptr, static_cast<UINT>(pidls.size()),
                                         const_cast<LPCITEMIDLIST*>(reinterpret_cast<PIDLIST_ABSOLUTE*>(pidls.data())),
                                         nullptr, IID_PPV_ARGS(&dobj))) && dobj) {
            if (SUCCEEDED(SHMultiFileProperties(dobj.Get(), 0))) {
                WaitForModelessShellDialogs(nullptr, 2000);
                rc = 0;
            }
        }
        for (auto* pidl : pidls) CoTaskMemFree(pidl);
    }
    return rc;
}

int ShowShellMenuEmbedded(const std::vector<std::wstring>& paths, int sx, int sy, bool bg_mode) {
    if (paths.empty()) return 1;

    WNDCLASSW wc{};
    wc.lpfnWndProc = EmbeddedShellWndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"BlinkEmbeddedShellHostWnd";
    RegisterClassW(&wc);

    HWND host = CreateWindowExW(
        WS_EX_TOOLWINDOW, wc.lpszClassName, L"", WS_POPUP,
        sx, sy, 1, 1, nullptr, nullptr, wc.hInstance, nullptr);
    if (!host) return 1;

    ComPtr<IContextMenu> cm;
    std::vector<PIDLIST_ABSOLUTE> abs_pidls;
    std::vector<PCUITEMID_CHILD> child_pidls;
    ComPtr<IShellFolder> parent_folder;

    if (bg_mode) {
        PIDLIST_ABSOLUTE dir_pidl = nullptr;
        if (SUCCEEDED(SHParseDisplayName(paths[0].c_str(), nullptr, &dir_pidl, 0, nullptr)) && dir_pidl) {
            ComPtr<IShellFolder> desktop, folder;
            if (SUCCEEDED(SHGetDesktopFolder(&desktop)) &&
                SUCCEEDED(desktop->BindToObject(dir_pidl, nullptr, IID_PPV_ARGS(&folder))) && folder) {
                folder->CreateViewObject(host, IID_PPV_ARGS(&cm));
            }
            CoTaskMemFree(dir_pidl);
        }
    } else {
        for (const auto& p : paths) {
            PIDLIST_ABSOLUTE pidl = nullptr;
            if (FAILED(SHParseDisplayName(p.c_str(), nullptr, &pidl, 0, nullptr)) || !pidl) continue;
            PCUITEMID_CHILD child = nullptr;
            ComPtr<IShellFolder> folder;
            if (SUCCEEDED(SHBindToParent(pidl, IID_PPV_ARGS(&folder), &child)) && folder && child) {
                if (!parent_folder) parent_folder = folder;
                abs_pidls.push_back(pidl);
                child_pidls.push_back(child);
            } else {
                CoTaskMemFree(pidl);
            }
        }
        if (parent_folder && !child_pidls.empty()) {
            parent_folder->GetUIObjectOf(
                host, static_cast<UINT>(child_pidls.size()), child_pidls.data(),
                IID_IContextMenu, nullptr, reinterpret_cast<void**>(cm.GetAddressOf()));
        }
    }

    int rc = 1;
    if (cm) {
        cm.As(&g_sh_cm3);
        cm.As(&g_sh_cm2);
        if (HMENU menu = CreatePopupMenu()) {
            UINT qflags = CMF_NORMAL | CMF_EXPLORE;
            if ((GetKeyState(VK_SHIFT) & 0x8000) != 0) qflags |= CMF_EXTENDEDVERBS;
            if (SUCCEEDED(cm->QueryContextMenu(menu, 0, 1, 0x7FFF, qflags))) {
                SetForegroundWindow(host);
                const UINT cmd = TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, sx, sy, host, nullptr);
                if (cmd > 0) {
                    CMINVOKECOMMANDINFOEX ici{sizeof(ici)};
                    ici.fMask = CMIC_MASK_UNICODE | CMIC_MASK_PTINVOKE;
                    ici.hwnd = host;
                    ici.lpVerb = MAKEINTRESOURCEA(cmd - 1);
                    ici.lpVerbW = MAKEINTRESOURCEW(cmd - 1);
                    ici.nShow = SW_SHOWNORMAL;
                    ici.ptInvoke = {sx, sy};
                    cm->InvokeCommand(reinterpret_cast<LPCMINVOKECOMMANDINFO>(&ici));
                    rc = 0;
                    WaitForModelessShellDialogs(host, 900);
                }
            }
            DestroyMenu(menu);
        }
        g_sh_cm3.Reset();
        g_sh_cm2.Reset();
    }

    for (auto* p : abs_pidls) CoTaskMemFree(p);
    DestroyWindow(host);
    return rc;
}

} // namespace

int RunEmbeddedShellHost(int argc, LPWSTR* argv) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    OleInitialize(nullptr);
    EnableWin10DarkContextMenuIfNeeded();

    bool properties = false;
    bool bg_mode = false;
    POINT pt{};
    GetCursorPos(&pt);
    for (int i = 1; i < argc; ++i) {
        const std::wstring a = argv[i];
        if (a == L"--properties") properties = true;
        else if (a == L"--bg") bg_mode = true;
        else if (a == L"--x" && i + 1 < argc) pt.x = _wtoi(argv[++i]);
        else if (a == L"--y" && i + 1 < argc) pt.y = _wtoi(argv[++i]);
    }

    const auto paths = ReadPathsFromStdinPipe();
    int rc = 1;
    if (!paths.empty()) {
        rc = properties ? ShowPropertiesEmbedded(paths) : ShowShellMenuEmbedded(paths, pt.x, pt.y, bg_mode);
    }
    OleUninitialize();
    return rc;
}

int RunEmbeddedIndexBuild(int argc, LPWSTR* argv) {
    std::wstring out_path;
    for (int i = 1; i < argc; ++i) {
        if (std::wstring(argv[i]) == L"--out" && i + 1 < argc) {
            out_path = argv[++i];
        }
    }
    if (out_path.empty()) out_path = core::DefaultUserIndexPath();

    std::vector<std::wstring> roots;
    for (const auto& d : core::EnumerateDrives()) {
        if (d.drive_type == DRIVE_FIXED) roots.push_back(d.root);
    }
    if (roots.empty()) return 1;

    core::ThreadPool pool;
    const auto stats = core::BuildBlkIndex(roots, out_path, &pool, true);
    return stats.error.empty() ? 0 : 1;
}

} // namespace blink::app

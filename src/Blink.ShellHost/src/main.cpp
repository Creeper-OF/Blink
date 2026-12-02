#include <iostream>
#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <string>
#include <vector>
#include <windows.h>
#include <wrl/client.h>

using Microsoft::WRL::ComPtr;

namespace {

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::vector<std::wstring> ReadPathsFromStdin() {
    std::vector<std::wstring> paths;
    std::string line;
    while (std::getline(std::cin, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!line.empty()) paths.push_back(Utf8ToWide(line));
    }
    return paths;
}

ComPtr<IContextMenu3> g_cm3;
ComPtr<IContextMenu2> g_cm2;

LRESULT CALLBACK HelperWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (g_cm3) {
        LRESULT res = 0;
        if (SUCCEEDED(g_cm3->HandleMenuMsg2(msg, wp, lp, &res))) return res;
    } else if (g_cm2) {
        if (SUCCEEDED(g_cm2->HandleMenuMsg(msg, wp, lp))) return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int ShowProperties(const std::wstring& path) {
    SHELLEXECUTEINFOW sei{sizeof(sei)};
    sei.fMask = SEE_MASK_INVOKEIDLIST;
    sei.lpVerb = L"properties";
    sei.lpFile = path.c_str();
    sei.nShow = SW_SHOW;
    if (!ShellExecuteExW(&sei)) return 1;
    // Keep helper alive briefly so modeless Shell property sheet initializes cleanly
    Sleep(300);
    return 0;
}

int ShowShellContextMenu(const std::vector<std::wstring>& paths, int sx, int sy) {
    if (paths.empty()) return 1;

    WNDCLASSW wc{};
    wc.lpfnWndProc = HelperWndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"BlinkShellHostMsgWnd";
    RegisterClassW(&wc);

    HWND host = CreateWindowExW(
        WS_EX_TOOLWINDOW, wc.lpszClassName, L"", WS_POPUP,
        sx, sy, 1, 1, nullptr, nullptr, wc.hInstance, nullptr);
    if (!host) return 1;

    // Bind parent folder + child PIDLs cleanly
    std::vector<PIDLIST_ABSOLUTE> abs_pidls;
    std::vector<PCUITEMID_CHILD> child_pidls;
    ComPtr<IShellFolder> parent_folder;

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

    int rc = 1;
    if (parent_folder && !child_pidls.empty()) {
        ComPtr<IContextMenu> cm;
        if (SUCCEEDED(parent_folder->GetUIObjectOf(
                host, static_cast<UINT>(child_pidls.size()), child_pidls.data(),
                IID_IContextMenu, nullptr, reinterpret_cast<void**>(cm.GetAddressOf())))) {
            cm.As(&g_cm3);
            cm.As(&g_cm2);

            HMENU menu = CreatePopupMenu();
            if (menu) {
                if (SUCCEEDED(cm->QueryContextMenu(menu, 0, 1, 0x7FFF, CMF_NORMAL | CMF_EXPLORE))) {
                    SetForegroundWindow(host);
                    const UINT cmd = TrackPopupMenuEx(
                        menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, sx, sy, host, nullptr);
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
                    }
                }
                DestroyMenu(menu);
            }
            g_cm3.Reset();
            g_cm2.Reset();
        }
    }

    for (auto* p : abs_pidls) CoTaskMemFree(p);
    DestroyWindow(host);
    return rc;
}

} // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    OleInitialize(nullptr);

    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::wstring mode = L"menu";
    POINT pt{};
    GetCursorPos(&pt);

    if (argv) {
        for (int i = 1; i < argc; ++i) {
            const std::wstring a = argv[i];
            if (a == L"--properties") mode = L"properties";
            else if (a == L"--x" && i + 1 < argc) pt.x = _wtoi(argv[++i]);
            else if (a == L"--y" && i + 1 < argc) pt.y = _wtoi(argv[++i]);
        }
        LocalFree(argv);
    }

    const auto paths = ReadPathsFromStdin();
    int rc = 1;
    if (!paths.empty()) {
        if (mode == L"properties") rc = ShowProperties(paths[0]);
        else rc = ShowShellContextMenu(paths, pt.x, pt.y);
    }

    OleUninitialize();
    return rc;
}

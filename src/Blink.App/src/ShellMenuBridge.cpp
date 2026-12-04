#include "ShellMenuBridge.h"

#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <shobjidl.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstring>
#include <cwctype>
#include <unordered_set>

namespace blink::app {

namespace {

using Microsoft::WRL::ComPtr;

constexpr UINT kMsgBridgeQuery   = WM_APP + 11;
constexpr UINT kMsgBridgeInvoke  = WM_APP + 12;
constexpr UINT kMsgBridgeCancel  = WM_APP + 13;
constexpr UINT kMsgBridgeSubmenu = WM_APP + 14;
constexpr UINT_PTR kWarmupTimerId = 901;

struct BridgeStaState {
    ComPtr<IContextMenu> cm;
    ComPtr<IContextMenu2> cm2;
    ComPtr<IContextMenu3> cm3;
    HMENU hmenu = nullptr;
    HWND owner_hwnd = nullptr;
    std::wstring work_dir_w;
    std::string work_dir_a;
    std::vector<PIDLIST_ABSOLUTE> abs_pidls;
    uint64_t active_gen = 0;

    void ReleaseMenu() {
        cm3.Reset();
        cm2.Reset();
        cm.Reset();
        if (hmenu) {
            DestroyMenu(hmenu);
            hmenu = nullptr;
        }
        for (auto* p : abs_pidls) CoTaskMemFree(p);
        abs_pidls.clear();
        work_dir_w.clear();
        work_dir_a.clear();
        active_gen = 0;
    }
};

std::string WideToAnsiLocal(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_ACP, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_ACP, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring ParentDirOfPath(const std::wstring& p) {
    std::wstring s = p;
    while (s.size() > 3 && (s.back() == L'\\' || s.back() == L'/')) s.pop_back();
    const size_t sep = s.find_last_of(L"\\/");
    if (sep == std::wstring::npos) return {};
    if (sep <= 2 && s.size() >= 2 && s[1] == L':') return s.substr(0, sep + 1);
    return s.substr(0, sep);
}

std::wstring ToLowerStr(std::wstring s) {
    for (auto& ch : s) ch = static_cast<wchar_t>(std::towlower(ch));
    return s;
}

std::wstring CleanMenuLabel(const std::wstring& raw) {
    std::wstring out;
    out.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == L'\t') break; // Strip accelerator hint after tab
        if (raw[i] == L'&') {
            if (i + 1 < raw.size() && raw[i + 1] == L'&') {
                out.push_back(L'&');
                ++i;
            }
            continue;
        }
        out.push_back(raw[i]);
    }
    // Strip trailing "(X)" mnemonic left behind by "(&X)" patterns
    if (out.size() >= 3 && out.back() == L')' && out[out.size() - 3] == L'(' &&
        iswalnum(out[out.size() - 2])) {
        out.resize(out.size() - 3);
    } else if (out.size() >= 6 && out.substr(out.size() - 3) == L"...") {
        const size_t n = out.size();
        if (out[n - 4] == L')' && out[n - 6] == L'(' && iswalnum(out[n - 5])) {
            out.erase(n - 6, 3);
        }
    }
    while (!out.empty() && (out.front() == L' ' || out.front() == L'\t')) out.erase(out.begin());
    while (!out.empty() && (out.back() == L' ' || out.back() == L'\t')) out.pop_back();
    return out;
}

bool IsBuiltInDuplicateVerb(const std::wstring& verb_lower) {
    if (verb_lower.empty()) return false;
    static const std::unordered_set<std::wstring> kSkip = {
        L"open", L"opennewprocess", L"opennewtab", L"explore", L"find",
        L"cut", L"copy", L"paste", L"pastelink", L"delete", L"rename",
        L"properties", L"link", L"copyaspath", L"pintohome", L"pintostartscreen",
        L"windows.share", L"modernshare", L"manage", L"sharing", L"format",
        L"eject", L"undo", L"redo", L"view", L"arrange", L"refresh",
        L"customize", L"new", L"groupby", L"sortby", L"selectall",
        L"copyto", L"moveto", L"restore", L"sendto"
    };
    return kSkip.count(verb_lower) > 0;
}

bool IsBuiltInDuplicateLabel(const std::wstring& label_lower) {
    static const std::unordered_set<std::wstring> kSkip = {
        L"打开", L"在新窗口中打开", L"在新标签页中打开", L"剪切", L"复制", L"粘贴",
        L"粘贴快捷方式", L"删除", L"重命名", L"属性", L"创建快捷方式",
        L"复制文件地址", L"复制路径", L"固定到快速访问", L"固定到“开始”屏幕",
        L"共享", L"授予访问权限", L"发送到", L"新建", L"格式化", L"弹出", L"刷新", L"查看", L"排序方式", L"分组依据",
        L"open", L"cut", L"copy", L"paste", L"delete", L"rename", L"properties",
        L"create shortcut", L"copy as path", L"pin to quick access", L"send to", L"new", L"view", L"sort by", L"group by"
    };
    return kSkip.count(label_lower) > 0;
}

std::wstring QueryMenuVerb(IContextMenu* cm, UINT cmd_offset) {
    wchar_t buf[128]{};
    if (SUCCEEDED(cm->GetCommandString(cmd_offset, GCS_VERBW, nullptr,
                                       reinterpret_cast<LPSTR>(buf),
                                       static_cast<UINT>(std::size(buf))))) {
        return ToLowerStr(buf);
    }
    return {};
}

LRESULT CALLBACK BridgeWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* sta = reinterpret_cast<BridgeStaState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (sta) {
        if (sta->cm3) {
            LRESULT res = 0;
            if (SUCCEEDED(sta->cm3->HandleMenuMsg2(msg, wp, lp, &res))) return res;
        } else if (sta->cm2) {
            if (SUCCEEDED(sta->cm2->HandleMenuMsg(msg, wp, lp))) return 0;
        }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

ShellExtIcon ExtractMenuBitmapIcon(HBITMAP hbmp, UINT item_id, ULONG_PTR item_data, HWND bridge_hwnd) {
    ShellExtIcon icon;
    if (!hbmp) return icon;

    if (hbmp == HBMMENU_CALLBACK) {
        constexpr int kSz = 20;
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = kSz;
        bmi.bmiHeader.biHeight = -kSz;
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;

        void* bits = nullptr;
        HDC scr = GetDC(nullptr);
        HDC mdc = CreateCompatibleDC(scr);
        HBITMAP dib = CreateDIBSection(mdc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (scr) ReleaseDC(nullptr, scr);
        if (mdc && dib && bits) {
            std::memset(bits, 0, kSz * kSz * 4);
            HGDIOBJ old = SelectObject(mdc, dib);
            DRAWITEMSTRUCT dis{};
            dis.CtlType = ODT_MENU;
            dis.itemID = item_id;
            dis.itemAction = ODA_DRAWENTIRE;
            dis.hwndItem = reinterpret_cast<HWND>(bridge_hwnd);
            dis.hDC = mdc;
            dis.rcItem = {0, 0, kSz, kSz};
            dis.itemData = item_data;
            SendMessageW(bridge_hwnd, WM_DRAWITEM, 0, reinterpret_cast<LPARAM>(&dis));
            GdiFlush();
            SelectObject(mdc, old);

            const auto* px = static_cast<const uint8_t*>(bits);
            bool any_nonzero = false;
            bool any_alpha = false;
            for (int i = 0; i < kSz * kSz; ++i) {
                if (px[i * 4 + 0] || px[i * 4 + 1] || px[i * 4 + 2] || px[i * 4 + 3]) any_nonzero = true;
                if (px[i * 4 + 3] != 0) any_alpha = true;
            }
            if (any_nonzero) {
                icon.width = kSz;
                icon.height = kSz;
                icon.bgra.assign(px, px + kSz * kSz * 4);
                if (!any_alpha) {
                    for (int i = 0; i < kSz * kSz; ++i) {
                        if (icon.bgra[i * 4 + 0] || icon.bgra[i * 4 + 1] || icon.bgra[i * 4 + 2]) {
                            icon.bgra[i * 4 + 3] = 255;
                        }
                    }
                }
            }
        }
        if (dib) DeleteObject(dib);
        if (mdc) DeleteDC(mdc);
        return icon;
    }

    if (reinterpret_cast<ULONG_PTR>(hbmp) <= 12) return icon;

    BITMAP bm{};
    if (GetObjectW(hbmp, sizeof(bm), &bm) == 0) return icon;
    const int w = bm.bmWidth;
    const int h = (bm.bmHeight < 0) ? -bm.bmHeight : bm.bmHeight;
    if (w <= 0 || h <= 0 || w > 128 || h > 128) return icon;

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = w;
    bmi.bmiHeader.biHeight = -h;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    std::vector<uint8_t> buf(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u, 0);
    HDC hdc = CreateCompatibleDC(nullptr);
    const int got = hdc ? GetDIBits(hdc, hbmp, 0, static_cast<UINT>(h), buf.data(), &bmi, DIB_RGB_COLORS) : 0;
    if (hdc) DeleteDC(hdc);
    if (got <= 0) return icon;

    bool any_alpha = false;
    bool needs_premul = false;
    const size_t npx = static_cast<size_t>(w) * static_cast<size_t>(h);
    for (size_t i = 0; i < npx; ++i) {
        const uint8_t b = buf[i * 4 + 0];
        const uint8_t g = buf[i * 4 + 1];
        const uint8_t r = buf[i * 4 + 2];
        const uint8_t a = buf[i * 4 + 3];
        if (a != 0) {
            any_alpha = true;
            if (b > a || g > a || r > a) needs_premul = true;
        }
    }
    if (!any_alpha) {
        for (size_t i = 0; i < npx; ++i) buf[i * 4 + 3] = 255;
    } else if (needs_premul) {
        for (size_t i = 0; i < npx; ++i) {
            const uint8_t a = buf[i * 4 + 3];
            buf[i * 4 + 0] = static_cast<uint8_t>((static_cast<uint16_t>(buf[i * 4 + 0]) * a + 127) / 255);
            buf[i * 4 + 1] = static_cast<uint8_t>((static_cast<uint16_t>(buf[i * 4 + 1]) * a + 127) / 255);
            buf[i * 4 + 2] = static_cast<uint8_t>((static_cast<uint16_t>(buf[i * 4 + 2]) * a + 127) / 255);
        }
    }

    icon.width = static_cast<uint16_t>(w);
    icon.height = static_cast<uint16_t>(h);
    icon.bgra = std::move(buf);
    return icon;
}

std::vector<ShellExtSubItem> ExtractSubmenuItems(HMENU sub, HWND bridge_hwnd, int menu_pos) {
    std::vector<ShellExtSubItem> children;
    if (!sub) return children;

    // Trigger dynamic shell extensions (e.g. Bandizip / 7-Zip / Git) to populate submenu items
    SendMessageW(bridge_hwnd, WM_INITMENUPOPUP, reinterpret_cast<WPARAM>(sub), MAKELPARAM(menu_pos, FALSE));

    const int count = GetMenuItemCount(sub);
    bool last_was_sep = true;
    for (int i = 0; i < count && children.size() < 24; ++i) {
        wchar_t text[256]{};
        MENUITEMINFOW mii{sizeof(mii)};
        mii.fMask = MIIM_ID | MIIM_FTYPE | MIIM_STATE | MIIM_STRING | MIIM_SUBMENU | MIIM_BITMAP | MIIM_DATA;
        mii.dwTypeData = text;
        mii.cch = static_cast<UINT>(std::size(text));
        if (!GetMenuItemInfoW(sub, static_cast<UINT>(i), TRUE, &mii)) continue;
        if (mii.fType & MFT_SEPARATOR) {
            if (!last_was_sep) {
                children.push_back({L"", 0, true});
                last_was_sep = true;
            }
            continue;
        }
        if (mii.fState & MFS_DISABLED) continue;
        std::wstring lbl = CleanMenuLabel(text);
        if (lbl.empty()) continue;
        if (mii.wID >= 1 && mii.wID <= 0x7FFF && !mii.hSubMenu) {
            ShellExtSubItem sub_it;
            sub_it.label = std::move(lbl);
            sub_it.cmd_id = mii.wID;
            sub_it.separator = false;
            sub_it.icon = ExtractMenuBitmapIcon(mii.hbmpItem, mii.wID, mii.dwItemData, bridge_hwnd);
            children.push_back(std::move(sub_it));
            last_was_sep = false;
        }
    }
    while (!children.empty() && children.back().separator) children.pop_back();
    return children;
}


std::wstring ReadRegSzValue(HKEY hk, const wchar_t* name) {
    wchar_t buf[1024]{};
    DWORD bytes = sizeof(buf);
    DWORD type = 0;
    if (RegQueryValueExW(hk, name, nullptr, &type, reinterpret_cast<LPBYTE>(buf), &bytes) != ERROR_SUCCESS) {
        return {};
    }
    if (type != REG_SZ && type != REG_EXPAND_SZ) return {};
    buf[std::size(buf) - 1] = L'\0';
    if (type == REG_EXPAND_SZ) {
        wchar_t exp[1024]{};
        const DWORD n = ExpandEnvironmentStringsW(buf, exp, static_cast<DWORD>(std::size(exp)));
        if (n > 0 && n < std::size(exp)) return exp;
    }
    return buf;
}

bool RegValueExists(HKEY hk, const wchar_t* name) {
    return RegQueryValueExW(hk, name, nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS;
}

std::wstring ResolveMuiString(const std::wstring& raw) {
    if (raw.empty()) return {};
    if (raw.front() == L'@') {
        wchar_t out[256]{};
        if (SUCCEEDED(SHLoadIndirectString(raw.c_str(), out, static_cast<UINT>(std::size(out)), nullptr))) {
            return out;
        }
    }
    return raw;
}

ShellExtIcon ExtractSmallIconFromSpec(const std::wstring& raw_spec) {
    ShellExtIcon icon;
    if (raw_spec.empty()) return icon;

    std::wstring path = raw_spec;
    while (!path.empty() && (path.front() == L' ' || path.front() == L'\t')) path.erase(path.begin());
    while (!path.empty() && (path.back() == L' ' || path.back() == L'\t')) path.pop_back();
    if (path.empty()) return icon;

    int icon_index = 0;
    if (path.front() == L'"') {
        const size_t q2 = path.find(L'"', 1);
        if (q2 != std::wstring::npos) {
            std::wstring after = path.substr(q2 + 1);
            path = path.substr(1, q2 - 1);
            const size_t comma = after.find(L',');
            if (comma != std::wstring::npos) icon_index = _wtoi(after.substr(comma + 1).c_str());
        }
    } else {
        const size_t comma = path.rfind(L',');
        if (comma != std::wstring::npos) {
            const std::wstring idx_s = path.substr(comma + 1);
            bool ok_num = !idx_s.empty();
            for (size_t i = 0; i < idx_s.size(); ++i) {
                const wchar_t c = idx_s[i];
                if (i == 0 && (c == L'-' || c == L'+')) continue;
                if (c < L'0' || c > L'9') { ok_num = false; break; }
            }
            if (ok_num) {
                icon_index = _wtoi(idx_s.c_str());
                path = path.substr(0, comma);
            }
        }
    }
    while (!path.empty() && (path.front() == L'"' || path.front() == L' ')) path.erase(path.begin());
    while (!path.empty() && (path.back() == L'"' || path.back() == L' ')) path.pop_back();
    if (path.empty()) return icon;

    HICON hico = nullptr;
    if (ExtractIconExW(path.c_str(), icon_index, nullptr, &hico, 1) == 0 || !hico) {
        SHFILEINFOW sfi{};
        if (SHGetFileInfoW(path.c_str(), 0, &sfi, sizeof(sfi), SHGFI_ICON | SHGFI_SMALLICON)) {
            hico = sfi.hIcon;
        }
    }
    if (!hico) return icon;

    constexpr int kSz = 16;
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = kSz;
    bmi.bmiHeader.biHeight = -kSz;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HDC scr = GetDC(nullptr);
    HDC mdc = CreateCompatibleDC(scr);
    HBITMAP dib = CreateDIBSection(mdc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (scr) ReleaseDC(nullptr, scr);
    if (mdc && dib && bits) {
        std::memset(bits, 0, kSz * kSz * 4);
        HGDIOBJ old = SelectObject(mdc, dib);
        DrawIconEx(mdc, 0, 0, hico, kSz, kSz, 0, nullptr, DI_NORMAL);
        GdiFlush();
        SelectObject(mdc, old);

        const auto* px = static_cast<const uint8_t*>(bits);
        icon.width = kSz;
        icon.height = kSz;
        icon.bgra.assign(px, px + kSz * kSz * 4);
        bool any_alpha = false;
        bool needs_premul = false;
        for (int i = 0; i < kSz * kSz; ++i) {
            const uint8_t b = icon.bgra[i * 4 + 0];
            const uint8_t g = icon.bgra[i * 4 + 1];
            const uint8_t r = icon.bgra[i * 4 + 2];
            const uint8_t a = icon.bgra[i * 4 + 3];
            if (a != 0) {
                any_alpha = true;
                if (b > a || g > a || r > a) needs_premul = true;
            }
        }
        if (!any_alpha) {
            for (int i = 0; i < kSz * kSz; ++i) {
                if (icon.bgra[i * 4 + 0] || icon.bgra[i * 4 + 1] || icon.bgra[i * 4 + 2]) {
                    icon.bgra[i * 4 + 3] = 255;
                }
            }
        } else if (needs_premul) {
            for (int i = 0; i < kSz * kSz; ++i) {
                const uint8_t a = icon.bgra[i * 4 + 3];
                icon.bgra[i * 4 + 0] = static_cast<uint8_t>((static_cast<uint16_t>(icon.bgra[i * 4 + 0]) * a + 127) / 255);
                icon.bgra[i * 4 + 1] = static_cast<uint8_t>((static_cast<uint16_t>(icon.bgra[i * 4 + 1]) * a + 127) / 255);
                icon.bgra[i * 4 + 2] = static_cast<uint8_t>((static_cast<uint16_t>(icon.bgra[i * 4 + 2]) * a + 127) / 255);
            }
        }
    }
    if (dib) DeleteObject(dib);
    if (mdc) DeleteDC(mdc);
    DestroyIcon(hico);
    return icon;
}

std::wstring ExtractExePathFromCommand(const std::wstring& cmd) {
    size_t i = 0;
    while (i < cmd.size() && (cmd[i] == L' ' || cmd[i] == L'\t')) ++i;
    if (i >= cmd.size()) return {};
    if (cmd[i] == L'"') {
        const size_t q2 = cmd.find(L'"', i + 1);
        return (q2 != std::wstring::npos) ? cmd.substr(i + 1, q2 - i - 1) : cmd.substr(i + 1);
    }
    const size_t sp = cmd.find(L' ', i);
    return (sp != std::wstring::npos) ? cmd.substr(i, sp - i) : cmd.substr(i);
}

bool IsIgnoredStaticVerbKey(const std::wstring& kl) {
    static const std::unordered_set<std::wstring> kSkip = {
        L"open", L"opennewprocess", L"opennewtab", L"opennewwindow", L"explore",
        L"find", L"pintohome", L"pintostartscreen", L"cmd", L"powershell",
        L"runas", L"runasuser", L"print", L"printto", L"edit", L"play", L"preview",
        L"copyaspath", L"updateencryptionsettings", L"windows.share", L"modernshare",
        L"share", L"properties", L"delete", L"rename", L"cut", L"copy", L"paste",
        L"addtolist", L"enqueue", L"openwith", L"manage", L"mount", L"eject",
        L"format", L"includeinlibrary", L"pintohomefile"
    };
    if (kSkip.count(kl) > 0) return true;
    if (kl.starts_with(L"windows.") || kl.starts_with(L"blink")) return true;
    return false;
}

void ScanRegistryShellKey(const wchar_t* subkey_path,
                          std::vector<StaticShellVerb>& out,
                          std::unordered_set<std::wstring>& seen_labels) {
    HKEY h_shell = nullptr;
    if (RegOpenKeyExW(HKEY_CLASSES_ROOT, subkey_path, 0, KEY_READ, &h_shell) != ERROR_SUCCESS) {
        return;
    }
    wchar_t name_buf[256]{};
    for (DWORD idx = 0;; ++idx) {
        DWORD name_len = static_cast<DWORD>(std::size(name_buf));
        if (RegEnumKeyExW(h_shell, idx, name_buf, &name_len, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) {
            break;
        }
        const std::wstring key_name(name_buf, name_len);
        const std::wstring kl = ToLowerStr(key_name);
        if (IsIgnoredStaticVerbKey(kl)) continue;

        HKEY h_verb = nullptr;
        if (RegOpenKeyExW(h_shell, key_name.c_str(), 0, KEY_READ, &h_verb) != ERROR_SUCCESS) continue;

        // Respect standard Windows registry visibility switches!
        const bool disabled = RegValueExists(h_verb, L"LegacyDisable") ||
                              RegValueExists(h_verb, L"ProgrammaticAccessOnly") ||
                              RegValueExists(h_verb, L"SubCommands") ||
                              RegValueExists(h_verb, L"ExplorerCommandHandler");
        if (disabled) {
            RegCloseKey(h_verb);
            continue;
        }
        const bool extended_only = RegValueExists(h_verb, L"Extended");

        std::wstring cmd_tmpl;
        HKEY h_cmd = nullptr;
        if (RegOpenKeyExW(h_verb, L"command", 0, KEY_READ, &h_cmd) == ERROR_SUCCESS) {
            if (!RegValueExists(h_cmd, L"DelegateExecute")) {
                cmd_tmpl = ReadRegSzValue(h_cmd, nullptr);
            }
            RegCloseKey(h_cmd);
        }
        if (cmd_tmpl.empty()) {
            RegCloseKey(h_verb);
            continue;
        }

        std::wstring raw_lbl = ReadRegSzValue(h_verb, L"MUIVerb");
        if (raw_lbl.empty()) raw_lbl = ReadRegSzValue(h_verb, nullptr);
        if (raw_lbl.empty()) raw_lbl = key_name;
        const std::wstring label = CleanMenuLabel(ResolveMuiString(raw_lbl));
        const std::wstring lbl_low = ToLowerStr(label);
        if (label.empty() || IsBuiltInDuplicateLabel(lbl_low) || !seen_labels.insert(lbl_low).second) {
            RegCloseKey(h_verb);
            continue;
        }

        std::wstring icon_spec = ReadRegSzValue(h_verb, L"Icon");
        if (icon_spec.empty()) icon_spec = ExtractExePathFromCommand(cmd_tmpl);
        ShellExtIcon icon = ExtractSmallIconFromSpec(icon_spec);
        RegCloseKey(h_verb);

        StaticShellVerb v;
        v.label = label;
        v.command_template = std::move(cmd_tmpl);
        v.key_name_lower = kl;
        v.extended_only = extended_only;
        v.icon = std::move(icon);
        out.push_back(std::move(v));
        if (out.size() >= 10) break;
    }
    RegCloseKey(h_shell);
}

std::mutex g_static_verb_mu;
bool g_static_verb_loaded[3] = {false, false, false};
std::vector<StaticShellVerb> g_static_verbs[3];

} // namespace

std::vector<StaticShellVerb> GetCachedStaticShellVerbs(StaticVerbScope scope, bool include_extended) {
    const size_t si = static_cast<size_t>(scope);
    if (si >= 3) return {};
    std::lock_guard<std::mutex> lk(g_static_verb_mu);
    if (!g_static_verb_loaded[si]) {
        std::vector<StaticShellVerb> list;
        std::unordered_set<std::wstring> seen;
        if (scope == StaticVerbScope::File) {
            ScanRegistryShellKey(L"*\\shell", list, seen);
            ScanRegistryShellKey(L"AllFilesystemObjects\\shell", list, seen);
        } else if (scope == StaticVerbScope::Directory) {
            ScanRegistryShellKey(L"Directory\\shell", list, seen);
            ScanRegistryShellKey(L"Folder\\shell", list, seen);
            ScanRegistryShellKey(L"AllFilesystemObjects\\shell", list, seen);
        } else {
            ScanRegistryShellKey(L"Directory\\Background\\shell", list, seen);
        }
        g_static_verbs[si] = std::move(list);
        g_static_verb_loaded[si] = true;
    }

    std::vector<StaticShellVerb> out;
    for (const auto& v : g_static_verbs[si]) {
        if (!include_extended && v.extended_only) continue;
        out.push_back(v);
        if (out.size() >= 6) break;
    }
    return out;
}

void InvalidateStaticShellVerbCache() {
    std::lock_guard<std::mutex> lk(g_static_verb_mu);
    for (int i = 0; i < 3; ++i) {
        g_static_verb_loaded[i] = false;
        g_static_verbs[i].clear();
    }
}

bool ExecuteStaticShellVerb(const StaticShellVerb& verb, const std::wstring& target_path, bool is_bg) {
    if (verb.command_template.empty()) return false;
    std::wstring cmd = verb.command_template;
    std::wstring clean_target = target_path;
    if (clean_target.size() > 3 && (clean_target.back() == L'\\' || clean_target.back() == L'/')) {
        clean_target.pop_back();
    }

    auto replace_token = [&](const wchar_t* tok) {
        const size_t tlen = std::wcslen(tok);
        size_t pos = 0;
        while ((pos = cmd.find(tok, pos)) != std::wstring::npos) {
            const bool quoted = (pos > 0 && cmd[pos - 1] == L'"');
            const std::wstring rep = quoted ? clean_target : (L"\"" + clean_target + L"\"");
            cmd.replace(pos, tlen, rep);
            pos += rep.size();
        }
    };
    replace_token(L"%1");
    replace_token(L"%L");
    replace_token(L"%l");
    replace_token(L"%V");
    replace_token(L"%v");
    replace_token(L"%W");
    replace_token(L"%w");

    const std::wstring work_dir = is_bg ? clean_target : ParentDirOfPath(clean_target);
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> cmd_buf(cmd.begin(), cmd.end());
    cmd_buf.push_back(L'\0');
    if (CreateProcessW(nullptr, cmd_buf.data(), nullptr, nullptr, FALSE, 0, nullptr,
                       work_dir.empty() ? nullptr : work_dir.c_str(), &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return true;
    }
    return false;
}

std::vector<ManagedContextMenuItem> EnumerateManagedContextMenuItems() {
    std::vector<ManagedContextMenuItem> out;
    std::unordered_set<std::wstring> seen_keys;

    // 1. Static verbs (File / Directory / Background) including currently disabled ones
    struct ScopeSpec {
        const wchar_t* reg_path;
        const wchar_t* category;
    };
    static constexpr ScopeSpec kStaticScopes[] = {
        {L"*\\shell", L"文件"},
        {L"Directory\\shell", L"文件夹"},
        {L"Directory\\Background\\shell", L"空白处"},
    };

    for (const auto& sc : kStaticScopes) {
        HKEY h_shell = nullptr;
        if (RegOpenKeyExW(HKEY_CLASSES_ROOT, sc.reg_path, 0, KEY_READ, &h_shell) != ERROR_SUCCESS) continue;
        wchar_t name_buf[256]{};
        for (DWORD idx = 0;; ++idx) {
            DWORD name_len = static_cast<DWORD>(std::size(name_buf));
            if (RegEnumKeyExW(h_shell, idx, name_buf, &name_len, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) {
                break;
            }
            const std::wstring key_name(name_buf, name_len);
            const std::wstring kl = ToLowerStr(key_name);
            if (IsIgnoredStaticVerbKey(kl)) continue;

            HKEY h_verb = nullptr;
            if (RegOpenKeyExW(h_shell, key_name.c_str(), 0, KEY_READ, &h_verb) != ERROR_SUCCESS) continue;
            if (RegValueExists(h_verb, L"ProgrammaticAccessOnly")) {
                RegCloseKey(h_verb);
                continue;
            }
            const bool legacy_disabled = RegValueExists(h_verb, L"LegacyDisable");

            std::wstring cmd_tmpl;
            HKEY h_cmd = nullptr;
            if (RegOpenKeyExW(h_verb, L"command", 0, KEY_READ, &h_cmd) == ERROR_SUCCESS) {
                cmd_tmpl = ReadRegSzValue(h_cmd, nullptr);
                RegCloseKey(h_cmd);
            }
            if (cmd_tmpl.empty()) {
                RegCloseKey(h_verb);
                continue;
            }

            std::wstring raw_lbl = ReadRegSzValue(h_verb, L"MUIVerb");
            if (raw_lbl.empty()) raw_lbl = ReadRegSzValue(h_verb, nullptr);
            if (raw_lbl.empty()) raw_lbl = key_name;
            const std::wstring label = CleanMenuLabel(ResolveMuiString(raw_lbl));
            if (label.empty() || IsBuiltInDuplicateLabel(ToLowerStr(label))) {
                RegCloseKey(h_verb);
                continue;
            }

            const std::wstring full_rel = std::wstring(sc.reg_path) + L"\\" + key_name;
            const std::wstring dedup = ToLowerStr(full_rel);
            if (!seen_keys.insert(dedup).second) {
                RegCloseKey(h_verb);
                continue;
            }

            std::wstring icon_spec = ReadRegSzValue(h_verb, L"Icon");
            if (icon_spec.empty()) icon_spec = ExtractExePathFromCommand(cmd_tmpl);
            ShellExtIcon icon = ExtractSmallIconFromSpec(icon_spec);
            RegCloseKey(h_verb);

            ManagedContextMenuItem it;
            it.label = label;
            it.category = sc.category;
            it.reg_key = full_rel;
            it.is_com_ext = false;
            it.enabled = !legacy_disabled;
            it.icon = std::move(icon);
            out.push_back(std::move(it));
        }
        RegCloseKey(h_shell);
    }

    // 2. Dynamic COM ShellEx handlers (Bandizip, Huorong, 7-Zip, WinRAR, etc.)
    constexpr const wchar_t* kBlockedSubkey =
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Shell Extensions\\Blocked";
    HKEY h_blk_cu = nullptr, h_blk_lm = nullptr;
    RegOpenKeyExW(HKEY_CURRENT_USER, kBlockedSubkey, 0, KEY_READ, &h_blk_cu);
    RegOpenKeyExW(HKEY_LOCAL_MACHINE, kBlockedSubkey, 0, KEY_READ, &h_blk_lm);

    static const std::unordered_set<std::wstring> kSkipHandlers = {
        L"openwith", L"sendto", L"sharing", L"workfolders", L"epp",
        L"modernsharing", L"pintostartscreen", L"pintohome", L"offline files",
        L"briefcasemenu", L"encryptioncontextmenuhandler", L"copyaspathmenu",
        L"fileSyncEx"
    };
    static constexpr const wchar_t* kComScopes[] = {
        L"*\\shellex\\ContextMenuHandlers",
        L"Directory\\shellex\\ContextMenuHandlers",
        L"Folder\\shellex\\ContextMenuHandlers",
        L"Directory\\Background\\shellex\\ContextMenuHandlers",
    };

    for (const wchar_t* scope_path : kComScopes) {
        HKEY h_sh = nullptr;
        if (RegOpenKeyExW(HKEY_CLASSES_ROOT, scope_path, 0, KEY_READ, &h_sh) != ERROR_SUCCESS) continue;
        wchar_t name_buf[256]{};
        for (DWORD idx = 0;; ++idx) {
            DWORD name_len = static_cast<DWORD>(std::size(name_buf));
            if (RegEnumKeyExW(h_sh, idx, name_buf, &name_len, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) {
                break;
            }
            const std::wstring hname(name_buf, name_len);
            const std::wstring hlow = ToLowerStr(hname);
            if (kSkipHandlers.count(hlow) > 0) continue;

            HKEY h_item = nullptr;
            if (RegOpenKeyExW(h_sh, hname.c_str(), 0, KEY_READ, &h_item) != ERROR_SUCCESS) continue;
            std::wstring clsid = ReadRegSzValue(h_item, nullptr);
            RegCloseKey(h_item);
            if (clsid.empty() && hname.size() >= 38 && hname.front() == L'{') clsid = hname;
            if (clsid.size() < 38 || clsid.front() != L'{' || clsid.back() != L'}') continue;

            const std::wstring clsid_low = ToLowerStr(clsid);
            if (!seen_keys.insert(L"com:" + clsid_low).second) continue;

            std::wstring label = hname;
            ShellExtIcon icon;
            HKEY h_clsid = nullptr;
            if (RegOpenKeyExW(HKEY_CLASSES_ROOT, (L"CLSID\\" + clsid).c_str(), 0, KEY_READ, &h_clsid) == ERROR_SUCCESS) {
                if (label.front() == L'{') {
                    const std::wstring friendly = ReadRegSzValue(h_clsid, nullptr);
                    if (!friendly.empty()) label = friendly;
                }
                HKEY h_inproc = nullptr;
                if (RegOpenKeyExW(h_clsid, L"InprocServer32", 0, KEY_READ, &h_inproc) == ERROR_SUCCESS) {
                    const std::wstring dll_path = ReadRegSzValue(h_inproc, nullptr);
                    RegCloseKey(h_inproc);
                    if (!dll_path.empty()) {
                        const std::wstring dll_low = ToLowerStr(dll_path);
                        // Skip pure Windows System32 built-in shell handlers
                        if (dll_low.find(L"\\windows\\system32\\") != std::wstring::npos ||
                            dll_low.find(L"\\windows\\syswow64\\") != std::wstring::npos) {
                            RegCloseKey(h_clsid);
                            continue;
                        }
                        icon = ExtractSmallIconFromSpec(dll_path);
                    }
                }
                RegCloseKey(h_clsid);
            }

            const bool blocked_cu = h_blk_cu && RegValueExists(h_blk_cu, clsid.c_str());
            const bool blocked_lm = h_blk_lm && RegValueExists(h_blk_lm, clsid.c_str());

            ManagedContextMenuItem it;
            it.label = CleanMenuLabel(label);
            it.category = L"COM 扩展";
            it.reg_key = clsid;
            it.is_com_ext = true;
            it.enabled = !(blocked_cu || blocked_lm);
            it.icon = std::move(icon);
            out.push_back(std::move(it));
        }
        RegCloseKey(h_sh);
    }

    if (h_blk_cu) RegCloseKey(h_blk_cu);
    if (h_blk_lm) RegCloseKey(h_blk_lm);
    return out;
}

bool SetManagedContextMenuItemEnabled(const ManagedContextMenuItem& item, bool enable, std::wstring* out_msg) {
    if (item.reg_key.empty()) return false;
    bool ok = false;
    if (item.is_com_ext) {
        constexpr const wchar_t* kBlockedSubkey =
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Shell Extensions\\Blocked";
        HKEY hk = nullptr;
        if (RegCreateKeyExW(HKEY_CURRENT_USER, kBlockedSubkey, 0, nullptr, REG_OPTION_NON_VOLATILE,
                            KEY_SET_VALUE, nullptr, &hk, nullptr) == ERROR_SUCCESS) {
            if (enable) {
                const LSTATUS r = RegDeleteValueW(hk, item.reg_key.c_str());
                ok = (r == ERROR_SUCCESS || r == ERROR_FILE_NOT_FOUND);
            } else {
                const std::wstring desc = L"Disabled by Blink";
                ok = (RegSetValueExW(hk, item.reg_key.c_str(), 0, REG_SZ,
                                     reinterpret_cast<const BYTE*>(desc.c_str()),
                                     static_cast<DWORD>((desc.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS);
            }
            RegCloseKey(hk);
        }
        if (out_msg) {
            *out_msg = ok
                ? (enable ? (L"已启用 COM 扩展：" + item.label) : (L"已禁用 COM 扩展（同时对系统资源管理器生效）：" + item.label))
                : L"修改 COM 扩展开关失败";
        }
    } else {
        const std::wstring cu_path = L"Software\\Classes\\" + item.reg_key;
        HKEY hk = nullptr;
        if (RegCreateKeyExW(HKEY_CURRENT_USER, cu_path.c_str(), 0, nullptr, REG_OPTION_NON_VOLATILE,
                            KEY_SET_VALUE, nullptr, &hk, nullptr) == ERROR_SUCCESS) {
            if (enable) {
                const LSTATUS r = RegDeleteValueW(hk, L"LegacyDisable");
                ok = (r == ERROR_SUCCESS || r == ERROR_FILE_NOT_FOUND);
                // Best-effort clear HKLM LegacyDisable if present (requires elevation only if set in HKLM)
                HKEY hlm = nullptr;
                if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, cu_path.c_str(), 0, KEY_SET_VALUE, &hlm) == ERROR_SUCCESS) {
                    RegDeleteValueW(hlm, L"LegacyDisable");
                    RegCloseKey(hlm);
                }
            } else {
                const wchar_t empty[] = L"";
                ok = (RegSetValueExW(hk, L"LegacyDisable", 0, REG_SZ,
                                     reinterpret_cast<const BYTE*>(empty), sizeof(empty)) == ERROR_SUCCESS);
            }
            RegCloseKey(hk);
        }
        if (out_msg) {
            *out_msg = ok
                ? (enable ? (L"已恢复显示：" + item.label) : (L"已隐藏（同步生效于原生资源管理器）：" + item.label))
                : L"写入注册表开关失败（部分系统级项可能需要管理员权限）";
        }
    }

    if (ok) {
        InvalidateStaticShellVerbCache();
        SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    }
    return ok;
}

ShellMenuBridge::~ShellMenuBridge() {
    Shutdown();
}

void ShellMenuBridge::Prewarm() {
    std::lock_guard<std::mutex> lk(mu_);
    if (started_ || stopping_) return;
    started_ = true;
    ready_ = false;
    worker_ = std::thread(&ShellMenuBridge::ThreadMain, this);
}

bool ShellMenuBridge::WaitAndTakeResults(uint64_t gen, uint32_t wait_ms, std::vector<ShellExtItem>& out_items) {
    std::unique_lock<std::mutex> lk(mu_);
    if (result_gen_ != gen && wait_ms > 0) {
        result_cv_.wait_for(lk, std::chrono::milliseconds(wait_ms), [&]() {
            return result_gen_ == gen || stopping_;
        });
    }
    if (result_gen_ != gen) return false;
    out_items = std::move(result_items_);
    result_items_.clear();
    return true;
}

bool ShellMenuBridge::LoadSubmenuSync(uint64_t gen, int menu_pos,
                                      std::vector<ShellExtSubItem>& out_children, uint32_t wait_ms) {
    if (menu_pos < 0) return false;
    HWND dst = nullptr;
    uint64_t req_id = 0;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!started_ || stopping_ || !bridge_hwnd_) return false;
        req_id = next_sub_req_id_++;
        pending_sub_ = {gen, menu_pos, req_id};
        has_pending_sub_ = true;
        dst = bridge_hwnd_;
    }
    PostMessageW(dst, kMsgBridgeSubmenu, 0, 0);
    std::unique_lock<std::mutex> lk(mu_);
    sub_cv_.wait_for(lk, std::chrono::milliseconds(wait_ms), [&]() {
        return sub_done_req_id_ == req_id || stopping_;
    });
    if (sub_done_req_id_ != req_id) return false;
    out_children = std::move(sub_result_);
    sub_result_.clear();
    return true;
}

void ShellMenuBridge::EnsureStarted() {
    std::unique_lock<std::mutex> lk(mu_);
    if (started_) {
        ready_cv_.wait(lk, [&]() { return ready_ || stopping_; });
        return;
    }
    started_ = true;
    stopping_ = false;
    ready_ = false;
    worker_ = std::thread(&ShellMenuBridge::ThreadMain, this);
    ready_cv_.wait(lk, [&]() { return ready_ || stopping_; });
}

void ShellMenuBridge::QueryAsync(uint64_t gen,
                                 HWND owner_hwnd,
                                 UINT notify_msg,
                                 std::vector<std::wstring> paths,
                                 bool bg_mode,
                                 bool extended_verbs) {
    if (paths.empty()) return;
    latest_gen_.store(gen, std::memory_order_relaxed);
    EnsureStarted();
    HWND dst = nullptr;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (stopping_ || !bridge_hwnd_) return;
        pending_query_ = {gen, owner_hwnd, notify_msg, std::move(paths), bg_mode, extended_verbs};
        has_pending_query_ = true;
        dst = bridge_hwnd_;
    }
    PostMessageW(dst, kMsgBridgeQuery, 0, 0);
}

void ShellMenuBridge::InvokeAsync(uint64_t gen, uint32_t cmd_id, POINT screen_pt) {
    if (cmd_id == 0) return;
    HWND dst = nullptr;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!started_ || stopping_ || !bridge_hwnd_) return;
        pending_invoke_ = {gen, cmd_id, screen_pt};
        has_pending_invoke_ = true;
        dst = bridge_hwnd_;
    }
    PostMessageW(dst, kMsgBridgeInvoke, 0, 0);
}

void ShellMenuBridge::CancelActive() {
    latest_gen_.fetch_add(1, std::memory_order_relaxed);
    HWND dst = nullptr;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!started_ || stopping_ || !bridge_hwnd_) return;
        has_pending_query_ = false;
        dst = bridge_hwnd_;
    }
    PostMessageW(dst, kMsgBridgeCancel, 0, 0);
}

void ShellMenuBridge::Shutdown() {
    HWND dst = nullptr;
    std::thread th;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!started_) return;
        stopping_ = true;
        has_pending_query_ = false;
        has_pending_invoke_ = false;
        dst = bridge_hwnd_;
        th = std::move(worker_);
        started_ = false;
    }
    if (dst) PostMessageW(dst, WM_QUIT, 0, 0);
    if (th.joinable()) th.join();
}

bool ShellMenuBridge::TakeResults(uint64_t gen, std::vector<ShellExtItem>& out_items) {
    std::lock_guard<std::mutex> lk(mu_);
    if (result_gen_ != gen) return false;
    out_items = std::move(result_items_);
    result_items_.clear();
    return true;
}

void ShellMenuBridge::ThreadMain() {
    const HRESULT hr_ole = OleInitialize(nullptr);

    WNDCLASSW wc{};
    wc.lpfnWndProc = BridgeWndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"BlinkShellBridgeStaWnd";
    RegisterClassW(&wc);

    BridgeStaState sta;
    HWND hwnd = CreateWindowExW(
        WS_EX_TOOLWINDOW, wc.lpszClassName, L"", WS_POPUP,
        0, 0, 1, 1, nullptr, nullptr, wc.hInstance, nullptr);
    if (hwnd) {
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&sta));
    }

    {
        ComPtr<IShellFolder> desktop;
        SHGetDesktopFolder(&desktop);
    }
    {
        std::lock_guard<std::mutex> lk(mu_);
        bridge_hwnd_ = hwnd;
        ready_ = true;
    }
    ready_cv_.notify_all();

    auto warmup_path = [&](const std::wstring& path) {
        if (latest_gen_.load(std::memory_order_relaxed) != 0) return;
        PIDLIST_ABSOLUTE pidl = nullptr;
        if (FAILED(SHParseDisplayName(path.c_str(), nullptr, &pidl, 0, nullptr)) || !pidl) return;
        PCUITEMID_CHILD child = nullptr;
        ComPtr<IShellFolder> folder;
        if (SUCCEEDED(SHBindToParent(pidl, IID_PPV_ARGS(&folder), &child)) && folder && child) {
            ComPtr<IContextMenu> cm;
            if (SUCCEEDED(folder->GetUIObjectOf(hwnd, 1, &child, IID_IContextMenu, nullptr,
                                                reinterpret_cast<void**>(cm.GetAddressOf()))) && cm) {
                if (HMENU hm = CreatePopupMenu()) {
                    cm->QueryContextMenu(hm, 0, 1, 0x7FFF, CMF_NORMAL | CMF_EXPLORE);
                    DestroyMenu(hm);
                }
            }
        }
        CoTaskMemFree(pidl);
    };

    MSG msg{};
    while (hwnd && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.hwnd == hwnd && msg.message == WM_TIMER && msg.wParam == kWarmupTimerId) {
            KillTimer(hwnd, kWarmupTimerId);
            if (latest_gen_.load(std::memory_order_relaxed) == 0) {
                wchar_t self_exe[MAX_PATH]{};
                if (GetModuleFileNameW(nullptr, self_exe, MAX_PATH) > 0) {
                    const std::wstring exe_path(self_exe);
                    warmup_path(exe_path);
                    const std::wstring parent_dir = ParentDirOfPath(exe_path);
                    if (!parent_dir.empty()) warmup_path(parent_dir);
                }
            }
            continue;
        }
        if (msg.hwnd == hwnd && msg.message == kMsgBridgeSubmenu) {
            PendingSubmenu req;
            {
                std::lock_guard<std::mutex> lk(mu_);
                if (!has_pending_sub_) continue;
                req = pending_sub_;
                has_pending_sub_ = false;
            }
            std::vector<ShellExtSubItem> kids;
            if (sta.hmenu && sta.active_gen == req.gen && req.menu_pos >= 0) {
                if (HMENU sub = GetSubMenu(sta.hmenu, req.menu_pos)) {
                    kids = ExtractSubmenuItems(sub, hwnd, req.menu_pos);
                }
            }
            {
                std::lock_guard<std::mutex> lk(mu_);
                sub_result_ = std::move(kids);
                sub_done_req_id_ = req.req_id;
            }
            sub_cv_.notify_all();
            continue;
        }
        if (msg.hwnd == hwnd && msg.message == kMsgBridgeCancel) {
            sta.ReleaseMenu();
            continue;
        }
        if (msg.hwnd == hwnd && msg.message == kMsgBridgeQuery) {
            PendingQuery q;
            {
                std::lock_guard<std::mutex> lk(mu_);
                if (!has_pending_query_) continue;
                q = std::move(pending_query_);
                has_pending_query_ = false;
            }
            if (q.gen != latest_gen_.load(std::memory_order_relaxed)) continue;

            sta.ReleaseMenu();
            sta.owner_hwnd = q.owner_hwnd;
            sta.work_dir_w = q.bg_mode ? q.paths[0] : ParentDirOfPath(q.paths[0]);
            sta.work_dir_a = WideToAnsiLocal(sta.work_dir_w);

            if (q.bg_mode) {
                PIDLIST_ABSOLUTE dir_pidl = nullptr;
                if (SUCCEEDED(SHParseDisplayName(q.paths[0].c_str(), nullptr, &dir_pidl, 0, nullptr)) && dir_pidl) {
                    ComPtr<IShellFolder> desktop, folder;
                    if (SUCCEEDED(SHGetDesktopFolder(&desktop)) &&
                        SUCCEEDED(desktop->BindToObject(dir_pidl, nullptr, IID_PPV_ARGS(&folder))) && folder) {
                        folder->CreateViewObject(hwnd, IID_PPV_ARGS(&sta.cm));
                    }
                    CoTaskMemFree(dir_pidl);
                }
            } else {
                std::vector<PCUITEMID_CHILD> child_pidls;
                ComPtr<IShellFolder> parent_folder;
                for (const auto& p : q.paths) {
                    PIDLIST_ABSOLUTE pidl = nullptr;
                    if (FAILED(SHParseDisplayName(p.c_str(), nullptr, &pidl, 0, nullptr)) || !pidl) continue;
                    PCUITEMID_CHILD child = nullptr;
                    ComPtr<IShellFolder> folder;
                    if (SUCCEEDED(SHBindToParent(pidl, IID_PPV_ARGS(&folder), &child)) && folder && child) {
                        if (!parent_folder) parent_folder = folder;
                        sta.abs_pidls.push_back(pidl);
                        child_pidls.push_back(child);
                    } else {
                        CoTaskMemFree(pidl);
                    }
                }
                if (parent_folder && !child_pidls.empty()) {
                    parent_folder->GetUIObjectOf(
                        hwnd, static_cast<UINT>(child_pidls.size()), child_pidls.data(),
                        IID_IContextMenu, nullptr, reinterpret_cast<void**>(sta.cm.GetAddressOf()));
                }
            }

            std::vector<ShellExtItem> extracted;
            if (sta.cm && q.gen == latest_gen_.load(std::memory_order_relaxed)) {
                sta.cm.As(&sta.cm3);
                sta.cm.As(&sta.cm2);
                sta.hmenu = CreatePopupMenu();
                if (sta.hmenu) {
                    UINT qflags = CMF_NORMAL | CMF_EXPLORE;
                    if (q.extended_verbs) qflags |= CMF_EXTENDEDVERBS;
                    if (SUCCEEDED(sta.cm->QueryContextMenu(sta.hmenu, 0, 1, 0x7FFF, qflags))) {
                        sta.active_gen = q.gen;
                        const int count = GetMenuItemCount(sta.hmenu);
                        for (int i = 0; i < count && extracted.size() < 8; ++i) {
                            wchar_t text[256]{};
                            MENUITEMINFOW mii{sizeof(mii)};
                            mii.fMask = MIIM_ID | MIIM_FTYPE | MIIM_STATE | MIIM_STRING | MIIM_SUBMENU | MIIM_BITMAP | MIIM_DATA;
                            mii.dwTypeData = text;
                            mii.cch = static_cast<UINT>(std::size(text));
                            if (!GetMenuItemInfoW(sta.hmenu, static_cast<UINT>(i), TRUE, &mii)) continue;
                            if (mii.fType & MFT_SEPARATOR) continue;
                            if (mii.fState & MFS_DISABLED) continue;

                            const std::wstring label = CleanMenuLabel(text);
                            if (label.empty()) continue;
                            if (IsBuiltInDuplicateLabel(ToLowerStr(label))) continue;

                            if (mii.hSubMenu) {
                                ShellExtItem item;
                                item.label = label;
                                item.cmd_id = 0;
                                item.menu_pos = i;
                                item.has_submenu = true;
                                item.submenu_loaded = false;
                                item.icon = ExtractMenuBitmapIcon(mii.hbmpItem, mii.wID, mii.dwItemData, hwnd);
                                extracted.push_back(std::move(item));
                            } else if (mii.wID >= 1 && mii.wID <= 0x7FFF) {
                                const std::wstring verb = QueryMenuVerb(sta.cm.Get(), mii.wID - 1);
                                if (IsBuiltInDuplicateVerb(verb)) continue;
                                ShellExtItem item;
                                item.label = label;
                                item.verb = verb;
                                item.cmd_id = mii.wID;
                                item.has_submenu = false;
                                item.icon = ExtractMenuBitmapIcon(mii.hbmpItem, mii.wID, mii.dwItemData, hwnd);
                                extracted.push_back(std::move(item));
                            }
                        }
                    }
                }
            }

            if (q.gen == latest_gen_.load(std::memory_order_relaxed)) {
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    result_gen_ = q.gen;
                    result_items_ = std::move(extracted);
                }
                result_cv_.notify_all();
                if (q.owner_hwnd) {
                    PostMessageW(q.owner_hwnd, q.notify_msg, static_cast<WPARAM>(q.gen), 0);
                }
            }
            continue;
        }
        if (msg.hwnd == hwnd && msg.message == kMsgBridgeInvoke) {
            PendingInvoke inv;
            {
                std::lock_guard<std::mutex> lk(mu_);
                if (!has_pending_invoke_) continue;
                inv = pending_invoke_;
                has_pending_invoke_ = false;
            }
            if (sta.cm && sta.active_gen == inv.gen && inv.cmd_id >= 1) {
                AllowSetForegroundWindow(ASFW_ANY);
                SetForegroundWindow(hwnd);
                CMINVOKECOMMANDINFOEX ici{sizeof(ici)};
                ici.fMask = CMIC_MASK_UNICODE | CMIC_MASK_PTINVOKE | CMIC_MASK_FLAG_LOG_USAGE;
                ici.hwnd = hwnd;
                ici.lpVerb = MAKEINTRESOURCEA(inv.cmd_id - 1);
                ici.lpVerbW = MAKEINTRESOURCEW(inv.cmd_id - 1);
                if (!sta.work_dir_a.empty()) ici.lpDirectory = sta.work_dir_a.c_str();
                if (!sta.work_dir_w.empty()) ici.lpDirectoryW = sta.work_dir_w.c_str();
                ici.nShow = SW_SHOWNORMAL;
                ici.ptInvoke = inv.screen_pt;
                HRESULT ihr = sta.cm->InvokeCommand(reinterpret_cast<LPCMINVOKECOMMANDINFO>(&ici));
                if (FAILED(ihr)) {
                    const std::wstring verb = QueryMenuVerb(sta.cm.Get(), inv.cmd_id - 1);
                    if (!verb.empty()) {
                        const std::string verba = WideToAnsiLocal(verb);
                        ici.lpVerb = verba.c_str();
                        ici.lpVerbW = verb.c_str();
                        sta.cm->InvokeCommand(reinterpret_cast<LPCMINVOKECOMMANDINFO>(&ici));
                    }
                }
                // Briefly pump STA COM messages so out-of-proc / MSIX activations complete cleanly
                const ULONGLONG t0 = GetTickCount64();
                while (GetTickCount64() - t0 < 120) {
                    MSG pm{};
                    while (PeekMessageW(&pm, nullptr, 0, 0, PM_REMOVE)) {
                        if (pm.message == WM_QUIT) { PostQuitMessage(0); break; }
                        TranslateMessage(&pm);
                        DispatchMessageW(&pm);
                    }
                    Sleep(15);
                }
            }
            sta.ReleaseMenu();
            continue;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    sta.ReleaseMenu();
    if (hwnd) DestroyWindow(hwnd);
    {
        std::lock_guard<std::mutex> lk(mu_);
        bridge_hwnd_ = nullptr;
    }
    if (SUCCEEDED(hr_ole)) OleUninitialize();
}

} // namespace blink::app

#include "Blink/QuickSearch/AppIndexer.h"

#include "Blink/Core/FileBrowser.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <userenv.h>
#include <wrl/client.h>

#include <algorithm>
#include <cctype>
#include <cwctype>
#include <fstream>
#include <unordered_set>

#pragma comment(lib, "userenv.lib")

namespace blink::quicksearch {

using Microsoft::WRL::ComPtr;

namespace {

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                                      nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                        out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::wstring ToLowerWide(const std::wstring& s) {
    std::wstring out = s;
    for (wchar_t& ch : out) ch = static_cast<wchar_t>(towlower(ch));
    return out;
}

std::string ToLowerAscii(const std::string& s) {
    std::string out = s;
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

std::wstring GetExtensionLower(const std::wstring& path) {
    const size_t dot = path.find_last_of(L'.');
    const size_t sep = path.find_last_of(L"\\/");
    if (dot == std::wstring::npos || (sep != std::wstring::npos && dot < sep)) return {};
    return ToLowerWide(path.substr(dot));
}

std::wstring StripExtension(const std::wstring& name) {
    const size_t dot = name.find_last_of(L'.');
    if (dot == std::wstring::npos || dot == 0) return name;
    return name.substr(0, dot);
}

bool IsIgnoredShortcutName(const std::wstring& lower_name) {
    return lower_name.find(L"uninstall") != std::wstring::npos ||
           lower_name.find(L"卸载") != std::wstring::npos ||
           lower_name.find(L"readme") != std::wstring::npos ||
           lower_name.find(L"help") != std::wstring::npos ||
           lower_name.find(L"manual") != std::wstring::npos ||
           lower_name.find(L"website") != std::wstring::npos;
}

std::wstring ResolveLnkTarget(const std::wstring& lnk_path) {
    ComPtr<IShellLinkW> sl;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&sl))) || !sl) {
        return lnk_path;
    }
    ComPtr<IPersistFile> pf;
    if (FAILED(sl.As(&pf)) || !pf) return lnk_path;
    if (FAILED(pf->Load(lnk_path.c_str(), STGM_READ))) return lnk_path;

    wchar_t target[MAX_PATH * 2]{};
    WIN32_FIND_DATAW fd{};
    if (SUCCEEDED(sl->GetPath(target, static_cast<int>(std::size(target)), &fd, SLGP_RAWPATH)) &&
        target[0] != L'\0') {
        wchar_t expanded[MAX_PATH * 2]{};
        const DWORD n = ExpandEnvironmentStringsW(target, expanded, static_cast<DWORD>(std::size(expanded)));
        if (n > 0 && n < std::size(expanded)) return expanded;
        return target;
    }
    return lnk_path;
}

void ScanShortcutDir(const std::wstring& dir, int depth,
                     std::vector<AppEntry>& out,
                     std::unordered_set<std::wstring>& seen_names) {
    if (dir.empty() || depth > 4) return;
    WIN32_FIND_DATAW fd{};
    const std::wstring pattern = core::JoinPath(dir, L"*");
    HANDLE h = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &fd,
                                FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) return;

    do {
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        const std::wstring full = core::JoinPath(dir, fd.cFileName);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
                ScanShortcutDir(full, depth + 1, out, seen_names);
            }
            continue;
        }
        const std::wstring ext = GetExtensionLower(fd.cFileName);
        if (ext != L".lnk" && ext != L".url" && ext != L".appref-ms") continue;

        const std::wstring display = StripExtension(fd.cFileName);
        const std::wstring lower_w = ToLowerWide(display);
        if (display.empty() || IsIgnoredShortcutName(lower_w)) continue;
        if (!seen_names.insert(lower_w).second) continue;

        AppEntry e;
        e.name = display;
        e.lower_utf8 = ToLowerAscii(WideToUtf8(lower_w));
        e.pinyin_initials = core::ExtractPinyinInitialsUtf8(display);
        e.launch_path = full;
        e.target_path = (ext == L".lnk") ? ResolveLnkTarget(full) : full;
        e.extension_lower = ext;
        out.push_back(std::move(e));
    } while (FindNextFileW(h, &fd));

    FindClose(h);
}

void ScanRegistryAppPaths(HKEY root_key,
                          std::vector<AppEntry>& out,
                          std::unordered_set<std::wstring>& seen_names) {
    HKEY hAppPaths = nullptr;
    if (RegOpenKeyExW(root_key, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\App Paths",
                      0, KEY_READ, &hAppPaths) != ERROR_SUCCESS) {
        return;
    }

    wchar_t subname[256]{};
    for (DWORD idx = 0;; ++idx) {
        DWORD name_len = static_cast<DWORD>(std::size(subname));
        if (RegEnumKeyExW(hAppPaths, idx, subname, &name_len, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) {
            break;
        }
        HKEY hSub = nullptr;
        if (RegOpenKeyExW(hAppPaths, subname, 0, KEY_READ, &hSub) != ERROR_SUCCESS) continue;
        wchar_t val[MAX_PATH * 2]{};
        DWORD val_bytes = sizeof(val);
        DWORD type = 0;
        if (RegQueryValueExW(hSub, nullptr, nullptr, &type,
                             reinterpret_cast<LPBYTE>(val), &val_bytes) == ERROR_SUCCESS &&
            (type == REG_SZ || type == REG_EXPAND_SZ)) {
            std::wstring exe_path(val);
            // Trim quotes
            if (exe_path.size() >= 2 && exe_path.front() == L'"' && exe_path.back() == L'"') {
                exe_path = exe_path.substr(1, exe_path.size() - 2);
            }
            if (type == REG_EXPAND_SZ) {
                wchar_t exp[MAX_PATH * 2]{};
                const DWORD n = ExpandEnvironmentStringsW(exe_path.c_str(), exp, static_cast<DWORD>(std::size(exp)));
                if (n > 0 && n < std::size(exp)) exe_path = exp;
            }
            if (!exe_path.empty() && GetFileAttributesW(exe_path.c_str()) != INVALID_FILE_ATTRIBUTES) {
                const std::wstring display = StripExtension(subname);
                const std::wstring lower_w = ToLowerWide(display);
                if (!display.empty() && !IsIgnoredShortcutName(lower_w) && seen_names.insert(lower_w).second) {
                    AppEntry e;
                    e.name = display;
                    e.lower_utf8 = ToLowerAscii(WideToUtf8(lower_w));
                    e.pinyin_initials = core::ExtractPinyinInitialsUtf8(display);
                    e.launch_path = exe_path;
                    e.target_path = exe_path;
                    e.extension_lower = L".exe";
                    out.push_back(std::move(e));
                }
            }
        }
        RegCloseKey(hSub);
    }
    RegCloseKey(hAppPaths);
}

std::wstring FrequencyFilePath() {
    wchar_t local[MAX_PATH]{};
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, SHGFP_TYPE_CURRENT, local))) {
        std::wstring dir = core::JoinPath(local, L"BlinkV2");
        CreateDirectoryW(dir.c_str(), nullptr);
        return core::JoinPath(dir, L"quicksearch_freq.txt");
    }
    return L"quicksearch_freq.txt";
}

bool IsSubsequence(const std::string& needle, const std::string& hay) {
    if (needle.empty()) return false;
    size_t ni = 0;
    for (size_t hi = 0; hi < hay.size() && ni < needle.size(); ++hi) {
        if (hay[hi] == needle[ni]) ++ni;
    }
    return ni == needle.size();
}

} // namespace

void AppIndexer::Rebuild() {
    const HRESULT hr_co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const bool need_uninit = SUCCEEDED(hr_co);

    std::vector<AppEntry> fresh;
    fresh.reserve(256);
    std::unordered_set<std::wstring> seen_names;

    const int csidls[] = {
        CSIDL_PROGRAMS,
        CSIDL_COMMON_PROGRAMS,
        CSIDL_DESKTOPDIRECTORY,
        CSIDL_COMMON_DESKTOPDIRECTORY,
    };
    for (int id : csidls) {
        wchar_t dir[MAX_PATH]{};
        if (SUCCEEDED(SHGetFolderPathW(nullptr, id, nullptr, SHGFP_TYPE_CURRENT, dir)) && dir[0] != L'\0') {
            ScanShortcutDir(dir, 0, fresh, seen_names);
        }
    }

    ScanRegistryAppPaths(HKEY_CURRENT_USER, fresh, seen_names);
    ScanRegistryAppPaths(HKEY_LOCAL_MACHINE, fresh, seen_names);

    if (need_uninit) CoUninitialize();

    std::scoped_lock lk(mutex_);
    apps_ = std::move(fresh);
}

void AppIndexer::LoadFrequencies() {
    std::unordered_map<std::wstring, uint32_t> loaded;
    std::ifstream in(FrequencyFilePath(), std::ios::binary);
    if (in.is_open()) {
        std::string line;
        while (std::getline(in, line)) {
            const size_t tab = line.find('\t');
            if (tab == std::string::npos) continue;
            const uint32_t cnt = static_cast<uint32_t>(std::strtoul(line.substr(0, tab).c_str(), nullptr, 10));
            std::wstring key = ToLowerWide(Utf8ToWide(line.substr(tab + 1)));
            if (!key.empty() && cnt > 0) loaded[std::move(key)] = cnt;
        }
    }
    std::scoped_lock lk(mutex_);
    usage_counts_ = std::move(loaded);
}

void AppIndexer::RecordUsage(const std::wstring& launch_path) {
    if (launch_path.empty()) return;
    const std::wstring key = ToLowerWide(launch_path);
    std::unordered_map<std::wstring, uint32_t> snap;
    {
        std::scoped_lock lk(mutex_);
        usage_counts_[key] = usage_counts_[key] + 1;
        snap = usage_counts_;
    }
    std::ofstream out(FrequencyFilePath(), std::ios::binary | std::ios::trunc);
    if (out.is_open()) {
        for (const auto& [k, v] : snap) {
            out << v << "\t" << WideToUtf8(k) << "\n";
        }
    }
}

int32_t AppIndexer::GetUsageBoost(const std::wstring& launch_path) const {
    const std::wstring key = ToLowerWide(launch_path);
    std::scoped_lock lk(mutex_);
    const auto it = usage_counts_.find(key);
    if (it == usage_counts_.end()) return 0;
    return static_cast<int32_t>(std::min<uint32_t>(it->second, 50u) * 8u);
}

std::vector<SearchResultItem> AppIndexer::Search(const std::wstring& query, size_t max_results) const {
    if (query.empty()) return TopApps(max_results);
    const std::string q_utf8 = ToLowerAscii(WideToUtf8(ToLowerWide(query)));
    if (q_utf8.empty()) return {};

    bool q_ascii = true;
    for (unsigned char c : q_utf8) {
        if (c >= 0x80) { q_ascii = false; break; }
    }

    std::vector<SearchResultItem> hits;
    {
        std::scoped_lock lk(mutex_);
        for (const auto& app : apps_) {
            int32_t score = 0;
            if (app.lower_utf8 == q_utf8) {
                score = 1200;
            } else if (app.lower_utf8.rfind(q_utf8, 0) == 0) {
                score = 950;
            } else if (app.lower_utf8.find(q_utf8) != std::string::npos) {
                score = 720;
            } else if (q_ascii && !app.pinyin_initials.empty() &&
                       app.pinyin_initials.rfind(q_utf8, 0) == 0) {
                score = 860;
            } else if (q_ascii && !app.pinyin_initials.empty() &&
                       app.pinyin_initials.find(q_utf8) != std::string::npos) {
                score = 680;
            } else if (q_ascii && q_utf8.size() >= 2 && IsSubsequence(q_utf8, app.lower_utf8)) {
                score = 520;
            } else {
                continue;
            }

            const auto it = usage_counts_.find(ToLowerWide(app.launch_path));
            if (it != usage_counts_.end()) {
                score += static_cast<int32_t>(std::min<uint32_t>(it->second, 50u) * 8u);
            }

            SearchResultItem item;
            item.kind = SearchItemKind::Application;
            item.title = app.name;
            item.subtitle = app.target_path;
            item.launch_path = app.launch_path;
            item.target_path = app.target_path;
            item.extension_lower = app.extension_lower;
            item.score = score;
            hits.push_back(std::move(item));
        }
    }

    std::sort(hits.begin(), hits.end(), [](const SearchResultItem& a, const SearchResultItem& b) {
        if (a.score != b.score) return a.score > b.score;
        return a.title.size() < b.title.size();
    });
    if (hits.size() > max_results) hits.resize(max_results);
    return hits;
}

std::vector<SearchResultItem> AppIndexer::TopApps(size_t max_results) const {
    std::vector<SearchResultItem> hits;
    {
        std::scoped_lock lk(mutex_);
        for (const auto& app : apps_) {
            const auto it = usage_counts_.find(ToLowerWide(app.launch_path));
            if (it == usage_counts_.end() || it->second == 0) continue;
            SearchResultItem item;
            item.kind = SearchItemKind::Application;
            item.title = app.name;
            item.subtitle = app.target_path;
            item.launch_path = app.launch_path;
            item.target_path = app.target_path;
            item.extension_lower = app.extension_lower;
            item.score = static_cast<int32_t>(it->second);
            hits.push_back(std::move(item));
        }
    }
    std::sort(hits.begin(), hits.end(), [](const SearchResultItem& a, const SearchResultItem& b) {
        return a.score > b.score;
    });
    if (hits.size() > max_results) hits.resize(max_results);
    return hits;
}

size_t AppIndexer::Count() const {
    std::scoped_lock lk(mutex_);
    return apps_.size();
}

bool LaunchItemWithFreshEnv(const std::wstring& path, bool run_as_admin) {
    if (path.empty()) return false;

    // Refresh current process PATH from Windows registry before launching so child apps
    // always inherit updated PATH entries (avoiding stale PATH like Wox #4774).
    HANDLE token = nullptr;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        LPVOID env_block = nullptr;
        if (CreateEnvironmentBlock(&env_block, token, FALSE) && env_block) {
            const wchar_t* p = static_cast<const wchar_t*>(env_block);
            while (*p) {
                const std::wstring entry(p);
                const size_t eq = entry.find(L'=');
                if (eq != std::wstring::npos && eq > 0) {
                    const std::wstring name = entry.substr(0, eq);
                    if (_wcsicmp(name.c_str(), L"PATH") == 0) {
                        SetEnvironmentVariableW(L"PATH", entry.substr(eq + 1).c_str());
                        break;
                    }
                }
                p += entry.size() + 1;
            }
            DestroyEnvironmentBlock(env_block);
        }
        CloseHandle(token);
    }

    const HRESULT hr_co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    AllowSetForegroundWindow(ASFW_ANY);
    const std::wstring work_dir = core::ParentDirectoryPath(path);
    const std::wstring low_p = ToLowerWide(path);
    auto run_sei = [&](bool as_admin) -> bool {
        std::wstring tf = path;
        std::wstring tp;
        if (as_admin && low_p.size() > 4 && low_p.substr(low_p.size() - 4) == L".msi") {
            tf = L"msiexec.exe";
            tp = L"/i \"" + path + L"\"";
        }
        SHELLEXECUTEINFOW sei{};
        sei.cbSize = sizeof(sei);
        // Never set SEE_MASK_FLAG_NO_UI: allow SmartScreen, Attachment Services, and UAC prompts to show!
        sei.fMask = 0x00004000u /* SEE_MASK_UNICODE */ | 0x00000100u /* SEE_MASK_NOASYNC */;
        sei.lpVerb = as_admin ? L"runas" : nullptr;
        sei.lpFile = tf.c_str();
        sei.lpParameters = tp.empty() ? nullptr : tp.c_str();
        sei.lpDirectory = work_dir.empty() ? nullptr : work_dir.c_str();
        sei.nShow = SW_SHOWNORMAL;
        SetLastError(0);
        return ShellExecuteExW(&sei) != FALSE;
    };
    bool ok = run_sei(run_as_admin);
    if (!ok && !run_as_admin && GetLastError() == ERROR_ELEVATION_REQUIRED) {
        ok = run_sei(true);
    }
    if (SUCCEEDED(hr_co)) CoUninitialize();
    return ok;
}

bool IsBlinkSetAsDefaultFileManager() {
    HKEY hk = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\Classes\Folder\shell\open\command",
                      0, KEY_READ, &hk) != ERROR_SUCCESS) {
        return false;
    }
    wchar_t val[MAX_PATH * 4]{};
    DWORD bytes = sizeof(val);
    DWORD type = 0;
    const LONG rc = RegQueryValueExW(hk, nullptr, nullptr, &type, reinterpret_cast<BYTE*>(val), &bytes);
    RegCloseKey(hk);
    if (rc != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ)) return false;
    const std::wstring lower = ToLowerWide(val);
    return lower.find(L"blink.exe") != std::wstring::npos;
}

void OpenSystemDefaultFileManager(const std::wstring& search_query) {
    if (search_query.empty()) {
        ShellExecuteW(nullptr, L"open", L"explorer.exe", nullptr, nullptr, SW_SHOWNORMAL);
        return;
    }
    // Percent-encode query for search-ms: protocol so Windows Explorer opens search directly
    const std::string utf8 = WideToUtf8(search_query);
    std::wstring enc;
    for (unsigned char c : utf8) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            enc.push_back(static_cast<wchar_t>(c));
        } else {
            wchar_t hex[8]{};
            swprintf_s(hex, L"%%%02X", static_cast<unsigned int>(c));
            enc += hex;
        }
    }
    const std::wstring uri = L"search-ms:displayname=" + enc + L"&crumb=System.Generic.String%3A" + enc;
    ShellExecuteW(nullptr, L"open", uri.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

std::wstring FindInstalledBlinkExe() {
    wchar_t self[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, self, MAX_PATH) > 0) {
        const std::wstring dir = core::ParentDirectoryPath(self);
        const std::wstring sibling = core::JoinPath(dir, L"Blink.exe");
        if (GetFileAttributesW(sibling.c_str()) != INVALID_FILE_ATTRIBUTES) {
            return sibling;
        }
    }
    wchar_t local[MAX_PATH]{};
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, SHGFP_TYPE_CURRENT, local))) {
        const std::wstring candidate = core::JoinPath(core::JoinPath(local, L"BlinkV2"), L"Blink.exe");
        if (GetFileAttributesW(candidate.c_str()) != INVALID_FILE_ATTRIBUTES) {
            return candidate;
        }
    }
    return {};
}

void RevealInFileManagerFallback(const std::wstring& target_path) {
    if (target_path.empty()) return;
    if (IsBlinkSetAsDefaultFileManager()) {
        const std::wstring blink_exe = FindInstalledBlinkExe();
        if (!blink_exe.empty()) {
            const std::wstring params = L"--new-window --select \"" + target_path + L"\"";
            ShellExecuteW(nullptr, L"open", blink_exe.c_str(), params.c_str(), nullptr, SW_SHOWNORMAL);
            return;
        }
    }
    const std::wstring params = L"/select,\"" + target_path + L"\"";
    ShellExecuteW(nullptr, L"open", L"explorer.exe", params.c_str(), nullptr, SW_SHOWNORMAL);
}

} // namespace blink::quicksearch

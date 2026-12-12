#include "Blink/FileOps/ShellLauncher.h"
#include "Blink/Core/FileBrowser.h"

#include <algorithm>
#include <cstring>
#include <cwctype>
#include <mutex>
#include <objbase.h>
#include <shellapi.h>

#ifndef SEE_MASK_NOASYNC
#define SEE_MASK_NOASYNC 0x00000100
#endif
#ifndef SEE_MASK_UNICODE
#define SEE_MASK_UNICODE 0x00004000
#endif
#ifndef SEE_MASK_INVOKEIDLIST
#define SEE_MASK_INVOKEIDLIST 0x0000000c
#endif
#include <unordered_map>

namespace blink::ops {

namespace {

std::wstring ExtractCleanLowerExt(const std::wstring& path_or_ext) {
    if (path_or_ext.empty()) return {};
    std::wstring s = core::ToLowerFast(path_or_ext);
    while (!s.empty() && (s.back() == L' ' || s.back() == L'\t')) s.pop_back();
    if (s.empty()) return {};

    // Direct extension token like ".exe" or "exe"
    if (s.find(L'\\') == std::wstring::npos && s.find(L'/') == std::wstring::npos) {
        const size_t dot = s.find_last_of(L'.');
        if (dot == 0) return s.substr(1);
        if (dot == std::wstring::npos) return s;
    }

    const size_t sep = s.find_last_of(L"\\/");
    const size_t dot = s.find_last_of(L'.');
    if (dot == std::wstring::npos || (sep != std::wstring::npos && dot < sep) || dot + 1 >= s.size()) {
        return {};
    }
    return s.substr(dot + 1);
}

std::wstring LeafFileName(const std::wstring& path) {
    const size_t sep = path.find_last_of(L"\\/");
    return (sep != std::wstring::npos && sep + 1 < path.size()) ? path.substr(sep + 1) : path;
}

std::wstring FormatWin32ErrorBrief(DWORD err) {
    if (err == 0) return {};
    wchar_t* msg_buf = nullptr;
    const DWORD len = FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, err, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
        reinterpret_cast<LPWSTR>(&msg_buf), 0, nullptr);
    std::wstring out;
    if (len > 0 && msg_buf) {
        out.assign(msg_buf, len);
        while (!out.empty() && (out.back() == L'\r' || out.back() == L'\n' || out.back() == L' ')) {
            out.pop_back();
        }
    }
    if (msg_buf) LocalFree(msg_buf);
    if (out.empty()) {
        out = L"错误代码 " + std::to_wstring(err);
    }
    return out;
}

bool BufferContainsRequireAdmin(const char* data, size_t len) noexcept {
    if (!data || len == 0) return false;
    const size_t capped = std::min<size_t>(len, 131072);
    std::string low;
    low.reserve(capped);
    for (size_t i = 0; i < capped; ++i) {
        const unsigned char c = static_cast<unsigned char>(data[i]);
        if (c == 0) continue; // Tolerate UTF-16LE manifests as well as UTF-8
        low.push_back(static_cast<char>((c >= 'A' && c <= 'Z') ? (c - 'A' + 'a') : c));
    }
    return low.find("requireadministrator") != std::string::npos;
}

struct ManifestEnumCtx {
    bool requires_admin = false;
};

BOOL CALLBACK EnumManifestLangProc(HMODULE hmod, LPCWSTR type, LPCWSTR name, WORD lang, LONG_PTR lparam) {
    auto* ctx = reinterpret_cast<ManifestEnumCtx*>(lparam);
    if (!ctx) return FALSE;
    HRSRC hrsrc = FindResourceExW(hmod, type, name, lang);
    if (!hrsrc) return TRUE;
    const DWORD sz = SizeofResource(hmod, hrsrc);
    if (sz == 0) return TRUE;
    HGLOBAL hg = LoadResource(hmod, hrsrc);
    if (!hg) return TRUE;
    const void* ptr = LockResource(hg);
    if (ptr && BufferContainsRequireAdmin(static_cast<const char*>(ptr), sz)) {
        ctx->requires_admin = true;
        return FALSE;
    }
    return TRUE;
}

BOOL CALLBACK EnumManifestResProc(HMODULE hmod, LPCWSTR type, LPWSTR name, LONG_PTR lparam) {
    auto* ctx = reinterpret_cast<ManifestEnumCtx*>(lparam);
    if (!ctx) return FALSE;
    EnumResourceLanguagesW(hmod, type, name, EnumManifestLangProc, lparam);
    return ctx->requires_admin ? FALSE : TRUE;
}

std::mutex g_inflight_mu;
std::unordered_map<std::wstring, uint64_t> g_inflight_launches;

} // namespace

bool CanRunAsAdminExtension(const std::wstring& path_or_ext) noexcept {
    const std::wstring ext = ExtractCleanLowerExt(path_or_ext);
    return ext == L"exe" || ext == L"msi" || ext == L"bat" || ext == L"cmd" ||
           ext == L"ps1" || ext == L"msc" || ext == L"lnk" || ext == L"reg" ||
           ext == L"com";
}

bool DoesExecutableRequireElevation(const std::wstring& file_path) noexcept {
    if (file_path.empty()) return false;
    const std::wstring ext = ExtractCleanLowerExt(file_path);
    if (ext == L"msc") return true;

    if (ext == L"lnk") {
        // MS-SHLLINK ShellLinkHeader: 76 bytes, HeaderSize == 0x4C, LinkFlags at offset 0x14,
        // HasRunAsUser (SLDF_RUNAS_USER) == 0x00002000.
        HANDLE hf = CreateFileW(file_path.c_str(), GENERIC_READ,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hf == INVALID_HANDLE_VALUE) return false;
        uint8_t hdr[76]{};
        DWORD got = 0;
        const BOOL r_ok = ReadFile(hf, hdr, sizeof(hdr), &got, nullptr);
        CloseHandle(hf);
        if (!r_ok || got < 24) return false;
        uint32_t hdr_size = 0, link_flags = 0;
        std::memcpy(&hdr_size, hdr, 4);
        std::memcpy(&link_flags, hdr + 0x14, 4);
        return (hdr_size == 0x0000004Cu) && ((link_flags & 0x00002000u) != 0u);
    }

    if (ext != L"exe" && ext != L"com") return false;

    HMODULE hmod = LoadLibraryExW(
        file_path.c_str(), nullptr,
        LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_IMAGE_RESOURCE);
    if (!hmod) {
        hmod = LoadLibraryExW(file_path.c_str(), nullptr, LOAD_LIBRARY_AS_DATAFILE);
    }
    if (!hmod) return false;

    ManifestEnumCtx ctx{};
    // Check standard manifest IDs 1..3 first before enumerating
    for (int id = 1; id <= 3 && !ctx.requires_admin; ++id) {
        HRSRC hrsrc = FindResourceW(hmod, MAKEINTRESOURCEW(id), RT_MANIFEST);
        if (!hrsrc) continue;
        const DWORD sz = SizeofResource(hmod, hrsrc);
        HGLOBAL hg = sz > 0 ? LoadResource(hmod, hrsrc) : nullptr;
        const void* ptr = hg ? LockResource(hg) : nullptr;
        if (ptr && BufferContainsRequireAdmin(static_cast<const char*>(ptr), sz)) {
            ctx.requires_admin = true;
        }
    }
    if (!ctx.requires_admin) {
        EnumResourceNamesW(hmod, RT_MANIFEST, EnumManifestResProc, reinterpret_cast<LONG_PTR>(&ctx));
    }

    FreeLibrary(hmod);
    return ctx.requires_admin;
}

void BuildAdminLaunchTarget(const std::wstring& file_path,
                            std::wstring& out_target_file,
                            std::wstring& out_parameters) {
    const std::wstring ext = ExtractCleanLowerExt(file_path);
    if (ext == L"msi") {
        out_target_file = L"msiexec.exe";
        out_parameters = L"/i \"" + file_path + L"\"";
        return;
    }
    if (ext == L"ps1") {
        out_target_file = L"powershell.exe";
        out_parameters = L"-NoExit -ExecutionPolicy Bypass -File \"" + file_path + L"\"";
        return;
    }
    if (ext == L"reg") {
        out_target_file = L"regedit.exe";
        out_parameters = L"\"" + file_path + L"\"";
        return;
    }
    out_target_file = file_path;
    out_parameters.clear();
}

ShellLaunchOutcome ExecuteShellLaunchSync(HWND owner_hwnd,
                                          const std::wstring& file_path,
                                          const std::wstring& working_dir,
                                          bool force_runas) {
    ShellLaunchOutcome out;
    if (file_path.empty()) {
        out.win32_error = ERROR_INVALID_PARAMETER;
        out.message = L"文件路径为空";
        return out;
    }

    // CRITICAL: ShellExecuteExW invokes STA COM components (IAttachmentExecute for browser-downloaded
    // Zone.Identifier installers, Win11 SmartScreen IInitializeWithWindow, and AppInfo UAC elevation).
    // Guarantee COM STA is initialized on the calling thread!
    const HRESULT hr_co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    struct CoGuard {
        HRESULT hr;
        ~CoGuard() { if (SUCCEEDED(hr)) CoUninitialize(); }
    } co_guard{hr_co};

    AllowSetForegroundWindow(ASFW_ANY);

    const std::wstring eff_dir = working_dir.empty()
        ? core::ParentDirectoryPath(file_path)
        : working_dir;

    auto invoke_sei = [&](const wchar_t* verb,
                          const std::wstring& target_f,
                          const std::wstring& target_p,
                          ULONG extra_mask) -> DWORD {
        SHELLEXECUTEINFOW sei{};
        sei.cbSize = sizeof(sei);
        // NOTE: Never set SEE_MASK_FLAG_NO_UI! Setting SEE_MASK_FLAG_NO_UI causes Windows SmartScreen,
        // Attachment Execution Services ("打开文件 - 安全警告"), and UAC prompts to fail silently!
        sei.fMask = SEE_MASK_UNICODE | SEE_MASK_NOASYNC | extra_mask;
        sei.hwnd = (owner_hwnd && IsWindow(owner_hwnd)) ? owner_hwnd : nullptr;
        sei.lpVerb = verb;
        sei.lpFile = target_f.c_str();
        sei.lpParameters = target_p.empty() ? nullptr : target_p.c_str();
        sei.lpDirectory = eff_dir.empty() ? nullptr : eff_dir.c_str();
        sei.nShow = SW_SHOWNORMAL;

        SetLastError(0);
        if (ShellExecuteExW(&sei)) {
            return 0;
        }
        const DWORD err = GetLastError();
        return (err != 0) ? err : ERROR_GEN_FAILURE;
    };

    if (force_runas) {
        std::wstring adm_file, adm_params;
        BuildAdminLaunchTarget(file_path, adm_file, adm_params);
        const DWORD err = invoke_sei(L"runas", adm_file, adm_params, 0);
        if (err == 0) {
            out.ok = true;
            return out;
        }
        out.win32_error = err;
        if (err == ERROR_CANCELLED) {
            out.user_cancelled = true;
            out.message = L"已取消管理员权限授权：" + LeafFileName(file_path);
        } else {
            out.message = L"无法以管理员身份启动 " + LeafFileName(file_path) + L"：" + FormatWin32ErrorBrief(err);
        }
        return out;
    }

    // Step 1: Standard Explorer default verb invocation on STA thread
    DWORD err = invoke_sei(nullptr, file_path, L"", 0);
    if (err == 0) {
        out.ok = true;
        return out;
    }
    if (err == ERROR_CANCELLED) {
        out.user_cancelled = true;
        out.win32_error = err;
        out.message = L"已取消启动：" + LeafFileName(file_path);
        return out;
    }

    // Step 2: Automatic UAC "runas" retry when CreateProcess / custom exefile association returned
    // ERROR_ELEVATION_REQUIRED (740) OR the PE RT_MANIFEST / .lnk explicitly requires elevation!
    if (err == ERROR_ELEVATION_REQUIRED ||
        (CanRunAsAdminExtension(file_path) && DoesExecutableRequireElevation(file_path))) {
        std::wstring adm_file, adm_params;
        BuildAdminLaunchTarget(file_path, adm_file, adm_params);
        const DWORD adm_err = invoke_sei(L"runas", adm_file, adm_params, 0);
        out.retried_runas = true;
        if (adm_err == 0) {
            out.ok = true;
            return out;
        }
        err = adm_err;
        if (err == ERROR_CANCELLED) {
            out.user_cancelled = true;
            out.win32_error = err;
            out.message = L"已取消管理员权限授权：" + LeafFileName(file_path);
            return out;
        }
    }

    // Step 3: Extensionless or unassociated file -> invoke system "Open With" dialog ("openas")
    if (err == ERROR_NO_ASSOCIATION) {
        const DWORD oa_err = invoke_sei(L"openas", file_path, L"", SEE_MASK_INVOKEIDLIST);
        if (oa_err == 0) {
            out.ok = true;
            return out;
        }
        if (oa_err == ERROR_CANCELLED) {
            out.user_cancelled = true;
            out.win32_error = oa_err;
            return out;
        }
    }

    out.win32_error = err;
    out.message = L"无法打开 " + LeafFileName(file_path) + L"：" + FormatWin32ErrorBrief(err);
    return out;
}

bool TryAcquireSingleFlightLaunch(const std::wstring& file_path, uint64_t cooldown_ms) {
    const std::wstring key = core::ToLowerFast(core::NormalizeDirectoryPath(file_path));
    if (key.empty()) return true;
    const uint64_t now = GetTickCount64();
    std::lock_guard<std::mutex> lk(g_inflight_mu);
    auto it = g_inflight_launches.find(key);
    if (it != g_inflight_launches.end() && now >= it->second && (now - it->second) < cooldown_ms) {
        return false;
    }
    g_inflight_launches[key] = now;
    return true;
}

void ReleaseSingleFlightLaunch(const std::wstring& file_path) {
    const std::wstring key = core::ToLowerFast(core::NormalizeDirectoryPath(file_path));
    if (key.empty()) return;
    std::lock_guard<std::mutex> lk(g_inflight_mu);
    g_inflight_launches.erase(key);
}

} // namespace blink::ops

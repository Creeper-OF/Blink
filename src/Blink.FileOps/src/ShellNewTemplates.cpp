#include "Blink/FileOps/ShellNewTemplates.h"
#include "Blink/Core/FileBrowser.h"

#include <shellapi.h>
#include <shlobj.h>
#include <windows.h>

#include <algorithm>
#include <cstring>
#include <mutex>
#include <unordered_set>

namespace blink::ops {

namespace {

bool ExtractSmallIconBgra(HICON hicon, int& out_w, int& out_h, std::vector<uint8_t>& out_bgra) {
    out_w = 0;
    out_h = 0;
    out_bgra.clear();
    if (!hicon) return false;

    constexpr int kSize = 16;
    HDC screen_dc = GetDC(nullptr);
    HDC mem_dc = CreateCompatibleDC(screen_dc);
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = kSize;
    bmi.bmiHeader.biHeight = -kSize; // Top-down
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HBITMAP dib = CreateDIBSection(mem_dc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (screen_dc) ReleaseDC(nullptr, screen_dc);
    if (!dib || !bits) {
        if (dib) DeleteObject(dib);
        if (mem_dc) DeleteDC(mem_dc);
        return false;
    }

    std::memset(bits, 0, kSize * kSize * 4);
    HGDIOBJ old_bmp = SelectObject(mem_dc, dib);
    DrawIconEx(mem_dc, 0, 0, hicon, kSize, kSize, 0, nullptr, DI_NORMAL);
    SelectObject(mem_dc, old_bmp);

    out_w = kSize;
    out_h = kSize;
    out_bgra.resize(kSize * kSize * 4);
    const auto* src = static_cast<const uint8_t*>(bits);
    bool any_alpha = false;
    for (int i = 0; i < kSize * kSize; ++i) {
        if (src[i * 4 + 3] != 0) { any_alpha = true; break; }
    }
    for (int i = 0; i < kSize * kSize; ++i) {
        uint8_t b = src[i * 4 + 0];
        uint8_t g = src[i * 4 + 1];
        uint8_t r = src[i * 4 + 2];
        uint8_t a = any_alpha ? src[i * 4 + 3] : ((b || g || r) ? 255 : 0);
        // Premultiply for Direct2D
        out_bgra[i * 4 + 0] = static_cast<uint8_t>((static_cast<uint32_t>(b) * a + 127u) / 255u);
        out_bgra[i * 4 + 1] = static_cast<uint8_t>((static_cast<uint32_t>(g) * a + 127u) / 255u);
        out_bgra[i * 4 + 2] = static_cast<uint8_t>((static_cast<uint32_t>(r) * a + 127u) / 255u);
        out_bgra[i * 4 + 3] = a;
    }

    DeleteObject(dib);
    DeleteDC(mem_dc);
    return true;
}

void PopulateTypeLabelAndIcon(ShellNewTemplate& tpl) {
    const std::wstring dummy = L"sample" + tpl.ext;
    SHFILEINFOW sfi{};
    if (SHGetFileInfoW(dummy.c_str(), FILE_ATTRIBUTE_NORMAL, &sfi, sizeof(sfi),
                       SHGFI_TYPENAME | SHGFI_ICON | SHGFI_SMALLICON | SHGFI_USEFILEATTRIBUTES)) {
        if (tpl.label.empty()) {
            std::wstring tname = sfi.szTypeName;
            if (tname.empty()) {
                tname = tpl.ext.substr(1) + L" 文件";
            }
            tpl.default_stem = L"新建 " + tname;
            // Remove characters illegal in filenames from default_stem
            for (auto& ch : tpl.default_stem) {
                if (ch == L'\\' || ch == L'/' || ch == L':' || ch == L'*' ||
                    ch == L'?' || ch == L'"' || ch == L'<' || ch == L'>' || ch == L'|') {
                    ch = L' ';
                }
            }
            tpl.label = tname + L" (" + tpl.ext + L")";
        }
        if (sfi.hIcon) {
            ExtractSmallIconBgra(sfi.hIcon, tpl.icon_w, tpl.icon_h, tpl.icon_bgra);
            DestroyIcon(sfi.hIcon);
        }
    }
    if (tpl.label.empty()) {
        tpl.default_stem = L"新建 " + tpl.ext.substr(1) + L" 文件";
        tpl.label = tpl.ext.substr(1) + L" 文件 (" + tpl.ext + L")";
    }
}

std::wstring ReadRegStringValue(HKEY hk, const wchar_t* val_name) {
    DWORD type = 0;
    DWORD cb = 0;
    if (RegQueryValueExW(hk, val_name, nullptr, &type, nullptr, &cb) != ERROR_SUCCESS || cb == 0) {
        return {};
    }
    if (type != REG_SZ && type != REG_EXPAND_SZ) return {};
    std::wstring raw(cb / sizeof(wchar_t) + 1, L'\0');
    if (RegQueryValueExW(hk, val_name, nullptr, &type, reinterpret_cast<LPBYTE>(raw.data()), &cb) != ERROR_SUCCESS) {
        return {};
    }
    const size_t nul = raw.find(L'\0');
    if (nul != std::wstring::npos) raw.resize(nul);
    if (type == REG_EXPAND_SZ && !raw.empty()) {
        wchar_t exp[MAX_PATH * 4]{};
        const DWORD n = ExpandEnvironmentStringsW(raw.c_str(), exp, static_cast<DWORD>(std::size(exp)));
        if (n > 0 && n < std::size(exp)) return exp;
    }
    return raw;
}

std::wstring ResolveShellNewTemplateFile(const std::wstring& raw_file_name, const std::wstring& prog_id) {
    if (raw_file_name.empty()) return {};
    if (raw_file_name.find(L'\\') != std::wstring::npos || raw_file_name.find(L':') != std::wstring::npos) {
        if (GetFileAttributesW(raw_file_name.c_str()) != INVALID_FILE_ATTRIBUTES) {
            return raw_file_name;
        }
    }

    std::vector<std::wstring> search_dirs;
    auto add_known = [&](int csidl) {
        wchar_t p[MAX_PATH]{};
        if (SUCCEEDED(SHGetFolderPathW(nullptr, csidl, nullptr, SHGFP_TYPE_CURRENT, p)) && p[0]) {
            search_dirs.emplace_back(p);
        }
    };
    add_known(CSIDL_TEMPLATES);
    add_known(CSIDL_COMMON_TEMPLATES);

    wchar_t win_dir[MAX_PATH]{};
    if (GetWindowsDirectoryW(win_dir, MAX_PATH) > 0) {
        search_dirs.push_back(core::JoinPath(win_dir, L"ShellNew"));
    }

    // Check application directory of ProgID\shell\open\command (used by WPS / LibreOffice / Office ClickToRun)
    if (!prog_id.empty()) {
        HKEY hk_cmd = nullptr;
        const std::wstring cmd_sub = prog_id + L"\\shell\\open\\command";
        if (RegOpenKeyExW(HKEY_CLASSES_ROOT, cmd_sub.c_str(), 0, KEY_READ, &hk_cmd) == ERROR_SUCCESS) {
            std::wstring cmd = ReadRegStringValue(hk_cmd, nullptr);
            RegCloseKey(hk_cmd);
            if (!cmd.empty()) {
                if (cmd.front() == L'"') {
                    const size_t q2 = cmd.find(L'"', 1);
                    if (q2 != std::wstring::npos) cmd = cmd.substr(1, q2 - 1);
                } else {
                    const size_t sp = cmd.find(L' ');
                    if (sp != std::wstring::npos) cmd.resize(sp);
                }
                const std::wstring app_dir = core::ParentDirectoryPath(cmd);
                if (!app_dir.empty()) {
                    search_dirs.push_back(core::JoinPath(app_dir, L"ShellNew"));
                    const std::wstring up_dir = core::ParentDirectoryPath(app_dir);
                    if (!up_dir.empty()) {
                        search_dirs.push_back(core::JoinPath(up_dir, L"ShellNew"));
                    }
                }
            }
        }
    }

    for (const auto& dir : search_dirs) {
        const std::wstring cand = core::JoinPath(dir, raw_file_name);
        const DWORD attr = GetFileAttributesW(cand.c_str());
        if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            return cand;
        }
    }
    return {};
}

bool TryParseShellNewKey(HKEY hk_sn, const std::wstring& ext_low, const std::wstring& prog_id, ShellNewTemplate& out_tpl) {
    // Skip Command-only ShellNew handlers (such as .lnk shortcut wizard or .library-ms)
    DWORD type = 0;
    DWORD cb = 0;
    const bool has_null = (RegQueryValueExW(hk_sn, L"NullFile", nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS);

    if (RegQueryValueExW(hk_sn, L"Data", nullptr, &type, nullptr, &cb) == ERROR_SUCCESS && cb > 0 && cb <= 1024 * 1024) {
        std::vector<uint8_t> bytes(cb);
        if (RegQueryValueExW(hk_sn, L"Data", nullptr, &type, bytes.data(), &cb) == ERROR_SUCCESS) {
            if (type == REG_SZ || type == REG_EXPAND_SZ) {
                while (!bytes.empty() && bytes.back() == 0) bytes.pop_back();
            }
            out_tpl.ext = ext_low;
            out_tpl.kind = ShellNewKind::DataBytes;
            out_tpl.data_bytes = std::move(bytes);
            return true;
        }
    }

    const std::wstring fname = ReadRegStringValue(hk_sn, L"FileName");
    if (!fname.empty()) {
        const std::wstring resolved = ResolveShellNewTemplateFile(fname, prog_id);
        if (!resolved.empty()) {
            out_tpl.ext = ext_low;
            out_tpl.kind = ShellNewKind::TemplateFile;
            out_tpl.template_path = resolved;
            return true;
        }
    }

    if (has_null) {
        out_tpl.ext = ext_low;
        out_tpl.kind = ShellNewKind::NullFile;
        return true;
    }
    return false;
}

std::wstring UniqueTemplateDestPath(const std::wstring& parent_dir, const std::wstring& stem, const std::wstring& ext) {
    std::wstring candidate = core::JoinPath(parent_dir, stem + ext);
    if (GetFileAttributesW(candidate.c_str()) == INVALID_FILE_ATTRIBUTES) {
        return candidate;
    }
    for (int i = 2; i < 10000; ++i) {
        candidate = core::JoinPath(parent_dir, stem + L" (" + std::to_wstring(i) + L")" + ext);
        if (GetFileAttributesW(candidate.c_str()) == INVALID_FILE_ATTRIBUTES) {
            return candidate;
        }
    }
    return candidate;
}

std::vector<ShellNewTemplate> ScanSystemShellNewTemplates() {
    std::vector<ShellNewTemplate> list;
    std::unordered_set<std::wstring> seen_exts;

    // 1. Always-present core built-in templates (.txt, .md, .zip)
    {
        ShellNewTemplate txt;
        txt.ext = L".txt";
        txt.label = L"文本文档 (.txt)";
        txt.default_stem = L"新建文本文档";
        txt.kind = ShellNewKind::NullFile;
        PopulateTypeLabelAndIcon(txt);
        list.push_back(std::move(txt));
        seen_exts.insert(L".txt");
    }
    {
        ShellNewTemplate md;
        md.ext = L".md";
        md.label = L"Markdown 文档 (.md)";
        md.default_stem = L"新建 Markdown 文档";
        md.kind = ShellNewKind::NullFile;
        PopulateTypeLabelAndIcon(md);
        list.push_back(std::move(md));
        seen_exts.insert(L".md");
    }
    {
        // Valid 22-byte empty PKZIP End of Central Directory record
        static constexpr uint8_t kEmptyZipEocd[22] = {
            0x50, 0x4B, 0x05, 0x06, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0
        };
        ShellNewTemplate zp;
        zp.ext = L".zip";
        zp.label = L"ZIP 压缩包 (.zip)";
        zp.default_stem = L"新建 ZIP 压缩包";
        zp.kind = ShellNewKind::DataBytes;
        zp.data_bytes.assign(std::begin(kEmptyZipEocd), std::end(kEmptyZipEocd));
        PopulateTypeLabelAndIcon(zp);
        list.push_back(std::move(zp));
        seen_exts.insert(L".zip");
    }

    // Skip wizard/virtual extensions that aren't real standalone user documents
    static const std::unordered_set<std::wstring> kSkipExts = {
        L".lnk", L".url", L".library-ms", L".searchconnector-ms", L".contact", L".briefcase", L".bfc"
    };

    std::vector<ShellNewTemplate> sys_list;
    wchar_t subkey_buf[256]{};
    for (DWORD idx = 0;; ++idx) {
        DWORD cch = static_cast<DWORD>(std::size(subkey_buf));
        const LONG rc = RegEnumKeyExW(HKEY_CLASSES_ROOT, idx, subkey_buf, &cch, nullptr, nullptr, nullptr, nullptr);
        if (rc == ERROR_NO_MORE_ITEMS) break;
        if (rc != ERROR_SUCCESS || cch < 2 || subkey_buf[0] != L'.') continue;

        const std::wstring ext_raw(subkey_buf, cch);
        const std::wstring ext_low = core::ToLowerFast(ext_raw);
        if (seen_exts.count(ext_low) || kSkipExts.count(ext_low)) continue;

        HKEY hk_ext = nullptr;
        if (RegOpenKeyExW(HKEY_CLASSES_ROOT, ext_raw.c_str(), 0, KEY_READ, &hk_ext) != ERROR_SUCCESS) {
            continue;
        }
        const std::wstring prog_id = ReadRegStringValue(hk_ext, nullptr);

        ShellNewTemplate found;
        bool ok = false;

        // Pattern A: HKCR\.<ext>\ShellNew
        HKEY hk_sn = nullptr;
        if (RegOpenKeyExW(hk_ext, L"ShellNew", 0, KEY_READ, &hk_sn) == ERROR_SUCCESS) {
            ok = TryParseShellNewKey(hk_sn, ext_low, prog_id, found);
            RegCloseKey(hk_sn);
        }
        // Pattern B: HKCR\.<ext>\<ProgID>\ShellNew
        if (!ok && !prog_id.empty()) {
            const std::wstring nested = prog_id + L"\\ShellNew";
            if (RegOpenKeyExW(hk_ext, nested.c_str(), 0, KEY_READ, &hk_sn) == ERROR_SUCCESS) {
                ok = TryParseShellNewKey(hk_sn, ext_low, prog_id, found);
                RegCloseKey(hk_sn);
            }
        }
        // Pattern C: HKCR\<ProgID>\ShellNew
        if (!ok && !prog_id.empty()) {
            const std::wstring top_sn = prog_id + L"\\ShellNew";
            if (RegOpenKeyExW(HKEY_CLASSES_ROOT, top_sn.c_str(), 0, KEY_READ, &hk_sn) == ERROR_SUCCESS) {
                ok = TryParseShellNewKey(hk_sn, ext_low, prog_id, found);
                RegCloseKey(hk_sn);
            }
        }
        RegCloseKey(hk_ext);

        if (ok) {
            seen_exts.insert(ext_low);
            PopulateTypeLabelAndIcon(found);
            sys_list.push_back(std::move(found));
            if (sys_list.size() >= 18) break; // Cap submenu height so it always stays crisp & scannable
        }
    }

    // Prioritize high-frequency Office & creative formats at the top of system templates
    auto priority_of = [](const std::wstring& ext) -> int {
        if (ext == L".docx" || ext == L".doc") return 0;
        if (ext == L".xlsx" || ext == L".xls") return 1;
        if (ext == L".pptx" || ext == L".ppt") return 2;
        if (ext == L".rtf") return 3;
        if (ext == L".bmp" || ext == L".png") return 4;
        return 10;
    };
    std::stable_sort(sys_list.begin(), sys_list.end(), [&](const ShellNewTemplate& a, const ShellNewTemplate& b) {
        const int pa = priority_of(a.ext);
        const int pb = priority_of(b.ext);
        if (pa != pb) return pa < pb;
        return a.label < b.label;
    });

    for (auto& it : sys_list) list.push_back(std::move(it));
    return list;
}

} // namespace

const std::vector<ShellNewTemplate>& GetCachedShellNewTemplates(bool force_refresh) {
    static std::mutex s_mu;
    static std::vector<ShellNewTemplate> s_cache;
    static bool s_loaded = false;
    std::lock_guard<std::mutex> lk(s_mu);
    if (!s_loaded || force_refresh) {
        s_cache = ScanSystemShellNewTemplates();
        s_loaded = true;
    }
    return s_cache;
}

OpResult CreateFileFromShellNew(const std::wstring& parent_dir, const ShellNewTemplate& tpl) {
    OpResult res;
    const std::wstring norm_dir = core::NormalizeDirectoryPath(parent_dir);
    if (norm_dir.empty() || tpl.ext.empty()) {
        res.message = L"无效的目标目录或文件模板";
        return res;
    }
    const std::wstring stem = tpl.default_stem.empty() ? L"新建文件" : tpl.default_stem;
    const std::wstring dest = UniqueTemplateDestPath(norm_dir, stem, tpl.ext);

    if (tpl.kind == ShellNewKind::TemplateFile && !tpl.template_path.empty()) {
        if (CopyFileW(tpl.template_path.c_str(), dest.c_str(), TRUE)) {
            // Ensure copied template is writable (some system ShellNew templates are read-only)
            const DWORD attrs = GetFileAttributesW(dest.c_str());
            if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_READONLY) != 0) {
                SetFileAttributesW(dest.c_str(), attrs & ~FILE_ATTRIBUTE_READONLY);
            }
            res.ok = true;
            res.created_or_target_path = dest;
            res.message = L"已新建 " + tpl.label;
            return res;
        }
    }

    HANDLE h = CreateFileW(dest.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                           CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        res.win32_error = GetLastError();
        res.message = L"新建文件失败";
        return res;
    }

    bool write_ok = true;
    if (tpl.kind == ShellNewKind::DataBytes && !tpl.data_bytes.empty()) {
        DWORD written = 0;
        write_ok = WriteFile(h, tpl.data_bytes.data(), static_cast<DWORD>(tpl.data_bytes.size()), &written, nullptr) != FALSE &&
                   written == tpl.data_bytes.size();
    }
    CloseHandle(h);

    if (!write_ok) {
        DeleteFileW(dest.c_str());
        res.message = L"写入新建文件模板数据失败";
        return res;
    }
    res.ok = true;
    res.created_or_target_path = dest;
    res.message = L"已新建 " + tpl.label;
    return res;
}

} // namespace blink::ops

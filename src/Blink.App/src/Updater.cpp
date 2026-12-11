#include "Updater.h"
#include "Blink/UI/DCompHost.h"

#include <bcrypt.h>
#include <dwmapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <wrl/client.h>
#include <winhttp.h>
#include <windowsx.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

#pragma comment(lib, "bcrypt.lib")

namespace blink::app {

namespace {

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::wstring StripLeadingV(std::wstring v) {
    while (!v.empty() && (v.front() == L'v' || v.front() == L'V' || v.front() == L' ')) {
        v.erase(v.begin());
    }
    return v;
}

void ParseSemVer(const std::wstring& s, int out[3]) {
    out[0] = out[1] = out[2] = 0;
    const std::wstring clean = StripLeadingV(s);
    int part = 0;
    for (wchar_t ch : clean) {
        if (ch >= L'0' && ch <= L'9') {
            out[part] = out[part] * 10 + (ch - L'0');
        } else if (ch == L'.') {
            if (++part >= 3) break;
        } else {
            break;
        }
    }
}

// Minimal, zero-dependency JSON string field extractor (handles \" \\ \n \r \t \uXXXX).
bool ExtractJsonString(const std::string& json, const std::string& key, std::string& out, size_t start_pos = 0) {
    const std::string needle = "\"" + key + "\"";
    size_t pos = json.find(needle, start_pos);
    if (pos == std::string::npos) return false;
    pos = json.find(':', pos + needle.size());
    if (pos == std::string::npos) return false;
    ++pos;
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' || json[pos] == '\r' || json[pos] == '\n')) ++pos;
    if (pos >= json.size() || json[pos] != '"') return false;
    ++pos;
    std::string res;
    while (pos < json.size()) {
        const char c = json[pos++];
        if (c == '"') {
            out = std::move(res);
            return true;
        }
        if (c == '\\' && pos < json.size()) {
            const char e = json[pos++];
            switch (e) {
                case '"': res.push_back('"'); break;
                case '\\': res.push_back('\\'); break;
                case '/': res.push_back('/'); break;
                case 'n': res.push_back('\n'); break;
                case 'r': break;
                case 't': res.push_back('\t'); break;
                default: res.push_back(e); break;
            }
        } else {
            res.push_back(c);
        }
    }
    return false;
}

bool HttpGetText(const std::wstring& url, std::string& out_body, std::wstring& out_err) {
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256]{};
    wchar_t path[2048]{};
    uc.lpszHostName = host;
    uc.dwHostNameLength = static_cast<DWORD>(std::size(host));
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = static_cast<DWORD>(std::size(path));
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &uc)) {
        out_err = L"更新地址格式无效";
        return false;
    }
    const bool is_https = (uc.nScheme == INTERNET_SCHEME_HTTPS);

    HINTERNET hSess = WinHttpOpen(L"Blink-Updater/" BLINK_VERSION_WSTR, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                  WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSess) { out_err = L"初始化网络会话失败"; return false; }
    WinHttpSetTimeouts(hSess, 4000, 4000, 5000, 5000);
    DWORD redir = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
    WinHttpSetOption(hSess, WINHTTP_OPTION_REDIRECT_POLICY, &redir, sizeof(redir));

    HINTERNET hConn = WinHttpConnect(hSess, host, uc.nPort, 0);
    if (!hConn) { WinHttpCloseHandle(hSess); out_err = L"连接更新服务器失败"; return false; }

    HINTERNET hReq = WinHttpOpenRequest(hConn, L"GET", path[0] ? path : L"/", nullptr,
                                        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                        is_https ? WINHTTP_FLAG_SECURE : 0);
    if (!hReq) { WinHttpCloseHandle(hConn); WinHttpCloseHandle(hSess); out_err = L"创建更新请求失败"; return false; }

    WinHttpAddRequestHeaders(hReq, L"Accept: application/json\r\n", static_cast<DWORD>(-1), WINHTTP_ADDREQ_FLAG_ADD);

    bool ok = false;
    if (WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0, nullptr, 0, 0, 0) &&
        WinHttpReceiveResponse(hReq, nullptr)) {
        DWORD status = 0, st_sz = sizeof(status);
        WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status, &st_sz, WINHTTP_NO_HEADER_INDEX);
        if (status >= 200 && status < 300) {
            out_body.clear();
            char buf[8192];
            DWORD avail = 0;
            while (WinHttpQueryDataAvailable(hReq, &avail) && avail > 0) {
                DWORD got = 0;
                const DWORD want = std::min<DWORD>(avail, sizeof(buf));
                if (!WinHttpReadData(hReq, buf, want, &got) || got == 0) break;
                out_body.append(buf, got);
                if (out_body.size() > 512 * 1024) break;
            }
            ok = !out_body.empty();
        } else {
            out_err = L"更新服务器返回 HTTP " + std::to_wstring(status);
        }
    } else {
        out_err = L"无法连接更新服务器";
    }

    WinHttpCloseHandle(hReq);
    WinHttpCloseHandle(hConn);
    WinHttpCloseHandle(hSess);
    return ok;
}

bool ComputeFileSha256Hex(const std::wstring& path, std::wstring& out_hex) {
    HANDLE hf = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf == INVALID_HANDLE_VALUE) return false;

    BCRYPT_ALG_HANDLE hAlg = nullptr;
    BCRYPT_HASH_HANDLE hHash = nullptr;
    bool ok = false;
    if (BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_SHA256_ALGORITHM, nullptr, 0))) {
        DWORD obj_len = 0, cb = 0;
        if (BCRYPT_SUCCESS(BCryptGetProperty(hAlg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&obj_len), sizeof(obj_len), &cb, 0))) {
            std::vector<UCHAR> obj(obj_len);
            if (BCRYPT_SUCCESS(BCryptCreateHash(hAlg, &hHash, obj.data(), obj_len, nullptr, 0, 0))) {
                std::vector<UCHAR> buf(65536);
                DWORD got = 0;
                bool read_ok = true;
                while (ReadFile(hf, buf.data(), static_cast<DWORD>(buf.size()), &got, nullptr) && got > 0) {
                    if (!BCRYPT_SUCCESS(BCryptHashData(hHash, buf.data(), got, 0))) { read_ok = false; break; }
                }
                UCHAR digest[32]{};
                if (read_ok && BCRYPT_SUCCESS(BCryptFinishHash(hHash, digest, sizeof(digest), 0))) {
                    static constexpr wchar_t kHex[] = L"0123456789abcdef";
                    out_hex.clear();
                    out_hex.reserve(64);
                    for (UCHAR b : digest) {
                        out_hex.push_back(kHex[(b >> 4) & 0xF]);
                        out_hex.push_back(kHex[b & 0xF]);
                    }
                    ok = true;
                }
                BCryptDestroyHash(hHash);
            }
        }
        BCryptCloseAlgorithmProvider(hAlg, 0);
    }
    CloseHandle(hf);
    return ok;
}

UpdateCheckResult ParseUpdateFeedJson(const std::string& body) {
    UpdateCheckResult r;
    std::string ver, url, sha, notes;

    // 1. Custom Nginx latest.json format: { "version": "2.3.1", "url": "...", "sha256": "...", "notes": "..." }
    if (ExtractJsonString(body, "version", ver) && ExtractJsonString(body, "url", url)) {
        ExtractJsonString(body, "sha256", sha);
        ExtractJsonString(body, "notes", notes);
        r.ok = true;
        r.latest_version = StripLeadingV(Utf8ToWide(ver));
        r.download_url = Utf8ToWide(url);
        r.sha256 = Utf8ToWide(sha);
        r.release_notes = Utf8ToWide(notes);
        r.has_update = IsNewerVersion(r.latest_version, kAppVersion);
        return r;
    }

    // 2. GitHub Releases API format: { "tag_name": "v2.3.1", "body": "...", "assets": [ { "name": "Blink.exe", "browser_download_url": "..." } ] }
    if (ExtractJsonString(body, "tag_name", ver)) {
        ExtractJsonString(body, "body", notes);
        size_t search_pos = 0;
        std::string found_url;
        while (true) {
            const size_t p = body.find("\"browser_download_url\"", search_pos);
            if (p == std::string::npos) break;
            std::string cand;
            if (ExtractJsonString(body, "browser_download_url", cand, p)) {
                if (cand.size() >= 9 && cand.rfind("Blink.exe") == cand.size() - 9) {
                    found_url = cand;
                    break;
                }
                if (found_url.empty()) found_url = cand;
            }
            search_pos = p + 22;
        }
        r.ok = !found_url.empty();
        r.latest_version = StripLeadingV(Utf8ToWide(ver));
        r.download_url = Utf8ToWide(found_url);
        r.release_notes = Utf8ToWide(notes);
        r.has_update = r.ok && IsNewerVersion(r.latest_version, kAppVersion);
        if (!r.ok) r.error = L"未在发布页找到 Blink.exe 下载链接";
        return r;
    }

    r.error = L"无法解析更新信息 JSON";
    return r;
}

} // namespace

bool IsNewerVersion(const std::wstring& candidate, const std::wstring& current) {
    int a[3]{}, b[3]{};
    ParseSemVer(candidate, a);
    ParseSemVer(current, b);
    for (int i = 0; i < 3; ++i) {
        if (a[i] != b[i]) return a[i] > b[i];
    }
    return false;
}

namespace {

struct DiscoveredExe {
    std::wstring filename;
    std::wstring version;
    std::wstring timestamp; // 12-digit YYYYMMDDHHMM
};

// Scans Nginx autoindex (JSON or HTML) for Blink-<major>.<minor>.<patch>-<YYYYMMDDHHMM>.exe
bool DiscoverLatestExeInDirListing(const std::string& body, DiscoveredExe& out_best) {
    bool found = false;
    size_t pos = 0;
    while (pos < body.size()) {
        const size_t idx = body.find("Blink-", pos);
        if (idx == std::string::npos) break;
        pos = idx + 6;
        size_t end = idx;
        while (end < body.size()) {
            const char c = body[end];
            if (c == '"' || c == '\'' || c == '<' || c == '>' || c == ' ' || c == '\t' ||
                c == '\r' || c == '\n' || c == '/' || c == '\\' || c == '?' || c == '&') break;
            ++end;
        }
        const std::string token = body.substr(idx, end - idx);
        if (token.size() < 24 || token.size() > 64) continue;
        if (token.compare(token.size() - 4, 4, ".exe") != 0 &&
            token.compare(token.size() - 4, 4, ".EXE") != 0) continue;
        const std::string core = token.substr(6, token.size() - 10);
        const size_t dash = core.rfind('-');
        if (dash == std::string::npos || dash == 0) continue;
        const std::string ver_s = core.substr(0, dash);
        const std::string ts_s = core.substr(dash + 1);
        if (ts_s.size() != 12) continue;
        bool ts_digits = true;
        for (char c : ts_s) {
            if (c < '0' || c > '9') { ts_digits = false; break; }
        }
        if (!ts_digits) continue;
        int dots = 0;
        bool ver_ok = !ver_s.empty();
        for (char c : ver_s) {
            if (c == '.') ++dots;
            else if (c < '0' || c > '9') { ver_ok = false; break; }
        }
        if (!ver_ok || dots < 1 || dots > 2) continue;

        const std::wstring wver = Utf8ToWide(ver_s);
        const std::wstring wts = Utf8ToWide(ts_s);
        const std::wstring wfn = Utf8ToWide(token);
        if (!found || IsNewerVersion(wver, out_best.version) ||
            (!IsNewerVersion(out_best.version, wver) && wts > out_best.timestamp)) {
            out_best = {wfn, wver, wts};
            found = true;
        }
    }
    return found;
}

std::wstring EnsureBaseDirUrl(const std::wstring& url) {
    if (url.empty()) return L"https://www.cyucloud.cn/OFEOFAGF/Project/Blink/";
    if (url.size() >= 11 && _wcsicmp(url.c_str() + url.size() - 11, L"latest.json") == 0) {
        return url.substr(0, url.size() - 11);
    }
    return (url.back() == L'/') ? url : (url + L"/");
}

} // namespace

UpdateCheckResult CheckForUpdateSync(const std::wstring& custom_feed_url) {
    UpdateCheckResult res;
    std::string body;
    std::wstring err;
    const auto t0 = std::chrono::steady_clock::now();
    auto timed_out = [&]() {
        return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - t0).count() >= 10;
    };

    const std::wstring base_dir = EnsureBaseDirUrl(custom_feed_url);
    const std::wstring json_url = base_dir + L"latest.json";

    // 1. Directory auto-discovery (Nginx autoindex on / autoindex_format json)
    if (!timed_out() && HttpGetText(base_dir, body, err)) {
        DiscoveredExe best;
        if (DiscoverLatestExeInDirListing(body, best)) {
            res.ok = true;
            const bool newer_ver = IsNewerVersion(best.version, kAppVersion);
            const bool same_ver_newer_ts = (!newer_ver && !IsNewerVersion(kAppVersion, best.version) &&
                                            best.timestamp.size() == 12 &&
                                            best.timestamp > std::wstring(kAppBuildTimestamp));
            res.latest_version = same_ver_newer_ts ? (best.version + L" (" + best.timestamp + L")") : best.version;
            res.download_url = base_dir + best.filename;
            res.has_update = newer_ver || same_ver_newer_ts;
            const std::wstring ts_fmt = best.timestamp.substr(0, 4) + L"-" + best.timestamp.substr(4, 2) + L"-" +
                                        best.timestamp.substr(6, 2) + L" " + best.timestamp.substr(8, 2) + L":" +
                                        best.timestamp.substr(10, 2);
            res.release_notes = L"检测到服务器最新构建：" + best.filename + L"\n发布时间：" + ts_fmt;

            std::string jbody;
            std::wstring jerr;
            if (!timed_out() && HttpGetText(json_url, jbody, jerr)) {
                auto jp = ParseUpdateFeedJson(jbody);
                if (jp.ok && !IsNewerVersion(jp.latest_version, best.version) && !IsNewerVersion(best.version, jp.latest_version)) {
                    if (!jp.release_notes.empty()) res.release_notes = jp.release_notes;
                    if (!jp.sha256.empty() && jp.download_url == res.download_url) res.sha256 = jp.sha256;
                }
            }
            return res;
        }
    }

    // 2. Fallback: latest.json on server
    if (!timed_out() && HttpGetText(json_url, body, err)) {
        auto parsed = ParseUpdateFeedJson(body);
        if (parsed.ok) return parsed;
    }

    // 3. Fallback: GitHub Releases API
    const std::wstring gh_url = L"https://api.github.com/repos/Creeper-OF/Blink/releases/latest";
    if (!timed_out() && HttpGetText(gh_url, body, err)) {
        return ParseUpdateFeedJson(body);
    }

    res.ok = false;
    res.error = timed_out()
        ? L"更新失败（10 秒内未收到服务器响应）"
        : (err.empty() ? L"检查更新失败，请检查网络连接" : err);
    return res;
}

bool DownloadAndSelfReplaceUpdate(const std::wstring& download_url,
                                  const std::wstring& expected_sha256,
                                  const std::function<void(int percent)>& on_progress,
                                  std::wstring& out_err) {
    wchar_t self_exe[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, self_exe, MAX_PATH) == 0) {
        out_err = L"无法获取当前程序路径";
        return false;
    }
    const std::wstring exe_path(self_exe);
    const std::wstring new_path = exe_path + L".new";
    const std::wstring old_path = exe_path + L".old";

    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256]{};
    wchar_t path[2048]{};
    uc.lpszHostName = host;
    uc.dwHostNameLength = static_cast<DWORD>(std::size(host));
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = static_cast<DWORD>(std::size(path));
    if (!WinHttpCrackUrl(download_url.c_str(), 0, 0, &uc)) {
        out_err = L"下载地址无效";
        return false;
    }
    const bool is_https = (uc.nScheme == INTERNET_SCHEME_HTTPS);

    HINTERNET hSess = WinHttpOpen(L"Blink-Updater/" BLINK_VERSION_WSTR, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                  WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSess) { out_err = L"初始化下载会话失败"; return false; }
    WinHttpSetTimeouts(hSess, 5000, 8000, 10000, 10000);
    DWORD redir = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
    WinHttpSetOption(hSess, WINHTTP_OPTION_REDIRECT_POLICY, &redir, sizeof(redir));

    HINTERNET hConn = WinHttpConnect(hSess, host, uc.nPort, 0);
    if (!hConn) { WinHttpCloseHandle(hSess); out_err = L"连接下载服务器失败"; return false; }

    HINTERNET hReq = WinHttpOpenRequest(hConn, L"GET", path[0] ? path : L"/", nullptr,
                                        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                        is_https ? WINHTTP_FLAG_SECURE : 0);
    if (!hReq) { WinHttpCloseHandle(hConn); WinHttpCloseHandle(hSess); out_err = L"创建下载请求失败"; return false; }

    bool dl_ok = false;
    if (WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0, nullptr, 0, 0, 0) &&
        WinHttpReceiveResponse(hReq, nullptr)) {
        DWORD status = 0, st_sz = sizeof(status);
        WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status, &st_sz, WINHTTP_NO_HEADER_INDEX);
        if (status >= 200 && status < 300) {
            wchar_t cl_buf[64]{};
            DWORD cl_sz = sizeof(cl_buf);
            uint64_t total = 0;
            if (WinHttpQueryHeaders(hReq, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX,
                                    cl_buf, &cl_sz, WINHTTP_NO_HEADER_INDEX)) {
                total = _wcstoui64(cl_buf, nullptr, 10);
            }

            HANDLE hf = CreateFileW(new_path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (hf != INVALID_HANDLE_VALUE) {
                std::vector<char> buf(65536);
                uint64_t done = 0;
                int last_pct = -1;
                DWORD avail = 0;
                bool io_ok = true;
                while (WinHttpQueryDataAvailable(hReq, &avail) && avail > 0) {
                    DWORD got = 0;
                    const DWORD want = std::min<DWORD>(avail, static_cast<DWORD>(buf.size()));
                    if (!WinHttpReadData(hReq, buf.data(), want, &got) || got == 0) break;
                    DWORD written = 0;
                    if (!WriteFile(hf, buf.data(), got, &written, nullptr) || written != got) {
                        io_ok = false;
                        break;
                    }
                    done += written;
                    if (total > 0 && on_progress) {
                        const int pct = static_cast<int>(std::min<uint64_t>(99, (done * 100) / total));
                        if (pct != last_pct) { last_pct = pct; on_progress(pct); }
                    }
                }
                CloseHandle(hf);
                dl_ok = io_ok && done > 65536;
                if (!dl_ok) {
                    DeleteFileW(new_path.c_str());
                    out_err = L"下载文件不完整或写入失败";
                }
            } else {
                out_err = L"当前目录无写入权限（请检查是否在受保护目录）";
            }
        } else {
            out_err = L"下载失败，HTTP " + std::to_wstring(status);
        }
    } else {
        out_err = L"下载连接中断";
    }

    WinHttpCloseHandle(hReq);
    WinHttpCloseHandle(hConn);
    WinHttpCloseHandle(hSess);
    if (!dl_ok) return false;

    if (!expected_sha256.empty()) {
        std::wstring actual_hex;
        if (!ComputeFileSha256Hex(new_path, actual_hex) ||
            _wcsicmp(actual_hex.c_str(), expected_sha256.c_str()) != 0) {
            DeleteFileW(new_path.c_str());
            out_err = L"SHA-256 校验失败，已中止替换以保护安全";
            return false;
        }
    }

    if (on_progress) on_progress(100);

    // PCL2-style atomic in-place NTFS rename while running:
    // 1. Rename running Blink.exe -> Blink.exe.old
    // 2. Rename Blink.exe.new -> Blink.exe
    // 3. Launch new Blink.exe --cleanup-old <pid>
    DeleteFileW(old_path.c_str());
    if (!MoveFileExW(exe_path.c_str(), old_path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(new_path.c_str());
        out_err = L"原地重命名旧程序失败（权限不足或被安全软件拦截）";
        return false;
    }
    if (!MoveFileExW(new_path.c_str(), exe_path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        MoveFileExW(old_path.c_str(), exe_path.c_str(), MOVEFILE_REPLACE_EXISTING);
        DeleteFileW(new_path.c_str());
        out_err = L"替换新版本程序失败，已自动回滚";
        return false;
    }

    std::wstring cmd = L"\"" + exe_path + L"\" --cleanup-old " + std::to_wstring(GetCurrentProcessId());
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe_path.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
        out_err = L"新版本已替换完成，请手动重新打开 Blink";
        return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

void CleanupOldExecutableAfterUpdate(DWORD old_pid, const std::wstring& explicit_old_path) {
    if (old_pid != 0) {
        if (HANDLE hp = OpenProcess(SYNCHRONIZE, FALSE, old_pid)) {
            WaitForSingleObject(hp, 5000);
            CloseHandle(hp);
        }
    }
    std::wstring old_path = explicit_old_path;
    if (old_path.empty()) {
        wchar_t self_exe[MAX_PATH]{};
        if (GetModuleFileNameW(nullptr, self_exe, MAX_PATH) > 0) {
            old_path = std::wstring(self_exe) + L".old";
        }
    }
    if (!old_path.empty()) {
        for (int i = 0; i < 12; ++i) {
            if (DeleteFileW(old_path.c_str()) || GetLastError() == ERROR_FILE_NOT_FOUND) break;
            Sleep(120);
        }
    }
}

bool CreateDesktopBlinkShortcut(const std::wstring& target_exe_path, std::wstring* out_err) {
    if (target_exe_path.empty()) {
        if (out_err) *out_err = L"目标程序路径为空";
        return false;
    }
    PWSTR desktop_dir = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &desktop_dir)) || !desktop_dir) {
        if (out_err) *out_err = L"无法定位桌面目录";
        return false;
    }
    const std::wstring lnk_path = std::wstring(desktop_dir) + L"\\Blink.lnk";
    CoTaskMemFree(desktop_dir);

    std::wstring work_dir = target_exe_path;
    const size_t sep = work_dir.find_last_of(L"\\/");
    if (sep != std::wstring::npos) work_dir.resize(sep);

    Microsoft::WRL::ComPtr<IShellLinkW> link;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link))) || !link) {
        if (out_err) *out_err = L"初始化快捷方式组件失败";
        return false;
    }
    link->SetPath(target_exe_path.c_str());
    link->SetWorkingDirectory(work_dir.c_str());
    link->SetDescription(L"Blink 文件管理器");
    link->SetIconLocation(target_exe_path.c_str(), 0);

    Microsoft::WRL::ComPtr<IPersistFile> pf;
    if (FAILED(link.As(&pf)) || !pf || FAILED(pf->Save(lnk_path.c_str(), TRUE))) {
        if (out_err) *out_err = L"保存桌面快捷方式失败";
        return false;
    }
    return true;
}

namespace {

enum class UpdHitKind : uint8_t {
    None = 0,
    Close,
    ToggleNoPrompt,
    BtnLater,
    BtnUpdate
};

struct UpdHit {
    D2D1_RECT_F r{};
    UpdHitKind kind = UpdHitKind::None;
};

constexpr UINT kMsgUpdProgress = WM_APP + 61;
constexpr UINT kMsgUpdDone = WM_APP + 62;
constexpr UINT_PTR kTimerUpdTimeout = 91;

struct UpdateDlgState {
    UpdateCheckResult info;
    core::ThemePalette pal;
    bool no_more_prompt = false;
    bool downloading = false;
    uint32_t attempt_gen = 0;
    int progress_pct = 0;
    std::wstring status_text;
    UpdatePromptChoice choice = UpdatePromptChoice::Later;
    bool done = false;
    int hover_idx = -1;
    std::vector<UpdHit> hits;
    std::function<void()> on_exit_for_restart;

    HWND hwnd = nullptr;
    ui::DCompHost host;
    ui::ComPtr<IDWriteTextFormat> f_title, f_body, f_small, f_center;
};

void RenderUpdateDlg(UpdateDlgState* st) {
    if (!st) return;
    auto* dc = st->host.BeginDraw();
    if (!dc) return;
    const float W = st->host.WidthDip();
    const float H = st->host.HeightDip();
    st->hits.clear();

    const auto& p = st->pal;
    auto b_tint = st->host.CreateBrush(p.window_tint);
    auto b_card = st->host.CreateBrush(p.card_bg);
    auto b_hov = st->host.CreateBrush(p.card_hover);
    auto b_bdr = st->host.CreateBrush(p.border);
    auto b_txt = st->host.CreateBrush(p.text_primary);
    auto b_mut = st->host.CreateBrush(p.text_secondary);
    auto b_acc = st->host.CreateBrush(p.accent);
    auto b_wht = st->host.CreateBrush({1.0f, 1.0f, 1.0f, 1.0f});
    auto b_red = st->host.CreateBrush(p.danger);

    dc->Clear(D2D1::ColorF(0, 0.0f));
    dc->FillRectangle(D2D1::RectF(0, 0, W, H), b_tint.Get());

    auto hit = [&](const D2D1_RECT_F& r, UpdHitKind k) -> bool {
        const int idx = static_cast<int>(st->hits.size());
        st->hits.push_back({r, k});
        return idx == st->hover_idx;
    };
    auto txt = [&](const std::wstring& s, const D2D1_RECT_F& r, IDWriteTextFormat* f, ID2D1Brush* br) {
        dc->DrawTextW(s.c_str(), static_cast<UINT32>(s.size()), f, r, br, D2D1_DRAW_TEXT_OPTIONS_CLIP);
    };
    auto pill = [&](const D2D1_RECT_F& r, const std::wstring& lbl, UpdHitKind k, bool primary) {
        const bool hov = hit(r, k);
        dc->FillRoundedRectangle(D2D1::RoundedRect(r, 7, 7),
                                 primary ? b_acc.Get() : (hov ? b_hov.Get() : b_card.Get()));
        if (!primary) dc->DrawRoundedRectangle(D2D1::RoundedRect(r, 7, 7), b_bdr.Get(), 0.9f);
        txt(lbl, r, st->f_center.Get(), primary ? b_wht.Get() : b_txt.Get());
    };

    const std::wstring hdr = L"发现 Blink 新版本 v" + st->info.latest_version;
    txt(hdr, D2D1::RectF(20, 14, W - 52, 42), st->f_title.Get(), b_txt.Get());
    const D2D1_RECT_F close_r{W - 42, 10, W - 12, 36};
    const bool hc = hit(close_r, UpdHitKind::Close);
    if (hc) dc->FillRoundedRectangle(D2D1::RoundedRect(close_r, 6, 6), b_red.Get());
    txt(L"✕", close_r, st->f_center.Get(), hc ? b_wht.Get() : b_mut.Get());

    txt(L"当前版本：v" + std::wstring(kAppVersion) + L"   →   最新版本：v" + st->info.latest_version,
        D2D1::RectF(20, 46, W - 20, 68), st->f_small.Get(), b_acc.Get());

    const D2D1_RECT_F notes_r{20, 76, W - 20, H - 108};
    dc->FillRoundedRectangle(D2D1::RoundedRect(notes_r, 9, 9), b_card.Get());
    dc->DrawRoundedRectangle(D2D1::RoundedRect(notes_r, 9, 9), b_bdr.Get(), 0.8f);
    std::wstring notes_disp = st->info.release_notes.empty() ? L"包含功能优化与问题修复，建议升级到最新版本。" : st->info.release_notes;
    if (notes_disp.size() > 600) notes_disp = notes_disp.substr(0, 600) + L"…";
    txt(notes_disp, D2D1::RectF(notes_r.left + 12, notes_r.top + 10, notes_r.right - 12, notes_r.bottom - 10),
        st->f_small.Get(), b_txt.Get());

    if (st->downloading) {
        const D2D1_RECT_F track{20, H - 94, W - 20, H - 84};
        dc->FillRoundedRectangle(D2D1::RoundedRect(track, 5, 5), b_hov.Get());
        const float fill_w = (track.right - track.left) * std::clamp(st->progress_pct / 100.0f, 0.02f, 1.0f);
        dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(track.left, track.top, track.left + fill_w, track.bottom), 5, 5), b_acc.Get());
        txt(st->status_text, D2D1::RectF(20, H - 76, W - 20, H - 52), st->f_small.Get(), b_acc.Get());
    } else {
        if (!st->status_text.empty()) {
            txt(st->status_text, D2D1::RectF(20, H - 96, W - 20, H - 74), st->f_small.Get(), b_red.Get());
        }
        const D2D1_RECT_F chk_r{20, H - 50, 210, H - 22};
        hit(chk_r, UpdHitKind::ToggleNoPrompt);
        const D2D1_RECT_F box{20, H - 44, 36, H - 28};
        dc->FillRoundedRectangle(D2D1::RoundedRect(box, 4, 4), st->no_more_prompt ? b_acc.Get() : b_card.Get());
        dc->DrawRoundedRectangle(D2D1::RoundedRect(box, 4, 4), st->no_more_prompt ? b_acc.Get() : b_bdr.Get(), 1.0f);
        if (st->no_more_prompt) txt(L"✓", box, st->f_center.Get(), b_wht.Get());
        txt(L"不再自动弹出更新提示", D2D1::RectF(44, H - 48, 220, H - 24), st->f_small.Get(), b_mut.Get());

        pill({W - 216, H - 50, W - 122, H - 18}, L"暂不更新", UpdHitKind::BtnLater, false);
        pill({W - 114, H - 50, W - 20, H - 18}, L"立即更新", UpdHitKind::BtnUpdate, true);
    }

    st->host.EndDraw(true);
}

LRESULT CALLBACK UpdateDlgProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = reinterpret_cast<UpdateDlgState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
        case WM_NCCALCSIZE: return wp ? 0 : DefWindowProcW(hwnd, msg, wp, lp);
        case WM_NCACTIVATE: return DefWindowProcW(hwnd, msg, TRUE, lp);
        case WM_NCHITTEST: {
            if (!st) return HTCLIENT;
            POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            ScreenToClient(hwnd, &pt);
            const float sc = 96.0f / st->host.Dpi();
            const float x = pt.x * sc, y = pt.y * sc;
            if (y < 42.0f) {
                for (const auto& h : st->hits) {
                    if (x >= h.r.left && x <= h.r.right && y >= h.r.top && y <= h.r.bottom) return HTCLIENT;
                }
                return HTCAPTION;
            }
            return HTCLIENT;
        }
        case WM_MOUSEMOVE:
            if (st) {
                const float sc = 96.0f / st->host.Dpi();
                const float x = GET_X_LPARAM(lp) * sc, y = GET_Y_LPARAM(lp) * sc;
                int hov = -1;
                for (int i = static_cast<int>(st->hits.size()) - 1; i >= 0; --i) {
                    const auto& r = st->hits[static_cast<size_t>(i)].r;
                    if (x >= r.left && x <= r.right && y >= r.top && y <= r.bottom) { hov = i; break; }
                }
                if (hov != st->hover_idx) { st->hover_idx = hov; RenderUpdateDlg(st); }
            }
            return 0;
        case WM_LBUTTONUP:
            if (st && !st->downloading) {
                const float sc = 96.0f / st->host.Dpi();
                const float x = GET_X_LPARAM(lp) * sc, y = GET_Y_LPARAM(lp) * sc;
                for (int i = static_cast<int>(st->hits.size()) - 1; i >= 0; --i) {
                    const auto h = st->hits[static_cast<size_t>(i)];
                    if (x < h.r.left || x > h.r.right || y < h.r.top || y > h.r.bottom) continue;
                    if (h.kind == UpdHitKind::ToggleNoPrompt) {
                        st->no_more_prompt = !st->no_more_prompt;
                        RenderUpdateDlg(st);
                        return 0;
                    }
                    if (h.kind == UpdHitKind::Close || h.kind == UpdHitKind::BtnLater) {
                        st->choice = st->no_more_prompt ? UpdatePromptChoice::DisableAutoCheck : UpdatePromptChoice::Later;
                        st->done = true;
                        DestroyWindow(hwnd);
                        return 0;
                    }
                    if (h.kind == UpdHitKind::BtnUpdate) {
                        st->downloading = true;
                        st->attempt_gen++;
                        const uint32_t gen = st->attempt_gen;
                        st->progress_pct = 0;
                        st->status_text = L"正在连接服务器并下载新版本…";
                        SetTimer(hwnd, kTimerUpdTimeout, 10000, nullptr); // Strict 10s no-response watchdog
                        RenderUpdateDlg(st);
                        const std::wstring url = st->info.download_url;
                        const std::wstring sha = st->info.sha256;
                        std::thread([hwnd, gen, url, sha]() {
                            std::wstring err;
                            const bool ok = DownloadAndSelfReplaceUpdate(
                                url, sha,
                                [hwnd, gen](int pct) {
                                    PostMessageW(hwnd, kMsgUpdProgress, static_cast<WPARAM>(pct), static_cast<LPARAM>(gen));
                                },
                                err);
                            auto* heap_err = new std::wstring(std::move(err));
                            const WPARAM code = (static_cast<WPARAM>(gen) << 1) | (ok ? 1u : 0u);
                            if (!PostMessageW(hwnd, kMsgUpdDone, code, reinterpret_cast<LPARAM>(heap_err))) {
                                delete heap_err;
                            }
                        }).detach();
                        return 0;
                    }
                }
            }
            return 0;
        case WM_TIMER:
            if (wp == kTimerUpdTimeout && st && st->downloading) {
                KillTimer(hwnd, kTimerUpdTimeout);
                st->attempt_gen++; // Ignore any late result from the timed-out worker
                st->downloading = false;
                st->status_text = L"更新失败（10 秒内未连接到服务器或无响应）";
                RenderUpdateDlg(st);
                return 0;
            }
            break;
        case kMsgUpdProgress:
            if (st && st->downloading && static_cast<uint32_t>(lp) == st->attempt_gen) {
                SetTimer(hwnd, kTimerUpdTimeout, 10000, nullptr); // Reset 10s stall watchdog on live progress
                st->progress_pct = static_cast<int>(wp);
                st->status_text = (st->progress_pct >= 100)
                    ? L"校验并原地替换程序中，即将自动重启…"
                    : (L"正在下载新版本… " + std::to_wstring(st->progress_pct) + L"%");
                RenderUpdateDlg(st);
            }
            return 0;
        case kMsgUpdDone: {
            auto* heap_err = reinterpret_cast<std::wstring*>(lp);
            std::wstring err = heap_err ? *heap_err : L"";
            delete heap_err;
            const uint32_t gen = static_cast<uint32_t>(wp >> 1);
            const bool ok = (wp & 1u) != 0;
            if (st && st->downloading && gen == st->attempt_gen) {
                KillTimer(hwnd, kTimerUpdTimeout);
                if (ok) {
                    st->choice = UpdatePromptChoice::UpdatedAndRestarting;
                    st->done = true;
                    DestroyWindow(hwnd);
                    if (st->on_exit_for_restart) st->on_exit_for_restart();
                } else {
                    st->downloading = false;
                    st->status_text = err.empty() ? L"更新失败，请稍后重试" : err;
                    RenderUpdateDlg(st);
                }
            }
            return 0;
        }
        case WM_KEYDOWN:
            if (wp == VK_ESCAPE && st && !st->downloading) {
                st->choice = st->no_more_prompt ? UpdatePromptChoice::DisableAutoCheck : UpdatePromptChoice::Later;
                st->done = true;
                DestroyWindow(hwnd);
                return 0;
            }
            break;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            BeginPaint(hwnd, &ps);
            if (st) RenderUpdateDlg(st);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_ERASEBKGND: return 1;
        case WM_CLOSE:
            if (st && !st->downloading) {
                st->choice = st->no_more_prompt ? UpdatePromptChoice::DisableAutoCheck : UpdatePromptChoice::Later;
                st->done = true;
                DestroyWindow(hwnd);
            }
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace

UpdatePromptChoice ShowUpdateAvailableDialog(HWND owner,
                                             const UpdateCheckResult& info,
                                             const core::ThemeConfig& theme,
                                             const core::ThemePalette& palette,
                                             const std::function<void()>& on_exit_for_restart) {
    HINSTANCE inst = GetModuleHandleW(nullptr);
    static bool cls_ok = false;
    if (!cls_ok) {
        WNDCLASSEXW wc{sizeof(wc)};
        wc.style = CS_HREDRAW | CS_VREDRAW;
        wc.lpfnWndProc = UpdateDlgProc;
        wc.hInstance = inst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = L"BlinkV2UpdateGlassDlg";
        RegisterClassExW(&wc);
        cls_ok = true;
    }

    UpdateDlgState st;
    st.info = info;
    st.pal = palette;
    st.on_exit_for_restart = on_exit_for_restart;

    const float dpi = owner ? static_cast<float>(GetDpiForWindow(owner)) : 96.0f;
    const float sc = dpi / 96.0f;
    const int w = static_cast<int>(520.0f * sc);
    const int h = static_cast<int>(340.0f * sc);
    RECT orc{120, 120, 1100, 760};
    if (owner) GetWindowRect(owner, &orc);
    const int x = orc.left + ((orc.right - orc.left) - w) / 2;
    const int y = orc.top + ((orc.bottom - orc.top) - h) / 2;

    const DWORD style = (WS_OVERLAPPEDWINDOW & ~WS_SYSMENU & ~WS_MAXIMIZEBOX & ~WS_MINIMIZEBOX & ~WS_THICKFRAME) | WS_CLIPCHILDREN;
    HWND hwnd = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP, L"BlinkV2UpdateGlassDlg", L"Blink 软件更新",
                                style, x, y, w, h, owner, nullptr, inst, nullptr);
    if (!hwnd) return UpdatePromptChoice::Later;
    st.hwnd = hwnd;
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&st));

    SetWindowPos(hwnd, nullptr, 0, 0, 0, 0, SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER);
    RECT rc{};
    GetClientRect(hwnd, &rc);
    st.host.Initialize(hwnd, static_cast<uint32_t>(std::max<LONG>(1, rc.right - rc.left)),
                       static_cast<uint32_t>(std::max<LONG>(1, rc.bottom - rc.top)), dpi);
    st.host.ApplyWindowBackdrop(hwnd, theme.backdrop, palette.is_dark, theme.glass_intensity, theme.surface_opacity, false);

    st.f_title = st.host.CreateTextFormat(L"Microsoft YaHei UI", 16.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    st.f_body = st.host.CreateTextFormat(L"Microsoft YaHei UI", 12.5f, DWRITE_FONT_WEIGHT_NORMAL);
    st.f_small = st.host.CreateTextFormat(L"Microsoft YaHei UI", 11.2f, DWRITE_FONT_WEIGHT_NORMAL,
                                          DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
    if (st.f_small) st.f_small->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
    st.f_center = st.host.CreateTextFormat(L"Microsoft YaHei UI", 11.8f, DWRITE_FONT_WEIGHT_MEDIUM,
                                           DWRITE_TEXT_ALIGNMENT_CENTER);

    if (owner) EnableWindow(owner, FALSE);
    ui::ShowGlassWindow(hwnd, SW_SHOW, [&st]() { RenderUpdateDlg(&st); }, &st.host);

    MSG m{};
    while (!st.done && GetMessageW(&m, nullptr, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessage(&m);
    }
    if (owner && st.choice != UpdatePromptChoice::UpdatedAndRestarting) {
        EnableWindow(owner, TRUE);
        SetForegroundWindow(owner);
    }
    return st.choice;
}

} // namespace blink::app

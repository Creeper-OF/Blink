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
#include <cwctype>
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
    while (!v.empty() && (v.front() == L'v' || v.front() == L'V' || v.front() == L' ' || v.front() == L'\t')) {
        v.erase(v.begin());
    }
    while (!v.empty() && (v.back() == L' ' || v.back() == L'\t' || v.back() == L'\r' || v.back() == L'\n')) {
        v.pop_back();
    }
    return v;
}

std::string LowerAscii(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

std::wstring LowerWideAscii(std::wstring s) {
    for (wchar_t& c : s) {
        if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c - L'A' + L'a');
    }
    return s;
}

bool Is12DigitTimestamp(const std::wstring& ts) noexcept {
    if (ts.size() != 12) return false;
    for (wchar_t ch : ts) {
        if (ch < L'0' || ch > L'9') return false;
    }
    return true;
}

void ParseSemVer(const std::wstring& s, int out[3]) noexcept {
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

void AppendUtf8Codepoint(std::string& out, uint32_t cp) {
    if (cp <= 0x7Fu) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FFu) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0xFFFFu) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0x10FFFFu) {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

bool ParseHex4(const std::string& s, size_t pos, uint16_t& out) noexcept {
    if (pos + 4 > s.size()) return false;
    uint16_t v = 0;
    for (size_t i = 0; i < 4; ++i) {
        const char c = s[pos + i];
        v <<= 4;
        if (c >= '0' && c <= '9') v |= static_cast<uint16_t>(c - '0');
        else if (c >= 'a' && c <= 'f') v |= static_cast<uint16_t>(10 + c - 'a');
        else if (c >= 'A' && c <= 'F') v |= static_cast<uint16_t>(10 + c - 'A');
        else return false;
    }
    out = v;
    return true;
}

// Zero-dependency RFC 8259 JSON string field extractor (handles \" \\ \/ \n \r \t \uXXXX + UTF-16 surrogate pairs).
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
                case 'b': res.push_back('\b'); break;
                case 'f': res.push_back('\f'); break;
                case 'n': res.push_back('\n'); break;
                case 'r': break;
                case 't': res.push_back('\t'); break;
                case 'u': {
                    uint16_t u1 = 0;
                    if (ParseHex4(json, pos, u1)) {
                        pos += 4;
                        uint32_t cp = u1;
                        if (u1 >= 0xD800u && u1 <= 0xDBFFu &&
                            pos + 6 <= json.size() && json[pos] == '\\' && json[pos + 1] == 'u') {
                            uint16_t u2 = 0;
                            if (ParseHex4(json, pos + 2, u2) && u2 >= 0xDC00u && u2 <= 0xDFFFu) {
                                pos += 6;
                                cp = 0x10000u + ((static_cast<uint32_t>(u1 - 0xD800u) << 10) |
                                                 static_cast<uint32_t>(u2 - 0xDC00u));
                            }
                        }
                        AppendUtf8Codepoint(res, cp);
                    }
                    break;
                }
                default: res.push_back(e); break;
            }
        } else {
            res.push_back(c);
        }
    }
    return false;
}

bool IsLoopbackHost(const wchar_t* host) noexcept {
    if (!host) return false;
    return _wcsicmp(host, L"127.0.0.1") == 0 ||
           _wcsicmp(host, L"localhost") == 0 ||
           _wcsicmp(host, L"::1") == 0;
}

bool HttpGetText(const std::wstring& url,
                 std::string& out_body,
                 std::wstring& out_err,
                 DWORD* out_http_status = nullptr,
                 int timeout_ms = 5000) {
    if (out_http_status) *out_http_status = 0;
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
    const DWORD access_type = IsLoopbackHost(host)
        ? WINHTTP_ACCESS_TYPE_NO_PROXY
        : WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY;

    HINTERNET hSess = WinHttpOpen(L"Blink-Updater/" BLINK_VERSION_WSTR, access_type,
                                  WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSess) { out_err = L"初始化网络会话失败"; return false; }
    WinHttpSetTimeouts(hSess, timeout_ms, timeout_ms, timeout_ms + 1000, timeout_ms + 1000);
    DWORD redir = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
    WinHttpSetOption(hSess, WINHTTP_OPTION_REDIRECT_POLICY, &redir, sizeof(redir));

    HINTERNET hConn = WinHttpConnect(hSess, host, uc.nPort, 0);
    if (!hConn) { WinHttpCloseHandle(hSess); out_err = L"连接更新服务器失败"; return false; }

    HINTERNET hReq = WinHttpOpenRequest(hConn, L"GET", path[0] ? path : L"/", nullptr,
                                        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                        is_https ? WINHTTP_FLAG_SECURE : 0);
    if (!hReq) { WinHttpCloseHandle(hConn); WinHttpCloseHandle(hSess); out_err = L"创建更新请求失败"; return false; }

    WinHttpAddRequestHeaders(hReq, L"Accept: application/json, application/atom+xml, text/plain, */*\r\n",
                             static_cast<DWORD>(-1), WINHTTP_ADDREQ_FLAG_ADD);

    bool ok = false;
    if (WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0, nullptr, 0, 0, 0) &&
        WinHttpReceiveResponse(hReq, nullptr)) {
        DWORD status = 0, st_sz = sizeof(status);
        WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status, &st_sz, WINHTTP_NO_HEADER_INDEX);
        if (out_http_status) *out_http_status = status;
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
            out_err = L"HTTP " + std::to_wstring(status);
        }
    } else {
        out_err = L"无法连接服务器";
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

std::string ExtractUrlLeafName(const std::string& url) {
    size_t q = url.find_first_of("?#");
    const std::string clean = (q == std::string::npos) ? url : url.substr(0, q);
    const size_t slash = clean.find_last_of("/\\");
    return (slash == std::string::npos) ? clean : clean.substr(slash + 1);
}

// Parses "Blink-<major>.<minor>.<patch>-<YYYYMMDDHHMM>.exe" (case-insensitive Blink / .exe).
bool TryParseTimestampedBlinkExeName(const std::string& leaf,
                                     std::wstring& out_ver,
                                     std::wstring& out_ts) {
    if (leaf.size() < 24 || leaf.size() > 72) return false;
    const std::string low = LowerAscii(leaf);
    if (low.rfind("blink-", 0) != 0) return false;
    if (low.compare(low.size() - 4, 4, ".exe") != 0) return false;

    const std::string core = leaf.substr(6, leaf.size() - 10);
    const size_t dash = core.rfind('-');
    if (dash == std::string::npos || dash == 0) return false;
    const std::string ver_s = core.substr(0, dash);
    const std::string ts_s = core.substr(dash + 1);
    if (ts_s.size() != 12) return false;
    for (char c : ts_s) {
        if (c < '0' || c > '9') return false;
    }
    const std::wstring wver = StripLeadingV(Utf8ToWide(ver_s));
    if (!IsValidSemVerString(wver)) return false;
    out_ver = wver;
    out_ts = Utf8ToWide(ts_s);
    return true;
}

// Scores candidate GitHub/Nginx asset filenames for standalone Blink.exe (<=0 means reject).
int ScoreBlinkExecutableAsset(const std::string& url, std::wstring& out_ts) {
    out_ts.clear();
    const std::string leaf = ExtractUrlLeafName(url);
    if (leaf.size() < 5) return 0;
    const std::string low = LowerAscii(leaf);
    if (low.compare(low.size() - 4, 4, ".exe") != 0) {
        return 0; // Strictly reject .zip, .patch, .7z, .sha256, .md, etc.
    }
    // Reject auxiliary/companion binaries if ever uploaded alongside Blink.exe
    if (low.rfind("blinkray", 0) == 0 ||
        low.rfind("blinkctl", 0) == 0 ||
        low.rfind("blinkshellhost", 0) == 0 ||
        low.rfind("blinkindexservice", 0) == 0 ||
        low.rfind("blinktests", 0) == 0) {
        return 0;
    }
    std::wstring parsed_ver, parsed_ts;
    if (TryParseTimestampedBlinkExeName(leaf, parsed_ver, parsed_ts)) {
        out_ts = std::move(parsed_ts);
        return 300;
    }
    if (low == "blink.exe") {
        return 250;
    }
    if (low.rfind("blink-", 0) == 0 || low.rfind("blink_", 0) == 0) {
        return 200;
    }
    return 0;
}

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
        size_t idx = body.find("Blink-", pos);
        const size_t idx_low = body.find("blink-", pos);
        if (idx == std::string::npos || (idx_low != std::string::npos && idx_low < idx)) {
            idx = idx_low;
        }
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
        std::wstring wver, wts;
        if (!TryParseTimestampedBlinkExeName(token, wver, wts)) continue;
        const std::wstring wfn = Utf8ToWide(token);
        if (!found || CompareBlinkVersionAndBuild(wver, wts, out_best.version, out_best.timestamp) > 0) {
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

const std::vector<std::pair<std::wstring, std::wstring>>& BuiltinGithubMirrors() {
    static const std::vector<std::pair<std::wstring, std::wstring>> kMirrors = {
        {L"EdgeOne 镜像", L"https://edgeone.gh-proxy.org"},
        {L"GH-Proxy 镜像", L"https://gh-proxy.com"},
        {L"HK 镜像", L"https://hk.gh-proxy.org"},
        {L"CDN 镜像", L"https://cdn.gh-proxy.org"},
    };
    return kMirrors;
}

// Secondary rate-limit-proof fallback: parses GitHub releases.atom + raw Updater.h when api.github.com returns 403/429.
bool TryResolveFromAtomAndRawHeader(const std::wstring& atom_url,
                                    const std::wstring& raw_base_url,
                                    const std::wstring& mirror_base,
                                    UpdateCheckResult& out_res) {
    std::string atom_body;
    std::wstring err;
    const std::wstring eff_atom = mirror_base.empty() ? atom_url : BuildMirroredAssetUrl(atom_url, mirror_base);
    if (!HttpGetText(eff_atom, atom_body, err, nullptr, 4500)) return false;

    // Look for first /releases/tag/vX.Y.Z in Atom feed
    const std::string marker = "/releases/tag/";
    const size_t mp = atom_body.find(marker);
    if (mp == std::string::npos) return false;
    size_t tp = mp + marker.size();
    size_t tend = tp;
    while (tend < atom_body.size()) {
        const char c = atom_body[tend];
        if (c == '"' || c == '\'' || c == '<' || c == '>' || c == '/' || c == '?' || c == ' ' || c == '\r' || c == '\n') break;
        ++tend;
    }
    const std::string tag_utf8 = atom_body.substr(tp, tend - tp);
    const std::wstring wtag = Utf8ToWide(tag_utf8);
    const std::wstring wver = StripLeadingV(wtag);
    if (!IsValidSemVerString(wver)) return false;

    // Read kAppBuildTimestamp from raw Updater.h at that tag to reconstruct Blink-<ver>-<ts>.exe
    std::wstring build_ts;
    const std::wstring hdr_url = raw_base_url + L"/" + wtag + L"/src/Blink.App/src/Updater.h";
    const std::wstring eff_hdr = mirror_base.empty() ? hdr_url : BuildMirroredAssetUrl(hdr_url, mirror_base);
    std::string hdr_body;
    if (HttpGetText(eff_hdr, hdr_body, err, nullptr, 4000)) {
        const size_t kp = hdr_body.find("kAppBuildTimestamp");
        if (kp != std::string::npos) {
            const size_t q1 = hdr_body.find('"', kp);
            const size_t q2 = (q1 != std::string::npos) ? hdr_body.find('"', q1 + 1) : std::string::npos;
            if (q1 != std::string::npos && q2 != std::string::npos && (q2 - q1 - 1) == 12) {
                const std::wstring cand_ts = Utf8ToWide(hdr_body.substr(q1 + 1, 12));
                if (Is12DigitTimestamp(cand_ts)) build_ts = cand_ts;
            }
        }
    }
    if (build_ts.empty()) return false;

    const std::wstring gh_dl = L"https://github.com/Creeper-OF/Blink/releases/download/" +
                               wtag + L"/Blink-" + wver + L"-" + build_ts + L".exe";
    out_res.ok = true;
    out_res.latest_version = wver;
    out_res.build_timestamp = build_ts;
    out_res.download_url = mirror_base.empty() ? gh_dl : BuildMirroredAssetUrl(gh_dl, mirror_base);
    out_res.release_notes = L"通过 GitHub Release Atom 源发现版本 v" + wver;
    out_res.has_update = (CompareBlinkVersionAndBuild(wver, build_ts, kAppVersion, kAppBuildTimestamp) > 0);
    return true;
}

bool TryExtractWrappedGithubUrl(const std::wstring& url, std::wstring& out_inner_github_url) {
    const std::wstring low = LowerWideAscii(url);
    const size_t gh_pos = low.find(L"/https://github.com/");
    if (gh_pos != std::wstring::npos && gh_pos > 6) {
        out_inner_github_url = url.substr(gh_pos + 1);
        return true;
    }
    const size_t gh_http = low.find(L"/http://github.com/");
    if (gh_http != std::wstring::npos && gh_http > 6) {
        out_inner_github_url = url.substr(gh_http + 1);
        return true;
    }
    return false;
}

} // namespace

const wchar_t* UpdateRelationBadgeText(UpdateVersionRelation rel) noexcept {
    switch (rel) {
        case UpdateVersionRelation::Unknown:          return L"未检测";
        case UpdateVersionRelation::Checking:         return L"检测中…";
        case UpdateVersionRelation::NewerAvailable:   return L"发现新版";
        case UpdateVersionRelation::UpToDate:         return L"当前最新";
        case UpdateVersionRelation::OlderThanCurrent: return L"旧于当前";
        case UpdateVersionRelation::CheckFailed:      return L"暂不可用";
        default:                                      return L"未检测";
    }
}

bool MultiChannelUpdateReport::AnyChannelHasUpdate(core::UpdateChannel* out_best_channel) const noexcept {
    const auto& pref = ForChannel(preferred_channel);
    if (pref.relation == UpdateVersionRelation::NewerAvailable && pref.result.ok) {
        if (out_best_channel) *out_best_channel = preferred_channel;
        return true;
    }
    // Prefer GitHubMirror -> GitHub -> OfficialSite when preferred channel doesn't have the update
    const core::UpdateChannel order[3] = {
        core::UpdateChannel::GitHubMirror,
        core::UpdateChannel::GitHub,
        core::UpdateChannel::OfficialSite
    };
    for (auto ch : order) {
        const auto& st = ForChannel(ch);
        if (st.relation == UpdateVersionRelation::NewerAvailable && st.result.ok) {
            if (out_best_channel) *out_best_channel = ch;
            return true;
        }
    }
    return false;
}

bool IsValidSemVerString(const std::wstring& v) noexcept {
    const std::wstring clean = StripLeadingV(v);
    if (clean.empty() || clean.size() > 40) return false;
    int dots = 0;
    int digits_in_seg = 0;
    for (size_t i = 0; i < clean.size(); ++i) {
        const wchar_t ch = clean[i];
        if (ch >= L'0' && ch <= L'9') {
            ++digits_in_seg;
        } else if (ch == L'.') {
            if (digits_in_seg == 0) return false;
            ++dots;
            digits_in_seg = 0;
            if (dots > 2) break;
        } else if (ch == L' ' || ch == L'(' || ch == L'-') {
            break; // Allow trailing " (202612262100)" or "-rc1" after at least major.minor
        } else {
            return false;
        }
    }
    return dots >= 1 && digits_in_seg > 0;
}

bool IsNewerVersion(const std::wstring& candidate, const std::wstring& current) {
    if (!IsValidSemVerString(candidate)) return false;
    int a[3]{}, b[3]{};
    ParseSemVer(candidate, a);
    ParseSemVer(current, b);
    for (int i = 0; i < 3; ++i) {
        if (a[i] != b[i]) return a[i] > b[i];
    }
    return false;
}

int CompareBlinkVersionAndBuild(const std::wstring& candidate_ver,
                                const std::wstring& candidate_ts,
                                const std::wstring& current_ver,
                                const std::wstring& current_ts) noexcept {
    if (!IsValidSemVerString(candidate_ver) || !IsValidSemVerString(current_ver)) return 0;
    int a[3]{}, b[3]{};
    ParseSemVer(candidate_ver, a);
    ParseSemVer(current_ver, b);
    for (int i = 0; i < 3; ++i) {
        if (a[i] != b[i]) return (a[i] > b[i]) ? 1 : -1;
    }
    if (Is12DigitTimestamp(candidate_ts) && Is12DigitTimestamp(current_ts)) {
        if (candidate_ts > current_ts) return 1;
        // Same semantic version with equal or earlier build timestamp on a distribution channel is treated as UpToDate
    }
    return 0;
}

UpdateVersionRelation ClassifyVersionAgainstCurrent(const UpdateCheckResult& res,
                                                    const std::wstring& current_ver,
                                                    const std::wstring& current_ts) noexcept {
    if (!res.ok || !IsValidSemVerString(res.latest_version)) {
        return UpdateVersionRelation::CheckFailed;
    }
    const int cmp = CompareBlinkVersionAndBuild(res.latest_version, res.build_timestamp, current_ver, current_ts);
    if (cmp > 0) return UpdateVersionRelation::NewerAvailable;
    if (cmp < 0) return UpdateVersionRelation::OlderThanCurrent;
    return UpdateVersionRelation::UpToDate;
}

std::wstring NormalizeMirrorBaseUrl(const std::wstring& raw) {
    std::wstring s = raw;
    while (!s.empty() && (s.front() == L' ' || s.front() == L'\t')) s.erase(s.begin());
    while (!s.empty() && (s.back() == L' ' || s.back() == L'\t' || s.back() == L'/')) s.pop_back();
    if (s.empty()) return {};
    const std::wstring low = LowerWideAscii(s);
    if (low.rfind(L"http://", 0) != 0 && low.rfind(L"https://", 0) != 0) {
        s = L"https://" + s;
    }
    while (!s.empty() && s.back() == L'/') s.pop_back();
    return s;
}

std::wstring BuildMirroredAssetUrl(const std::wstring& raw_github_url, const std::wstring& mirror_base_url) {
    std::wstring asset = raw_github_url;
    while (!asset.empty() && asset.front() == L' ') asset.erase(asset.begin());
    while (!asset.empty() && asset.back() == L' ') asset.pop_back();
    const std::wstring base = NormalizeMirrorBaseUrl(mirror_base_url);
    if (base.empty() || asset.empty()) return asset;

    const std::wstring low_asset = LowerWideAscii(asset);
    const std::wstring low_base = LowerWideAscii(base);
    if (low_asset.rfind(low_base + L"/", 0) == 0) {
        return asset; // Already prefixed with this mirror
    }
    return base + L"/" + asset;
}

UpdateCheckResult ParseUpdateFeedJsonText(const std::string& body,
                                          const std::wstring& current_ver,
                                          const std::wstring& current_ts) {
    UpdateCheckResult r;
    std::string ver, url, sha, notes;

    // 1. Custom Nginx latest.json format: { "version": "2.9.22", "url": "...", "sha256": "...", "notes": "..." }
    if (ExtractJsonString(body, "version", ver) && ExtractJsonString(body, "url", url)) {
        const std::wstring wver = StripLeadingV(Utf8ToWide(ver));
        if (!IsValidSemVerString(wver)) {
            r.error = L"更新源返回的版本号格式无效";
            return r;
        }
        ExtractJsonString(body, "sha256", sha);
        ExtractJsonString(body, "notes", notes);
        std::wstring parsed_ts;
        ScoreBlinkExecutableAsset(url, parsed_ts);
        r.ok = !url.empty();
        r.latest_version = wver;
        r.build_timestamp = parsed_ts;
        r.download_url = Utf8ToWide(url);
        r.sha256 = Utf8ToWide(sha);
        r.release_notes = Utf8ToWide(notes);
        r.has_update = r.ok && (CompareBlinkVersionAndBuild(r.latest_version, r.build_timestamp, current_ver, current_ts) > 0);
        return r;
    }

    // 2. GitHub Releases API format: { "tag_name": "v2.9.22", "body": "...", "assets": [ { "browser_download_url": "..." } ] }
    if (ExtractJsonString(body, "tag_name", ver)) {
        const std::wstring wver = StripLeadingV(Utf8ToWide(ver));
        if (!IsValidSemVerString(wver)) {
            r.error = L"镜像或接口返回非有效版本号";
            return r;
        }
        ExtractJsonString(body, "body", notes);
        size_t search_pos = 0;
        std::string best_url;
        std::wstring best_ts;
        int best_score = 0;
        while (true) {
            const size_t p = body.find("\"browser_download_url\"", search_pos);
            if (p == std::string::npos) break;
            std::string cand;
            if (ExtractJsonString(body, "browser_download_url", cand, p)) {
                std::wstring cand_ts;
                const int score = ScoreBlinkExecutableAsset(cand, cand_ts);
                if (score > best_score ||
                    (score == best_score && score > 0 && cand_ts > best_ts)) {
                    best_score = score;
                    best_url = std::move(cand);
                    best_ts = std::move(cand_ts);
                }
            }
            search_pos = p + 22;
        }
        r.ok = !best_url.empty();
        r.latest_version = wver;
        r.build_timestamp = best_ts;
        r.download_url = Utf8ToWide(best_url);
        r.release_notes = Utf8ToWide(notes);
        r.has_update = r.ok && (CompareBlinkVersionAndBuild(r.latest_version, r.build_timestamp, current_ver, current_ts) > 0);
        if (!r.ok) r.error = L"未在发布页找到 Blink 可执行程序 (.exe)";
        return r;
    }

    r.error = L"无法解析更新信息 JSON";
    return r;
}

bool HasValidPeExecutableHeader(const void* data, size_t len) noexcept {
    if (!data || len < 512) return false;
    const auto* bytes = static_cast<const uint8_t*>(data);
    if (bytes[0] != 'M' || bytes[1] != 'Z') return false;
    uint32_t pe_off = 0;
    std::memcpy(&pe_off, bytes + 0x3C, sizeof(pe_off));
    if (pe_off < 0x40 || pe_off > 65536) return false;
    if (static_cast<size_t>(pe_off) + 4 <= len) {
        return bytes[pe_off] == 'P' && bytes[pe_off + 1] == 'E' &&
               bytes[pe_off + 2] == 0 && bytes[pe_off + 3] == 0;
    }
    return true;
}

bool VerifyDownloadedPeFile(const std::wstring& file_path) noexcept {
    HANDLE hf = CreateFileW(file_path.c_str(), GENERIC_READ, FILE_SHARE_READ,
                            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER fsz{};
    if (!GetFileSizeEx(hf, &fsz) || fsz.QuadPart < 4096) {
        CloseHandle(hf);
        return false;
    }
    uint8_t hdr[4096]{};
    DWORD got = 0;
    const DWORD to_read = static_cast<DWORD>(std::min<LONGLONG>(fsz.QuadPart, sizeof(hdr)));
    const bool read_ok = ReadFile(hf, hdr, to_read, &got, nullptr) != FALSE && got >= 512;
    CloseHandle(hf);
    return read_ok && HasValidPeExecutableHeader(hdr, got);
}

ChannelUpdateStatus CheckSingleChannelUpdateSync(core::UpdateChannel channel,
                                                 const std::wstring& custom_official_url,
                                                 const UpdateEndpointOverrides* overrides) {
    ChannelUpdateStatus st;
    st.channel = channel;
    const auto t0 = std::chrono::steady_clock::now();

    const std::wstring gh_api = (overrides && !overrides->github_api_url.empty())
        ? overrides->github_api_url
        : L"https://api.github.com/repos/Creeper-OF/Blink/releases/latest";
    const std::wstring gh_atom = (overrides && !overrides->github_atom_url.empty())
        ? overrides->github_atom_url
        : L"https://github.com/Creeper-OF/Blink/releases.atom";
    const std::wstring gh_raw = (overrides && !overrides->github_raw_base_url.empty())
        ? overrides->github_raw_base_url
        : L"https://raw.githubusercontent.com/Creeper-OF/Blink";

    if (channel == core::UpdateChannel::GitHub) {
        std::string body;
        std::wstring err;
        DWORD http_code = 0;
        if (HttpGetText(gh_api, body, err, &http_code, 5500)) {
            st.result = ParseUpdateFeedJsonText(body);
            if (st.result.ok) {
                st.result.resolved_node = L"GitHub 官方";
            }
        } else {
            if ((http_code == 403 || http_code == 429) &&
                TryResolveFromAtomAndRawHeader(gh_atom, gh_raw, L"", st.result)) {
                st.result.resolved_node = L"GitHub 官方 (Atom)";
            } else {
                st.result.ok = false;
                st.result.error = err.empty() ? L"GitHub 连接失败" : err;
            }
        }
    } else if (channel == core::UpdateChannel::GitHubMirror) {
        const auto& nodes = (overrides && !overrides->mirror_nodes.empty())
            ? overrides->mirror_nodes
            : BuiltinGithubMirrors();
        std::wstring last_err = L"镜像站暂不可用";
        for (const auto& [label, base_raw] : nodes) {
            const auto elapsed_s = std::chrono::duration_cast<std::chrono::seconds>(
                std::chrono::steady_clock::now() - t0).count();
            if (elapsed_s >= 9) {
                last_err = L"镜像站响应超时";
                break;
            }
            const std::wstring base = NormalizeMirrorBaseUrl(base_raw);
            if (base.empty()) continue;

            std::string body;
            std::wstring err;
            DWORD http_code = 0;
            const std::wstring mirrored_api = BuildMirroredAssetUrl(gh_api, base);
            if (HttpGetText(mirrored_api, body, err, &http_code, 4000)) {
                auto parsed = ParseUpdateFeedJsonText(body);
                if (parsed.ok && IsValidSemVerString(parsed.latest_version)) {
                    parsed.download_url = BuildMirroredAssetUrl(parsed.download_url, base);
                    parsed.resolved_node = label;
                    st.result = std::move(parsed);
                    break;
                }
                last_err = parsed.error.empty() ? L"镜像返回内容无效" : parsed.error;
            } else if ((http_code == 403 || http_code == 429) &&
                       TryResolveFromAtomAndRawHeader(gh_atom, gh_raw, base, st.result)) {
                st.result.resolved_node = label;
                break;
            } else if (!err.empty()) {
                last_err = err;
            }
        }
        if (!st.result.ok && st.result.error.empty()) {
            st.result.error = last_err;
        }
    } else {
        // UpdateChannel::OfficialSite — strictly probes Official Website without masking behind GitHub
        const std::wstring eff_url = (overrides && !overrides->official_base_url.empty())
            ? overrides->official_base_url
            : custom_official_url;
        const std::wstring base_dir = EnsureBaseDirUrl(eff_url);
        const std::wstring json_url = base_dir + L"latest.json";

        std::string body;
        std::wstring err;
        bool resolved = false;

        // 1. Nginx autoindex (JSON or HTML) directory auto-discovery
        if (HttpGetText(base_dir, body, err, nullptr, 5000)) {
            DiscoveredExe best;
            if (DiscoverLatestExeInDirListing(body, best)) {
                st.result.ok = true;
                st.result.latest_version = best.version;
                st.result.build_timestamp = best.timestamp;
                st.result.download_url = base_dir + best.filename;
                st.result.resolved_node = L"官方网站";
                st.result.has_update =
                    (CompareBlinkVersionAndBuild(best.version, best.timestamp, kAppVersion, kAppBuildTimestamp) > 0);
                const std::wstring ts_fmt = best.timestamp.substr(0, 4) + L"-" + best.timestamp.substr(4, 2) + L"-" +
                                            best.timestamp.substr(6, 2) + L" " + best.timestamp.substr(8, 2) + L":" +
                                            best.timestamp.substr(10, 2);
                st.result.release_notes = L"官网最新构建：" + best.filename + L"\n构建时间：" + ts_fmt;

                std::string jbody;
                std::wstring jerr;
                if (HttpGetText(json_url, jbody, jerr, nullptr, 3000)) {
                    auto jp = ParseUpdateFeedJsonText(jbody);
                    if (jp.ok && jp.latest_version == best.version) {
                        if (!jp.release_notes.empty()) st.result.release_notes = jp.release_notes;
                        if (!jp.sha256.empty() && jp.download_url == st.result.download_url) {
                            st.result.sha256 = jp.sha256;
                        }
                    }
                }
                resolved = true;
            }
        }

        // 2. Fallback: latest.json on Official Site
        if (!resolved) {
            std::string jbody;
            std::wstring jerr;
            if (HttpGetText(json_url, jbody, jerr, nullptr, 4500)) {
                auto parsed = ParseUpdateFeedJsonText(jbody);
                if (parsed.ok) {
                    parsed.resolved_node = L"官方网站";
                    st.result = std::move(parsed);
                    resolved = true;
                } else {
                    err = parsed.error;
                }
            } else if (err.empty()) {
                err = jerr;
            }
        }

        if (!resolved) {
            st.result.ok = false;
            st.result.error = err.empty() ? L"官网未找到更新包" : err;
        }
    }

    st.relation = ClassifyVersionAgainstCurrent(st.result, kAppVersion, kAppBuildTimestamp);
    st.result.has_update = (st.relation == UpdateVersionRelation::NewerAvailable);
    st.elapsed_ms = static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count());
    return st;
}

MultiChannelUpdateReport CheckAllUpdateChannelsSync(core::UpdateChannel preferred_channel,
                                                    const std::wstring& custom_official_url,
                                                    const UpdateEndpointOverrides* overrides) {
    MultiChannelUpdateReport rep;
    rep.preferred_channel = preferred_channel;

    std::thread threads[3];
    for (int i = 0; i < 3; ++i) {
        const auto ch = static_cast<core::UpdateChannel>(i);
        threads[i] = std::thread([&rep, i, ch, &custom_official_url, overrides]() {
            rep.channels[i] = CheckSingleChannelUpdateSync(ch, custom_official_url, overrides);
        });
    }
    for (auto& t : threads) {
        if (t.joinable()) t.join();
    }
    return rep;
}

UpdateCheckResult CheckForUpdateSync(const std::wstring& custom_feed_url, core::UpdateChannel channel) {
    const auto st = CheckSingleChannelUpdateSync(channel, custom_feed_url, nullptr);
    return st.result;
}

namespace {

bool DownloadSingleUrlToFile(const std::wstring& download_url,
                             const std::wstring& dst_path,
                             const std::function<void(int percent)>& on_progress,
                             std::wstring& out_err) {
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
    const DWORD access_type = IsLoopbackHost(host)
        ? WINHTTP_ACCESS_TYPE_NO_PROXY
        : WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY;

    HINTERNET hSess = WinHttpOpen(L"Blink-Updater/" BLINK_VERSION_WSTR, access_type,
                                  WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSess) { out_err = L"初始化下载会话失败"; return false; }
    WinHttpSetTimeouts(hSess, 5000, 8000, 12000, 12000);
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

            HANDLE hf = CreateFileW(dst_path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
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
                if (io_ok && done > 65536) {
                    if (VerifyDownloadedPeFile(dst_path)) {
                        dl_ok = true;
                    } else {
                        DeleteFileW(dst_path.c_str());
                        out_err = L"下载产物非有效 Windows 可执行程序（PE 校验未通过）";
                    }
                } else {
                    DeleteFileW(dst_path.c_str());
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
    return dl_ok;
}

} // namespace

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

    std::vector<std::wstring> candidate_urls;
    candidate_urls.push_back(download_url);

    // If downloading from a GitHub Mirror proxy URL, queue alternate mirror nodes for seamless failover
    std::wstring inner_gh;
    if (TryExtractWrappedGithubUrl(download_url, inner_gh)) {
        for (const auto& [_, base] : BuiltinGithubMirrors()) {
            const std::wstring alt = BuildMirroredAssetUrl(inner_gh, base);
            if (_wcsicmp(alt.c_str(), download_url.c_str()) != 0) {
                candidate_urls.push_back(alt);
            }
        }
        candidate_urls.push_back(inner_gh);
    }

    bool dl_ok = false;
    for (const auto& cand_url : candidate_urls) {
        if (DownloadSingleUrlToFile(cand_url, new_path, on_progress, out_err)) {
            dl_ok = true;
            break;
        }
    }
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

    std::wstring sub_line = L"当前版本：v" + std::wstring(kAppVersion) + L"   →   最新版本：v" + st->info.latest_version;
    if (!st->info.resolved_node.empty()) {
        sub_line += L"（渠道：" + st->info.resolved_node + L"）";
    }
    txt(sub_line, D2D1::RectF(20, 46, W - 20, 68), st->f_small.Get(), b_acc.Get());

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
                        st->status_text = L"正在连接更新渠道并下载新版本…";
                        SetTimer(hwnd, kTimerUpdTimeout, 15000, nullptr);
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
                st->status_text = L"更新失败（连接服务器超时或网络中断）";
                RenderUpdateDlg(st);
                return 0;
            }
            break;
        case kMsgUpdProgress:
            if (st && st->downloading && static_cast<uint32_t>(lp) == st->attempt_gen) {
                SetTimer(hwnd, kTimerUpdTimeout, 15000, nullptr);
                st->progress_pct = static_cast<int>(wp);
                st->status_text = (st->progress_pct >= 100)
                    ? L"校验 PE 签名并原地替换程序中，即将自动重启…"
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
                    st->status_text = err.empty() ? L"更新失败，请切换更新渠道或稍后重试" : err;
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

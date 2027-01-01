#ifndef BLINK_VERSION_WSTR
#define BLINK_VERSION_WSTR L"2.9.23"
#endif
#include "Blink/Remote/RemoteClient.h"
#include "RemoteInternal.h"
#include "Blink/Core/FileBrowser.h"
#include "Blink/Core/Logger.h"

#include <algorithm>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <fstream>
#include <functional>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <windows.h>
#include <winhttp.h>

namespace blink::remote {

namespace {

using detail::Base64Encode;
using detail::UrlEncodePath;
using detail::Utf8ToWide;
using detail::WideToUtf8;

std::string UrlDecodeUtf8(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    auto hex = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '%' && i + 2 < in.size()) {
            const int hi = hex(in[i + 1]);
            const int lo = hex(in[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(in[i]);
    }
    return out;
}

std::string XmlUnescape(const std::string& in) {
    if (in.find('&') == std::string::npos) return in;
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '&') {
            if (in.compare(i, 5, "&amp;") == 0) { out.push_back('&'); i += 4; continue; }
            if (in.compare(i, 4, "&lt;") == 0) { out.push_back('<'); i += 3; continue; }
            if (in.compare(i, 4, "&gt;") == 0) { out.push_back('>'); i += 3; continue; }
            if (in.compare(i, 6, "&quot;") == 0) { out.push_back('"'); i += 5; continue; }
            if (in.compare(i, 6, "&apos;") == 0) { out.push_back('\''); i += 5; continue; }
        }
        out.push_back(in[i]);
    }
    return out;
}

struct ParsedUrl {
    bool ok = false;
    bool is_https = false;
    bool explicit_port_in_url = false;
    std::wstring host;
    INTERNET_PORT port = 80;
    std::wstring path;
};

bool UrlAuthorityHasExplicitPort(const std::wstring& raw_url) {
    const size_t scheme_end = raw_url.find(L"://");
    const size_t auth_start = (scheme_end == std::wstring::npos) ? 0 : (scheme_end + 3);
    const size_t slash_pos = raw_url.find_first_of(L"/?#", auth_start);
    const std::wstring authority = (slash_pos == std::wstring::npos)
        ? raw_url.substr(auth_start)
        : raw_url.substr(auth_start, slash_pos - auth_start);
    if (authority.empty()) return false;
    const size_t rbracket = authority.find(L']');
    if (rbracket != std::wstring::npos) {
        return authority.find(L':', rbracket + 1) != std::wstring::npos;
    }
    return authority.find(L':') != std::wstring::npos;
}

ParsedUrl ParseEndpointUrl(const std::wstring& raw_url) {
    ParsedUrl u;
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256]{};
    wchar_t path[2048]{};
    wchar_t extra[512]{};
    uc.lpszHostName = host;
    uc.dwHostNameLength = static_cast<DWORD>(std::size(host));
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = static_cast<DWORD>(std::size(path));
    uc.lpszExtraInfo = extra;
    uc.dwExtraInfoLength = static_cast<DWORD>(std::size(extra));
    if (!WinHttpCrackUrl(raw_url.c_str(), 0, 0, &uc)) return u;
    u.ok = (uc.nScheme == INTERNET_SCHEME_HTTP || uc.nScheme == INTERNET_SCHEME_HTTPS);
    u.is_https = (uc.nScheme == INTERNET_SCHEME_HTTPS);
    u.explicit_port_in_url = UrlAuthorityHasExplicitPort(raw_url);
    u.host = host;
    u.port = uc.nPort;
    u.path = (path[0] ? std::wstring(path) : std::wstring(L"/")) + std::wstring(extra);
    return u;
}

std::wstring CombineUrlPath(const std::wstring& base_path, const std::wstring& rel_path) {
    std::wstring p = base_path;
    while (p.size() > 1 && p.back() == L'/') p.pop_back();
    std::wstring r = rel_path;
    for (auto& ch : r) if (ch == L'\\') ch = L'/';
    if (r.empty() || r == L"/") return p.empty() ? L"/" : p;
    if (r.front() != L'/') r.insert(r.begin(), L'/');
    if (p.empty() || p == L"/") return r;
    return p + r;
}

std::wstring BuildTargetUrl(const ResolvedWebDavEndpoint& base, const std::wstring& remote_path) {
    const std::wstring scheme = base.is_https ? L"https://" : L"http://";
    return scheme + base.host + L":" + std::to_wstring(base.port) +
           UrlEncodePath(CombineUrlPath(base.base_path, remote_path));
}

struct WinHttpPoolState {
    std::mutex mu;
    HINTERNET sess_no_proxy = nullptr;
    HINTERNET sess_auto_proxy = nullptr;
    std::unordered_map<std::wstring, HINTERNET> conns;
};

WinHttpPoolState& HttpPool() {
    static WinHttpPoolState s;
    return s;
}

struct HttpResponse {
    bool ok = false;
    DWORD status = 0;
    std::string body;
    std::wstring error;
};

using UploadChunkReader = std::function<bool(void* buf, size_t max_len, size_t& out_read)>;
using DownloadChunkWriter = std::function<bool(const void* data, size_t len, uint64_t total_hint)>;

HttpResponse ExecuteWinHttp(const RemoteProfile& prof, const wchar_t* verb,
                            const std::wstring& target_url,
                            const std::wstring& extra_headers,
                            const void* upload_data, DWORD upload_len,
                            const std::wstring* download_file_path = nullptr,
                            const std::wstring* upload_file_path = nullptr,
                            const DownloadChunkWriter* download_sink = nullptr,
                            const UploadChunkReader* upload_source = nullptr,
                            uint64_t upload_source_total = 0,
                            bool upload_source_known_total = false) {
    HttpResponse res;
    const ULONGLONG req_t0 = GetTickCount64();
    std::wstring cur_url = target_url;
    const ParsedUrl orig = ParseEndpointUrl(target_url);

    HANDLE hUpFile = INVALID_HANDLE_VALUE;
    uint64_t stream_up_total = 0;
    if (upload_file_path) {
        hUpFile = CreateFileW(upload_file_path->c_str(), GENERIC_READ,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (hUpFile == INVALID_HANDLE_VALUE) {
            res.error = L"无法读取待上传本地文件";
            return res;
        }
        LARGE_INTEGER fsz{};
        if (!GetFileSizeEx(hUpFile, &fsz) || fsz.QuadPart < 0) {
            CloseHandle(hUpFile);
            res.error = L"无法获取待上传本地文件大小";
            return res;
        }
        stream_up_total = static_cast<uint64_t>(fsz.QuadPart);
    } else if (upload_source) {
        stream_up_total = upload_source_total;
    }

    auto close_up_file = [&]() {
        if (hUpFile != INVALID_HANDLE_VALUE) {
            CloseHandle(hUpFile);
            hUpFile = INVALID_HANDLE_VALUE;
        }
    };

    if (blink::core::IsFullLogEnabled()) {
        const uint64_t log_up_bytes = (upload_file_path || upload_source)
            ? stream_up_total : static_cast<uint64_t>(upload_len);
        blink::core::SetLastRemoteOp(std::wstring(L"WebDAV ") + verb + L" " + orig.host + orig.path);
        blink::core::LogLine(L"WEBDAV", std::wstring(L"REQ ") + verb + L" host=" + orig.host +
            L":" + std::to_wstring(orig.port) + L" path=" + orig.path +
            L" https=" + (orig.is_https ? L"1" : L"0") + L" upload_bytes=" + std::to_wstring(log_up_bytes));
    }
    if (!orig.ok) {
        close_up_file();
        res.error = L"WebDAV URL 格式无效";
        return res;
    }
    if (!orig.is_https && !prof.allow_http) {
        close_up_file();
        res.error = L"当前连接未开启「允许 HTTP」选项（请使用 HTTPS 或在连接设置中勾选允许局域网 HTTP）";
        return res;
    }

    const bool is_transfer = (upload_file_path != nullptr || download_file_path != nullptr ||
                              download_sink != nullptr || upload_source != nullptr);

    std::vector<char> stream_buf;
    if (upload_file_path || upload_source) {
        stream_buf.resize(65536);
    }

    bool retried_stale_conn = false;
    for (int hop = 0; hop < 5; ++hop) {
        ParsedUrl u = ParseEndpointUrl(cur_url);
        if (!u.ok) { res.error = L"重定向地址无效"; break; }
        if (hop == 0 && prof.port > 0 && !u.explicit_port_in_url) {
            u.port = prof.port;
        }
        if (orig.is_https && !u.is_https) {
            res.error = L"已阻止不安全的 HTTPS -> HTTP 降级重定向";
            break;
        }

        HINTERNET hConn = detail::AcquirePooledWinHttpConnect(u.host, u.port, u.is_https);
        if (!hConn) { res.error = L"无法连接到服务器"; break; }

        const DWORD req_flags = u.is_https ? WINHTTP_FLAG_SECURE : 0;
        HINTERNET hReq = WinHttpOpenRequest(hConn, verb, u.path.c_str(), nullptr,
                                            WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, req_flags);
        if (!hReq) {
            res.error = L"创建 HTTP 请求失败";
            break;
        }

        WinHttpSetTimeouts(hReq,
                           is_transfer ? 8000 : 4000,
                           is_transfer ? 10000 : 5000,
                           is_transfer ? 120000 : 15000,
                           is_transfer ? 120000 : 20000);

        DWORD disable_red = WINHTTP_DISABLE_REDIRECTS;
        WinHttpSetOption(hReq, WINHTTP_OPTION_DISABLE_FEATURE, &disable_red, sizeof(disable_red));

        if (u.is_https && prof.allow_self_signed) {
            DWORD sec = SECURITY_FLAG_IGNORE_UNKNOWN_CA | SECURITY_FLAG_IGNORE_CERT_CN_INVALID |
                        SECURITY_FLAG_IGNORE_CERT_DATE_INVALID;
            WinHttpSetOption(hReq, WINHTTP_OPTION_SECURITY_FLAGS, &sec, sizeof(sec));
        }

        std::wstring hdrs = extra_headers;
        const bool same_host = (_wcsicmp(u.host.c_str(), orig.host.c_str()) == 0 && u.port == orig.port);
        if (same_host && !prof.username.empty()) {
            const std::string creds = WideToUtf8(prof.username) + ":" + WideToUtf8(prof.password);
            hdrs += L"Authorization: Basic " + Utf8ToWide(Base64Encode(creds)) + L"\r\n";
        }
        const bool use_chunked_up =
            (upload_file_path != nullptr && stream_up_total > 0xFFFFFFFFULL) ||
            (upload_source != nullptr && (!upload_source_known_total || stream_up_total > 0xFFFFFFFFULL));
        if (use_chunked_up) {
            hdrs += L"Transfer-Encoding: chunked\r\n";
        }
        if (_wcsicmp(verb, L"PUT") == 0) {
            hdrs += L"Connection: close\r\n";
        }
        if (!hdrs.empty()) {
            WinHttpAddRequestHeaders(hReq, hdrs.c_str(), static_cast<DWORD>(-1),
                                     WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
        }

        DWORD write_err = 0;
        auto write_all_winhttp = [&](const char* ptr, DWORD len) -> bool {
            DWORD off = 0;
            while (off < len) {
                DWORD written = 0;
                if (!WinHttpWriteData(hReq, ptr + off, len - off, &written)) {
                    write_err = GetLastError();
                    return false;
                }
                off += written;
            }
            return true;
        };

        BOOL sent = FALSE;
        bool stream_write_ok = true;
        if (upload_file_path) {
            LARGE_INTEGER zero{};
            SetFilePointerEx(hUpFile, zero, nullptr, FILE_BEGIN);
            const DWORD total_dw = use_chunked_up
                ? WINHTTP_IGNORE_REQUEST_TOTAL_LENGTH
                : static_cast<DWORD>(stream_up_total);
            sent = WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                      WINHTTP_NO_REQUEST_DATA, 0, total_dw, 0);
            if (sent) {
                uint64_t rem = stream_up_total;
                while (rem > 0) {
                    const DWORD want = static_cast<DWORD>(std::min<uint64_t>(rem, stream_buf.size()));
                    DWORD got = 0;
                    if (!ReadFile(hUpFile, stream_buf.data(), want, &got, nullptr) || got == 0) {
                        stream_write_ok = false;
                        break;
                    }
                    if (use_chunked_up) {
                        char chdr[32]{};
                        const int chdr_len = std::snprintf(chdr, sizeof(chdr), "%lx\r\n", static_cast<unsigned long>(got));
                        if (chdr_len <= 0 ||
                            !write_all_winhttp(chdr, static_cast<DWORD>(chdr_len)) ||
                            !write_all_winhttp(stream_buf.data(), got) ||
                            !write_all_winhttp("\r\n", 2)) {
                            stream_write_ok = false;
                            break;
                        }
                    } else if (!write_all_winhttp(stream_buf.data(), got)) {
                        stream_write_ok = false;
                        break;
                    }
                    rem -= got;
                }
                if (stream_write_ok && use_chunked_up) {
                    if (!write_all_winhttp("0\r\n\r\n", 5)) {
                        stream_write_ok = false;
                    }
                }
            }
        } else if (upload_source) {
            const DWORD total_dw = use_chunked_up
                ? WINHTTP_IGNORE_REQUEST_TOTAL_LENGTH
                : static_cast<DWORD>(stream_up_total);
            sent = WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                      WINHTTP_NO_REQUEST_DATA, 0, total_dw, 0);
            if (sent) {
                for (;;) {
                    size_t got = 0;
                    if (!(*upload_source)(stream_buf.data(), stream_buf.size(), got)) {
                        stream_write_ok = false;
                        break;
                    }
                    if (got == 0) break;
                    if (use_chunked_up) {
                        char chdr[32]{};
                        const int chdr_len = std::snprintf(chdr, sizeof(chdr), "%lx\r\n", static_cast<unsigned long>(got));
                        if (chdr_len <= 0 ||
                            !write_all_winhttp(chdr, static_cast<DWORD>(chdr_len)) ||
                            !write_all_winhttp(stream_buf.data(), static_cast<DWORD>(got)) ||
                            !write_all_winhttp("\r\n", 2)) {
                            stream_write_ok = false;
                            break;
                        }
                    } else if (!write_all_winhttp(stream_buf.data(), static_cast<DWORD>(got))) {
                        stream_write_ok = false;
                        break;
                    }
                }
                if (stream_write_ok && use_chunked_up) {
                    if (!write_all_winhttp("0\r\n\r\n", 5)) {
                        stream_write_ok = false;
                    }
                }
            }
        } else {
            sent = WinHttpSendRequest(
                hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                const_cast<void*>(upload_data), upload_len, upload_len, 0);
        }

        if (!sent || !stream_write_ok || !WinHttpReceiveResponse(hReq, nullptr)) {
            const DWORD err = (write_err != 0) ? write_err : GetLastError();
            WinHttpCloseHandle(hReq);
            if (!retried_stale_conn && upload_source == nullptr &&
                (err == ERROR_WINHTTP_CONNECTION_ERROR || err == ERROR_WINHTTP_RESEND_REQUEST ||
                 err == ERROR_WINHTTP_INVALID_SERVER_RESPONSE)) {
                retried_stale_conn = true;
                --hop;
                continue;
            }
            res.error = (err == ERROR_WINHTTP_SECURE_FAILURE)
                ? L"HTTPS 证书校验未通过（如为自签证书，请勾选「信任自签证书」）"
                : (L"网络请求失败 (WinHTTP " + std::to_wstring(err) + L")");
            if (blink::core::IsFullLogEnabled()) {
                blink::core::LogLine(L"WEBDAV", std::wstring(L"ERR ") + verb + L" host=" + u.host +
                    L" winhttp_err=" + std::to_wstring(err) +
                    L" dt=" + std::to_wstring(GetTickCount64() - req_t0) + L"ms");
            }
            break;
        }

        DWORD status = 0, st_sz = sizeof(status);
        WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status, &st_sz, WINHTTP_NO_HEADER_INDEX);
        res.status = status;

        if ((status == 301 || status == 302 || status == 303 || status == 307 || status == 308) &&
            upload_source == nullptr) {
            wchar_t loc[2048]{};
            DWORD loc_sz = sizeof(loc);
            if (WinHttpQueryHeaders(hReq, WINHTTP_QUERY_LOCATION, WINHTTP_HEADER_NAME_BY_INDEX,
                                    loc, &loc_sz, WINHTTP_NO_HEADER_INDEX)) {
                cur_url = loc;
                if (!cur_url.starts_with(L"http://") && !cur_url.starts_with(L"https://")) {
                    const std::wstring scheme = u.is_https ? L"https://" : L"http://";
                    cur_url = scheme + u.host + L":" + std::to_wstring(u.port) +
                              (cur_url.starts_with(L"/") ? cur_url : (L"/" + cur_url));
                }
                WinHttpCloseHandle(hReq);
                continue;
            }
        }

        uint64_t total_hint = 0;
        if (download_sink && status >= 200 && status < 300) {
            wchar_t cl_buf[64]{};
            DWORD cl_sz = sizeof(cl_buf);
            if (WinHttpQueryHeaders(hReq, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX,
                                    cl_buf, &cl_sz, WINHTTP_NO_HEADER_INDEX)) {
                total_hint = _wcstoui64(cl_buf, nullptr, 10);
            }
        }

        std::ofstream dl_out;
        if (download_file_path && status >= 200 && status < 300) {
            dl_out.open(*download_file_path, std::ios::binary | std::ios::trunc);
            if (!dl_out.is_open()) {
                WinHttpCloseHandle(hReq);
                res.ok = false;
                res.error = L"无法创建本地目标文件";
                break;
            }
        }

        char buf[65536];
        DWORD avail = 0;
        bool sink_aborted = false;
        while (WinHttpQueryDataAvailable(hReq, &avail) && avail > 0) {
            DWORD got = 0;
            const DWORD want = std::min<DWORD>(avail, sizeof(buf));
            if (!WinHttpReadData(hReq, buf, want, &got) || got == 0) break;
            if (dl_out.is_open()) {
                dl_out.write(buf, got);
            } else if (download_sink && status >= 200 && status < 300) {
                if (!(*download_sink)(buf, got, total_hint)) {
                    sink_aborted = true;
                    break;
                }
            } else if (res.body.size() < 8 * 1024 * 1024) {
                res.body.append(buf, got);
            }
        }

        WinHttpCloseHandle(hReq);
        res.ok = (status >= 200 && status < 300) &&
                 (!download_file_path || dl_out.good()) &&
                 !sink_aborted;
        if (!res.ok && res.error.empty()) {
            if (sink_aborted) {
                res.error = L"流式读取已中止或超出大小限制";
            } else if (download_file_path && !dl_out.good()) {
                res.error = L"写入本地文件失败";
            } else if (status == 401) {
                res.error = L"WebDAV 身份认证失败 (HTTP 401)，请检查用户名和密码";
            } else if (status == 412) {
                res.error = L"目标文件已存在 (HTTP 412)";
            } else {
                res.error = L"服务器返回 HTTP " + std::to_wstring(status);
            }
        }
        if (blink::core::IsFullLogEnabled()) {
            blink::core::LogLine(L"WEBDAV", std::wstring(L"RESP ") + verb + L" status=" + std::to_wstring(status) +
                L" ok=" + (res.ok ? L"1" : L"0") + L" body_bytes=" + std::to_wstring(res.body.size()) +
                L" dt=" + std::to_wstring(GetTickCount64() - req_t0) + L"ms");
        }
        break;
    }

    close_up_file();
    return res;
}

std::string ExtractTagValue(const std::string& xml, const std::string& tag_local, size_t start, size_t end) {
    std::string low = xml.substr(start, end - start);
    for (auto& c : low) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');

    size_t pos = 0;
    while ((pos = low.find(tag_local, pos)) != std::string::npos) {
        if (pos > 0 && (low[pos - 1] == '<' || low[pos - 1] == ':')) {
            const size_t gt = low.find('>', pos + tag_local.size());
            if (gt != std::string::npos && (gt == pos + tag_local.size() || low[pos + tag_local.size()] == ' ')) {
                const size_t close_tag = low.find(tag_local + ">", gt + 1);
                if (close_tag != std::string::npos) {
                    const size_t lt = low.rfind('<', close_tag);
                    if (lt != std::string::npos && lt > gt) {
                        return xml.substr(start + gt + 1, lt - (gt + 1));
                    }
                }
            }
        }
        pos += tag_local.size();
    }
    return {};
}

bool TryParseContentRangeTotal(const wchar_t* cr, uint64_t& out_total) noexcept {
    out_total = 0;
    if (!cr || !*cr) return false;
    const wchar_t* slash = std::wcschr(cr, L'/');
    if (!slash || !*(slash + 1) || *(slash + 1) == L'*') return false;
    wchar_t* endp = nullptr;
    const uint64_t v = _wcstoui64(slash + 1, &endp, 10);
    if (endp == slash + 1) return false;
    out_total = v;
    return true;
}

} // namespace

namespace detail {

bool IsPrivateLanOrLoopbackHost(const std::wstring& host) {
    if (host.empty()) return false;
    if (_wcsicmp(host.c_str(), L"localhost") == 0 || host == L"::1" || host == L"[::1]") return true;
    if (host.starts_with(L"127.") || host.starts_with(L"10.") ||
        host.starts_with(L"192.168.") || host.starts_with(L"169.254.")) {
        return true;
    }
    if (host.starts_with(L"172.")) {
        const size_t dot2 = host.find(L'.', 4);
        if (dot2 != std::wstring::npos) {
            const int b = _wtoi(host.substr(4, dot2 - 4).c_str());
            if (b >= 16 && b <= 31) return true;
        }
    }
    if (host.ends_with(L".local") || host.ends_with(L".lan") || host.ends_with(L".home")) return true;
    return false;
}

HINTERNET AcquirePooledWinHttpConnect(const std::wstring& host, INTERNET_PORT port, bool is_https) {
    if (host.empty()) return nullptr;
    const bool no_proxy = IsPrivateLanOrLoopbackHost(host);

    std::wstring low_host = host;
    for (wchar_t& ch : low_host) {
        if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch - L'A' + L'a');
    }
    const std::wstring key = std::wstring(is_https ? L"s|" : L"h|") + (no_proxy ? L"np|" : L"ap|") +
                             low_host + L":" + std::to_wstring(port);

    auto& pool = HttpPool();
    std::lock_guard<std::mutex> lock(pool.mu);
    auto it = pool.conns.find(key);
    if (it != pool.conns.end() && it->second != nullptr) {
        return it->second;
    }

    HINTERNET& sess = no_proxy ? pool.sess_no_proxy : pool.sess_auto_proxy;
    if (!sess) {
        const DWORD access = no_proxy ? WINHTTP_ACCESS_TYPE_NO_PROXY : WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY;
        sess = WinHttpOpen(L"BlinkV2/" BLINK_VERSION_WSTR, access,
                           WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (!sess) return nullptr;
        DWORD max_conns = 24;
        WinHttpSetOption(sess, WINHTTP_OPTION_MAX_CONNS_PER_SERVER, &max_conns, sizeof(max_conns));
    }

    HINTERNET hConn = WinHttpConnect(sess, host.c_str(), port, 0);
    if (hConn) {
        pool.conns[key] = hConn;
    }
    return hConn;
}

void ShutdownWinHttpPool() {
    auto& pool = HttpPool();
    std::lock_guard<std::mutex> lock(pool.mu);
    for (auto& [_, hc] : pool.conns) {
        if (hc) WinHttpCloseHandle(hc);
    }
    pool.conns.clear();
    if (pool.sess_no_proxy) {
        WinHttpCloseHandle(pool.sess_no_proxy);
        pool.sess_no_proxy = nullptr;
    }
    if (pool.sess_auto_proxy) {
        WinHttpCloseHandle(pool.sess_auto_proxy);
        pool.sess_auto_proxy = nullptr;
    }
}

RemotePartialReadResult WebDavReadHeaderBytes(
    const RemoteProfile& prof,
    const std::wstring& remote_path,
    size_t max_bytes,
    uint64_t known_file_size) {
    RemotePartialReadResult out;
    const uint64_t desired = (known_file_size > 0)
        ? std::min<uint64_t>(max_bytes, known_file_size)
        : static_cast<uint64_t>(max_bytes);
    const size_t cap = std::clamp<size_t>(static_cast<size_t>(desired), 1, 16ULL * 1024ULL * 1024ULL);
    const auto base = ResolveWebDavEndpoint(prof);
    if (!base.ok) return out;
    if (!base.is_https && !prof.allow_http) return out;

    std::wstring cur_url = BuildTargetUrl(base, remote_path);
    const ParsedUrl orig = ParseEndpointUrl(cur_url);
    if (!orig.ok) return out;

    bool retried_stale = false;
    for (int hop = 0; hop < 4; ++hop) {
        ParsedUrl u = ParseEndpointUrl(cur_url);
        if (!u.ok) break;
        if (hop == 0 && prof.port > 0 && !u.explicit_port_in_url) {
            u.port = prof.port;
        }
        if (orig.is_https && !u.is_https) break;

        HINTERNET hConn = AcquirePooledWinHttpConnect(u.host, u.port, u.is_https);
        if (!hConn) {
            out.disconnected = true;
            break;
        }

        const DWORD req_flags = u.is_https ? WINHTTP_FLAG_SECURE : 0;
        HINTERNET hReq = WinHttpOpenRequest(hConn, L"GET", u.path.c_str(), nullptr,
                                            WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, req_flags);
        if (!hReq) break;

        WinHttpSetTimeouts(hReq, 3000, 4000, 10000, 12000);
        DWORD disable_red = WINHTTP_DISABLE_REDIRECTS;
        WinHttpSetOption(hReq, WINHTTP_OPTION_DISABLE_FEATURE, &disable_red, sizeof(disable_red));

        if (u.is_https && prof.allow_self_signed) {
            DWORD sec = SECURITY_FLAG_IGNORE_UNKNOWN_CA | SECURITY_FLAG_IGNORE_CERT_CN_INVALID |
                        SECURITY_FLAG_IGNORE_CERT_DATE_INVALID;
            WinHttpSetOption(hReq, WINHTTP_OPTION_SECURITY_FLAGS, &sec, sizeof(sec));
        }

        std::wstring hdrs = L"Range: bytes=0-" + std::to_wstring(cap - 1) + L"\r\n";
        const bool same_host = (_wcsicmp(u.host.c_str(), orig.host.c_str()) == 0 && u.port == orig.port);
        if (same_host && !prof.username.empty()) {
            const std::string creds = WideToUtf8(prof.username) + ":" + WideToUtf8(prof.password);
            hdrs += L"Authorization: Basic " + Utf8ToWide(Base64Encode(creds)) + L"\r\n";
        }
        WinHttpAddRequestHeaders(hReq, hdrs.c_str(), static_cast<DWORD>(-1),
                                 WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);

        if (!WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
            !WinHttpReceiveResponse(hReq, nullptr)) {
            const DWORD err = GetLastError();
            WinHttpCloseHandle(hReq);
            if (!retried_stale && (err == ERROR_WINHTTP_CONNECTION_ERROR || err == ERROR_WINHTTP_RESEND_REQUEST)) {
                retried_stale = true;
                --hop;
                continue;
            }
            out.disconnected = true;
            break;
        }

        DWORD status = 0, st_sz = sizeof(status);
        WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status, &st_sz, WINHTTP_NO_HEADER_INDEX);
        out.status_code = status;

        if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) {
            wchar_t loc[2048]{};
            DWORD loc_sz = sizeof(loc);
            if (WinHttpQueryHeaders(hReq, WINHTTP_QUERY_LOCATION, WINHTTP_HEADER_NAME_BY_INDEX,
                                    loc, &loc_sz, WINHTTP_NO_HEADER_INDEX)) {
                cur_url = loc;
                if (!cur_url.starts_with(L"http://") && !cur_url.starts_with(L"https://")) {
                    const std::wstring scheme = u.is_https ? L"https://" : L"http://";
                    cur_url = scheme + u.host + L":" + std::to_wstring(u.port) +
                              (cur_url.starts_with(L"/") ? cur_url : (L"/" + cur_url));
                }
                WinHttpCloseHandle(hReq);
                continue;
            }
        }

        if (status == 416) {
            wchar_t cr_buf[128]{};
            DWORD cr_sz = sizeof(cr_buf);
            uint64_t total_len = 0;
            if (WinHttpQueryHeaders(hReq, WINHTTP_QUERY_CONTENT_RANGE, WINHTTP_HEADER_NAME_BY_INDEX,
                                    cr_buf, &cr_sz, WINHTTP_NO_HEADER_INDEX) &&
                TryParseContentRangeTotal(cr_buf, total_len) && total_len == 0) {
                WinHttpCloseHandle(hReq);
                out.ok = true;
                out.is_complete_file = true;
                out.total_file_size = 0;
                return out;
            }
            WinHttpCloseHandle(hReq);
            return out;
        }

        if (status != 200 && status != 206) {
            out.auth_failed = (status == 401);
            out.not_found = (status == 404);
            WinHttpCloseHandle(hReq);
            return out;
        }

        uint64_t cr_total = 0;
        bool has_cr_total = false;
        if (status == 206) {
            wchar_t cr_buf[128]{};
            DWORD cr_sz = sizeof(cr_buf);
            if (WinHttpQueryHeaders(hReq, WINHTTP_QUERY_CONTENT_RANGE, WINHTTP_HEADER_NAME_BY_INDEX,
                                    cr_buf, &cr_sz, WINHTTP_NO_HEADER_INDEX)) {
                has_cr_total = TryParseContentRangeTotal(cr_buf, cr_total);
            }
        }

        uint64_t cl_len = 0;
        bool has_cl = false;
        {
            wchar_t cl_buf[64]{};
            DWORD cl_sz = sizeof(cl_buf);
            if (WinHttpQueryHeaders(hReq, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX,
                                    cl_buf, &cl_sz, WINHTTP_NO_HEADER_INDEX)) {
                cl_len = _wcstoui64(cl_buf, nullptr, 10);
                has_cl = true;
            }
        }

        const size_t reserve_n = has_cl
            ? static_cast<size_t>(std::min<uint64_t>(cl_len, cap))
            : std::min<size_t>(cap, 131072);
        out.bytes.reserve(reserve_n);

        char buf[32768];
        DWORD avail = 0;
        bool reached_eof = false;
        while (out.bytes.size() < cap) {
            if (!WinHttpQueryDataAvailable(hReq, &avail)) break;
            if (avail == 0) {
                reached_eof = true;
                break;
            }
            const size_t rem_cap = cap - out.bytes.size();
            const DWORD want = static_cast<DWORD>(std::min<size_t>(static_cast<size_t>(avail), std::min<size_t>(sizeof(buf), rem_cap)));
            DWORD got = 0;
            if (!WinHttpReadData(hReq, buf, want, &got)) break;
            if (got == 0) {
                reached_eof = true;
                break;
            }
            out.bytes.append(buf, got);
        }

        // If status == 206 (or 200 with Content-Length <= cap), draining cleanly preserves the warm Keep-Alive socket!
        // If a naive server ignored Range and returned 200 OK with megabytes remaining, closing hReq aborts immediately!
        WinHttpCloseHandle(hReq);

        out.ok = true;
        if (status == 206) {
            if (has_cr_total) {
                out.total_file_size = cr_total;
                out.is_complete_file = (out.bytes.size() >= cr_total);
            } else {
                out.is_complete_file = (out.bytes.size() < cap);
                if (out.is_complete_file) out.total_file_size = out.bytes.size();
            }
        } else { // 200 OK
            if (has_cl) {
                out.total_file_size = cl_len;
                out.is_complete_file = (cl_len <= cap && out.bytes.size() == cl_len);
            } else {
                out.is_complete_file = (reached_eof && out.bytes.size() < cap);
                if (out.is_complete_file) out.total_file_size = out.bytes.size();
            }
        }
        return out;
    }
    return out;
}

RemoteHeaderOrFullResult WebDavReadHeaderOrResumeFull(
    const RemoteProfile& prof,
    const std::wstring& remote_path,
    size_t header_bytes,
    uint64_t max_full_bytes,
    uint64_t known_file_size,
    const RemoteHeaderInspectCallback& should_resume_full,
    RemoteProgressCallback progress) {
    RemoteHeaderOrFullResult res;
    if (progress && !progress(0, known_file_size)) {
        res.cancelled = true;
        return res;
    }
    const RemotePartialReadResult hdr = WebDavReadHeaderBytes(prof, remote_path, header_bytes, known_file_size);
    res.wire_bytes_transferred += hdr.bytes.size();
    res.status_code = hdr.status_code;
    res.not_found = hdr.not_found;
    res.disconnected = hdr.disconnected;
    res.auth_failed = hdr.auth_failed;
    if (!hdr.ok) {
        return res;
    }

    res.total_file_size = (hdr.total_file_size > 0) ? hdr.total_file_size : known_file_size;
    res.is_complete_file = hdr.is_complete_file;
    res.bytes = std::move(hdr.bytes);

    if (res.is_complete_file) {
        res.ok = true;
        res.stopped_after_header = true;
        return res;
    }

    if (progress && !progress(res.bytes.size(), res.total_file_size)) {
        res.bytes.clear();
        res.cancelled = true;
        return res;
    }

    const bool want_tail = should_resume_full && should_resume_full(res.bytes, false, res.total_file_size);
    if (!want_tail) {
        res.ok = true;
        res.stopped_after_header = true;
        return res;
    }

    if ((res.total_file_size > 0 && res.total_file_size > max_full_bytes) ||
        res.bytes.size() >= max_full_bytes) {
        return res;
    }

    const auto base = ResolveWebDavEndpoint(prof);
    if (!base.ok) return res;
    const std::wstring url = BuildTargetUrl(base, remote_path);
    const size_t resume_off = res.bytes.size();
    const std::wstring range_hdr = L"Range: bytes=" + std::to_wstring(resume_off) + L"-\r\n";

    std::string tail_buf;
    if (res.total_file_size > resume_off) {
        tail_buf.reserve(static_cast<size_t>(res.total_file_size - resume_off));
    }
    bool user_cancelled = false;
    const std::function<bool(const void*, size_t, uint64_t)> tail_sink =
        [&](const void* data, size_t len, uint64_t /*total_hint*/) -> bool {
            if (progress && !progress(resume_off + tail_buf.size() + len, res.total_file_size)) {
                user_cancelled = true;
                return false;
            }
            if (tail_buf.size() + len > max_full_bytes) return false;
            tail_buf.append(static_cast<const char*>(data), len);
            return true;
        };

    const auto http = ExecuteWinHttp(prof, L"GET", url, range_hdr, nullptr, 0, nullptr, nullptr, &tail_sink);
    res.wire_bytes_transferred += tail_buf.size();
    res.status_code = http.status;
    if (user_cancelled) {
        res.bytes.clear();
        res.cancelled = true;
        return res;
    }

    if (http.ok && http.status == 206) {
        if (res.bytes.size() + tail_buf.size() > max_full_bytes) return res;
        res.bytes.append(tail_buf);
        res.total_file_size = res.bytes.size();
        res.is_complete_file = true;
        res.ok = true;
    } else if (http.ok && http.status == 200) {
        // Server ignored Range and returned the full entity: replace prefix instead of duplicating it
        res.bytes = std::move(tail_buf);
        res.total_file_size = res.bytes.size();
        res.is_complete_file = true;
        res.ok = true;
    } else if (http.status == 416) {
        res.total_file_size = res.bytes.size();
        res.is_complete_file = true;
        res.ok = true;
    } else {
        res.auth_failed = (http.status == 401);
        res.not_found = (http.status == 404);
        res.disconnected = (http.status == 0);
    }
    return res;
}

RemoteOpResult WebDavDownloadStream(
    const RemoteProfile& prof,
    const std::wstring& remote_path,
    const std::function<bool(const void* data, size_t len, uint64_t total_hint)>& sink) {
    RemoteOpResult out;
    const auto base = ResolveWebDavEndpoint(prof);
    if (!base.ok) { out.message = L"WebDAV 地址无效"; return out; }
    const std::wstring url = BuildTargetUrl(base, remote_path);
    const auto http = ExecuteWinHttp(prof, L"GET", url, L"", nullptr, 0, nullptr, nullptr, &sink);
    out.ok = http.ok;
    out.status_code = http.status;
    out.auth_failed = (http.status == 401);
    out.not_found = (http.status == 404);
    out.disconnected = (http.status == 0);
    out.message = http.ok ? L"流式读取完成" : http.error;
    return out;
}

RemoteOpResult WebDavUploadStream(
    const RemoteProfile& prof,
    const std::wstring& remote_path,
    uint64_t total_bytes,
    bool known_total,
    bool allow_overwrite,
    const std::function<bool(void* buf, size_t max_len, size_t& out_read)>& source) {
    RemoteOpResult out;
    const auto base = ResolveWebDavEndpoint(prof);
    if (!base.ok) { out.message = L"WebDAV 地址无效"; return out; }
    const std::wstring url = BuildTargetUrl(base, remote_path);
    const std::wstring hdrs = allow_overwrite ? L"" : L"If-None-Match: *\r\n";
    const auto http = ExecuteWinHttp(prof, L"PUT", url, hdrs, nullptr, 0,
                                     nullptr, nullptr, nullptr, &source, total_bytes, known_total);
    out.ok = http.ok;
    out.status_code = http.status;
    out.auth_failed = (http.status == 401);
    out.disconnected = (http.status == 0);
    out.message = http.ok ? L"流式上传完成" : http.error;
    return out;
}

} // namespace detail

ResolvedWebDavEndpoint ResolveWebDavEndpoint(const RemoteProfile& prof) {
    ResolvedWebDavEndpoint out;
    const ParsedUrl p = ParseEndpointUrl(prof.endpoint);
    if (!p.ok) return out;
    out.ok = true;
    out.is_https = p.is_https;
    out.host = p.host;
    out.port = (!p.explicit_port_in_url && prof.port > 0) ? prof.port : static_cast<uint16_t>(p.port);
    out.base_path = p.path;
    while (out.base_path.size() > 1 && out.base_path.back() == L'/') {
        out.base_path.pop_back();
    }
    if (out.base_path.empty()) out.base_path = L"/";
    return out;
}

uint64_t UnixSecondsToFileTime(uint64_t unix_sec) {
    if (unix_sec == 0) return 0;
    return (unix_sec + 11644473600ULL) * 10000000ULL;
}

uint64_t ParseHttpTimeToFileTime(const std::wstring& http_time) {
    std::wstring clean = http_time;
    while (!clean.empty() && (clean.front() == L' ' || clean.front() == L'\t' ||
                              clean.front() == L'\r' || clean.front() == L'\n')) {
        clean.erase(clean.begin());
    }
    while (!clean.empty() && (clean.back() == L' ' || clean.back() == L'\t' ||
                              clean.back() == L'\r' || clean.back() == L'\n')) {
        clean.pop_back();
    }
    if (clean.empty()) return 0;

    SYSTEMTIME st{};
    if (WinHttpTimeToSystemTime(clean.c_str(), &st)) {
        FILETIME ft{};
        if (SystemTimeToFileTime(&st, &ft)) {
            return (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
        }
    }

    // Fallback ISO-8601 UTC parser (e.g. "2026-12-09T12:34:56Z") for WebDAV servers emitting ISO dates
    int y = 0, mo = 0, d = 0, hh = 0, mm = 0, ss = 0;
    if (swscanf_s(clean.c_str(), L"%d-%d-%dT%d:%d:%d", &y, &mo, &d, &hh, &mm, &ss) == 6 ||
        swscanf_s(clean.c_str(), L"%d-%d-%d %d:%d:%d", &y, &mo, &d, &hh, &mm, &ss) == 6) {
        if (y >= 1601 && mo >= 1 && mo <= 12 && d >= 1 && d <= 31) {
            SYSTEMTIME iso{};
            iso.wYear = static_cast<WORD>(y);
            iso.wMonth = static_cast<WORD>(mo);
            iso.wDay = static_cast<WORD>(d);
            iso.wHour = static_cast<WORD>(std::clamp(hh, 0, 23));
            iso.wMinute = static_cast<WORD>(std::clamp(mm, 0, 59));
            iso.wSecond = static_cast<WORD>(std::clamp(ss, 0, 59));
            FILETIME ft{};
            if (SystemTimeToFileTime(&iso, &ft)) {
                return (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
            }
        }
    }
    return 0;
}

RemoteOpResult WebDavList(const RemoteProfile& prof, const std::wstring& remote_dir) {
    RemoteOpResult out;
    const auto base = ResolveWebDavEndpoint(prof);
    if (!base.ok) { out.message = L"WebDAV 地址无效"; return out; }

    const std::wstring url = BuildTargetUrl(base, remote_dir);

    const std::string prop_body =
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
        "<d:propfind xmlns:d=\"DAV:\"><d:prop>"
        "<d:resourcetype/><d:getcontentlength/><d:getlastmodified/>"
        "</d:prop></d:propfind>";

    const auto http = ExecuteWinHttp(
        prof, L"PROPFIND", url,
        L"Depth: 1\r\nContent-Type: application/xml; charset=utf-8\r\n",
        prop_body.data(), static_cast<DWORD>(prop_body.size()));

    out.status_code = http.status;
    out.auth_failed = (http.status == 401);
    if (!http.ok && http.status != 207) {
        out.not_found = (http.status == 404);
        out.disconnected = (http.status == 0);
        out.message = http.error;
        return out;
    }

    const std::string& xml = http.body;
    std::string low = xml;
    for (auto& c : low) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');

    std::string self_path_norm = UrlDecodeUtf8(WideToUtf8(CombineUrlPath(base.base_path, remote_dir)));
    while (self_path_norm.size() > 1 && self_path_norm.back() == '/') self_path_norm.pop_back();

    size_t pos = 0;
    while (pos < low.size()) {
        size_t r_start = low.find("response", pos);
        if (r_start == std::string::npos) break;
        if (r_start == 0 || (low[r_start - 1] != '<' && low[r_start - 1] != ':')) {
            pos = r_start + 8;
            continue;
        }
        size_t r_end = low.find("response>", r_start + 8);
        if (r_end == std::string::npos) break;
        r_end += 9;

        std::string href = XmlUnescape(ExtractTagValue(xml, "href", r_start, r_end));
        if (!href.empty()) {
            if (href.rfind("http://", 0) == 0 || href.rfind("https://", 0) == 0) {
                const size_t s = href.find('/', href.find("://") + 3);
                href = (s != std::string::npos) ? href.substr(s) : "/";
            }
            const bool trailing_slash = (href.size() > 1 && href.back() == '/');
            std::string decoded = UrlDecodeUtf8(href);
            while (decoded.size() > 1 && decoded.back() == '/') decoded.pop_back();

            if (decoded != self_path_norm && !decoded.empty()) {
                const size_t sl = decoded.find_last_of('/');
                const std::string name_utf8 = (sl != std::string::npos) ? decoded.substr(sl + 1) : decoded;
                if (!name_utf8.empty()) {
                    const std::string rtype = ExtractTagValue(xml, "resourcetype", r_start, r_end);
                    const bool is_dir = trailing_slash || (rtype.find("collection") != std::string::npos) ||
                                        (rtype.find("COLLECTION") != std::string::npos);
                    const std::string len_str = ExtractTagValue(xml, "getcontentlength", r_start, r_end);
                    const std::string mod_str = XmlUnescape(ExtractTagValue(xml, "getlastmodified", r_start, r_end));

                    RemoteEntry e;
                    e.name = Utf8ToWide(name_utf8);
                    std::wstring rel = remote_dir;
                    if (rel.empty() || rel.back() != L'/') rel.push_back(L'/');
                    e.remote_path = rel + e.name;
                    e.is_directory = is_dir;
                    if (!len_str.empty()) {
                        try { e.size_bytes = std::stoull(len_str); } catch (...) {}
                    }
                    e.modified_text = Utf8ToWide(mod_str);
                    e.modified_ft = ParseHttpTimeToFileTime(e.modified_text);
                    out.entries.push_back(std::move(e));
                }
            }
        }
        pos = r_end;
    }

    out.ok = true;
    return out;
}

RemoteOpResult WebDavDownload(const RemoteProfile& prof, const std::wstring& remote_path,
                              const std::wstring& local_file, bool allow_overwrite) {
    RemoteOpResult out;
    if (!allow_overwrite && GetFileAttributesW(local_file.c_str()) != INVALID_FILE_ATTRIBUTES) {
        out.message = L"本地已存在同名文件";
        return out;
    }
    const auto base = ResolveWebDavEndpoint(prof);
    if (!base.ok) { out.message = L"WebDAV 地址无效"; return out; }
    const std::wstring url = BuildTargetUrl(base, remote_path);
    const auto http = ExecuteWinHttp(prof, L"GET", url, L"", nullptr, 0, &local_file);
    out.ok = http.ok;
    out.status_code = http.status;
    out.auth_failed = (http.status == 401);
    out.not_found = (http.status == 404);
    out.disconnected = (http.status == 0);
    out.message = http.ok ? L"下载完成" : http.error;
    return out;
}

RemoteOpResult WebDavUpload(const RemoteProfile& prof, const std::wstring& local_file,
                            const std::wstring& remote_path, bool allow_overwrite) {
    RemoteOpResult out;
    const auto base = ResolveWebDavEndpoint(prof);
    if (!base.ok) { out.message = L"WebDAV 地址无效"; return out; }
    const std::wstring url = BuildTargetUrl(base, remote_path);
    const std::wstring hdrs = allow_overwrite ? L"" : L"If-None-Match: *\r\n";
    const auto http = ExecuteWinHttp(prof, L"PUT", url, hdrs, nullptr, 0, nullptr, &local_file);
    out.ok = http.ok;
    out.status_code = http.status;
    out.auth_failed = (http.status == 401);
    out.disconnected = (http.status == 0);
    out.message = http.ok ? L"上传完成" : http.error;
    return out;
}

RemoteOpResult WebDavMakeDir(const RemoteProfile& prof, const std::wstring& remote_dir) {
    RemoteOpResult out;
    const auto base = ResolveWebDavEndpoint(prof);
    if (!base.ok) return out;
    const std::wstring url = BuildTargetUrl(base, remote_dir);
    const auto http = ExecuteWinHttp(prof, L"MKCOL", url, L"", nullptr, 0);
    out.ok = http.ok;
    out.status_code = http.status;
    out.auth_failed = (http.status == 401);
    out.disconnected = (http.status == 0);
    out.message = http.ok ? L"远端目录已创建" : http.error;
    return out;
}

RemoteOpResult WebDavDelete(const RemoteProfile& prof, const std::wstring& remote_path) {
    RemoteOpResult out;
    const auto base = ResolveWebDavEndpoint(prof);
    if (!base.ok) return out;
    const std::wstring url = BuildTargetUrl(base, remote_path);
    const auto http = ExecuteWinHttp(prof, L"DELETE", url, L"", nullptr, 0);
    out.ok = http.ok;
    out.status_code = http.status;
    out.auth_failed = (http.status == 401);
    out.not_found = (http.status == 404);
    out.disconnected = (http.status == 0);
    out.message = http.ok ? L"远端项已删除" : http.error;
    return out;
}

RemoteOpResult WebDavMove(const RemoteProfile& prof, const std::wstring& src_remote_path,
                          const std::wstring& dst_remote_path, bool allow_overwrite) {
    RemoteOpResult out;
    const auto base = ResolveWebDavEndpoint(prof);
    if (!base.ok) { out.message = L"WebDAV 地址无效"; return out; }
    const bool default_port = (base.is_https && base.port == 443) || (!base.is_https && base.port == 80);
    const std::wstring origin = (base.is_https ? L"https://" : L"http://") + base.host +
                                (default_port ? L"" : (L":" + std::to_wstring(base.port)));
    const std::wstring src_url = BuildTargetUrl(base, src_remote_path);
    const std::wstring dst_url = origin + UrlEncodePath(CombineUrlPath(base.base_path, dst_remote_path));
    const std::wstring hdrs = L"Destination: " + dst_url + L"\r\nOverwrite: " +
                              (allow_overwrite ? L"T" : L"F") + L"\r\n";
    const auto http = ExecuteWinHttp(prof, L"MOVE", src_url, hdrs, nullptr, 0);
    out.ok = http.ok;
    out.status_code = http.status;
    out.auth_failed = (http.status == 401);
    out.not_found = (http.status == 404);
    out.disconnected = (http.status == 0);
    out.message = http.ok ? L"远端移动/重命名完成" : http.error;
    return out;
}

RemoteOpResult WebDavCopy(const RemoteProfile& prof, const std::wstring& src_remote_path,
                          const std::wstring& dst_remote_path, bool allow_overwrite) {
    RemoteOpResult out;
    const auto base = ResolveWebDavEndpoint(prof);
    if (!base.ok) { out.message = L"WebDAV 地址无效"; return out; }
    const bool default_port = (base.is_https && base.port == 443) || (!base.is_https && base.port == 80);
    const std::wstring origin = (base.is_https ? L"https://" : L"http://") + base.host +
                                (default_port ? L"" : (L":" + std::to_wstring(base.port)));
    const std::wstring src_url = BuildTargetUrl(base, src_remote_path);
    const std::wstring dst_url = origin + UrlEncodePath(CombineUrlPath(base.base_path, dst_remote_path));
    const std::wstring hdrs = L"Destination: " + dst_url + L"\r\nOverwrite: " +
                              (allow_overwrite ? L"T" : L"F") + L"\r\nDepth: infinity\r\n";
    const auto http = ExecuteWinHttp(prof, L"COPY", src_url, hdrs, nullptr, 0);
    out.ok = http.ok;
    out.status_code = http.status;
    out.auth_failed = (http.status == 401);
    out.not_found = (http.status == 404);
    out.disconnected = (http.status == 0);
    out.message = http.ok ? L"远端复制完成" : http.error;
    return out;
}

namespace {

struct WebDavThumbCapRegistry {
    std::mutex mu;
    std::condition_variable cv;
    std::unordered_map<std::wstring, WebDavThumbCapability> caps;
    std::unordered_set<std::wstring> probing;
};

WebDavThumbCapRegistry& ThumbCapReg() {
    static WebDavThumbCapRegistry r;
    return r;
}

std::wstring MakeWebDavThumbBaseKey(const ResolvedWebDavEndpoint& ep) {
    if (!ep.ok) return {};
    return (ep.is_https ? L"https://" : L"http://") +
           core::ToLowerFast(ep.host) + L":" + std::to_wstring(ep.port) + ep.base_path;
}

std::wstring TrimHeaderWide(std::wstring s) {
    while (!s.empty() && (s.front() == L' ' || s.front() == L'\t' || s.front() == L'\r' || s.front() == L'\n')) {
        s.erase(s.begin());
    }
    while (!s.empty() && (s.back() == L' ' || s.back() == L'\t' || s.back() == L'\r' || s.back() == L'\n')) {
        s.pop_back();
    }
    return s;
}

} // namespace

WebDavThumbCapability GetWebDavThumbCapability(const RemoteProfile& prof) {
    const auto ep = ResolveWebDavEndpoint(prof);
    const std::wstring key = MakeWebDavThumbBaseKey(ep);
    if (key.empty()) return WebDavThumbCapability::Unknown;
    auto& reg = ThumbCapReg();
    std::lock_guard<std::mutex> lk(reg.mu);
    const auto it = reg.caps.find(key);
    return (it == reg.caps.end()) ? WebDavThumbCapability::Unknown : it->second;
}

void ResetWebDavThumbCapabilityCache() {
    auto& reg = ThumbCapReg();
    std::lock_guard<std::mutex> lk(reg.mu);
    reg.caps.clear();
    reg.probing.clear();
    reg.cv.notify_all();
}

WebDavThumbFetchResult WebDavFetchBlinkThumbnail(const RemoteProfile& prof,
                                                 const std::wstring& remote_path,
                                                 int target_px) {
    WebDavThumbFetchResult res;
    if (prof.protocol != RemoteProtocol::WebDav) {
        res.outcome = WebDavThumbFetchOutcome::UnsupportedServer;
        return res;
    }
    const auto ep = ResolveWebDavEndpoint(prof);
    if (!ep.ok) return res;
    if (!ep.is_https && !prof.allow_http) return res;

    const std::wstring base_key = MakeWebDavThumbBaseKey(ep);
    auto& reg = ThumbCapReg();
    bool own_probe_lock = false;
    {
        std::unique_lock<std::mutex> lk(reg.mu);
        for (;;) {
            const auto it = reg.caps.find(base_key);
            const WebDavThumbCapability cur = (it == reg.caps.end()) ? WebDavThumbCapability::Unknown : it->second;
            if (cur == WebDavThumbCapability::Unsupported) {
                res.outcome = WebDavThumbFetchOutcome::UnsupportedServer;
                return res;
            }
            if (cur == WebDavThumbCapability::Supported) {
                break; // Fully parallel fast path once host capability is confirmed!
            }
            // Unknown host: serialize the initial single probe so concurrent workers never send 2 probes
            // to a 3rd-party WebDAV server before the first header arrives!
            if (reg.probing.find(base_key) == reg.probing.end()) {
                reg.probing.insert(base_key);
                own_probe_lock = true;
                break;
            }
            reg.cv.wait(lk);
        }
    }

    struct ProbeReleaseGuard {
        WebDavThumbCapRegistry& r;
        std::wstring key;
        bool active;
        ~ProbeReleaseGuard() {
            if (active) {
                std::lock_guard<std::mutex> lk(r.mu);
                r.probing.erase(key);
                r.cv.notify_all();
            }
        }
    } probe_guard{reg, base_key, own_probe_lock};

    auto set_capability = [&](WebDavThumbCapability cap) {
        std::lock_guard<std::mutex> lk(reg.mu);
        reg.caps[base_key] = cap;
        if (own_probe_lock) {
            reg.probing.erase(base_key);
            own_probe_lock = false;
            probe_guard.active = false;
            reg.cv.notify_all();
        }
    };

    const int clamped_px = std::clamp(target_px, 96, 512);
    const std::wstring query_suffix = L"?blink_thumb=" + std::to_wstring(clamped_px);
    std::wstring cur_url = BuildTargetUrl(ep, remote_path) + query_suffix;
    const ParsedUrl orig = ParseEndpointUrl(cur_url);
    if (!orig.ok) return res;

    constexpr size_t kMaxThumbResponseBytes = 2 * 1024 * 1024; // Hard 2 MiB contract ceiling
    bool retried_stale = false;

    for (int hop = 0; hop < 4; ++hop) {
        ParsedUrl u = ParseEndpointUrl(cur_url);
        if (!u.ok) break;
        if (hop == 0 && prof.port > 0 && !u.explicit_port_in_url) {
            u.port = prof.port;
        }
        if (orig.is_https && !u.is_https) break;

        HINTERNET hConn = detail::AcquirePooledWinHttpConnect(u.host, u.port, u.is_https);
        if (!hConn) break;

        const DWORD req_flags = u.is_https ? WINHTTP_FLAG_SECURE : 0;
        HINTERNET hReq = WinHttpOpenRequest(hConn, L"GET", u.path.c_str(), nullptr,
                                            WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, req_flags);
        if (!hReq) break;

        WinHttpSetTimeouts(hReq, 3000, 4000, 8000, 10000);
        DWORD disable_red = WINHTTP_DISABLE_REDIRECTS;
        WinHttpSetOption(hReq, WINHTTP_OPTION_DISABLE_FEATURE, &disable_red, sizeof(disable_red));

        if (u.is_https && prof.allow_self_signed) {
            DWORD sec = SECURITY_FLAG_IGNORE_UNKNOWN_CA | SECURITY_FLAG_IGNORE_CERT_CN_INVALID |
                        SECURITY_FLAG_IGNORE_CERT_DATE_INVALID;
            WinHttpSetOption(hReq, WINHTTP_OPTION_SECURITY_FLAGS, &sec, sizeof(sec));
        }

        std::wstring hdrs = L"X-Blink-Client-Thumb: 1\r\n";
        const bool same_host = (_wcsicmp(u.host.c_str(), orig.host.c_str()) == 0 && u.port == orig.port);
        if (same_host && !prof.username.empty()) {
            const std::string creds = WideToUtf8(prof.username) + ":" + WideToUtf8(prof.password);
            hdrs += L"Authorization: Basic " + Utf8ToWide(Base64Encode(creds)) + L"\r\n";
        }
        WinHttpAddRequestHeaders(hReq, hdrs.c_str(), static_cast<DWORD>(-1),
                                 WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);

        if (!WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
            !WinHttpReceiveResponse(hReq, nullptr)) {
            const DWORD err = GetLastError();
            WinHttpCloseHandle(hReq);
            if (!retried_stale && (err == ERROR_WINHTTP_CONNECTION_ERROR || err == ERROR_WINHTTP_RESEND_REQUEST)) {
                retried_stale = true;
                --hop;
                continue;
            }
            break;
        }

        DWORD status = 0, st_sz = sizeof(status);
        WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status, &st_sz, WINHTTP_NO_HEADER_INDEX);
        res.http_status = status;

        if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) {
            wchar_t loc[2048]{};
            DWORD loc_sz = sizeof(loc);
            if (WinHttpQueryHeaders(hReq, WINHTTP_QUERY_LOCATION, WINHTTP_HEADER_NAME_BY_INDEX,
                                    loc, &loc_sz, WINHTTP_NO_HEADER_INDEX)) {
                cur_url = loc;
                if (!cur_url.starts_with(L"http://") && !cur_url.starts_with(L"https://")) {
                    const std::wstring scheme = u.is_https ? L"https://" : L"http://";
                    cur_url = scheme + u.host + L":" + std::to_wstring(u.port) +
                              (cur_url.starts_with(L"/") ? cur_url : (L"/" + cur_url));
                }
                if (cur_url.find(L"blink_thumb=") == std::wstring::npos &&
                    cur_url.find(L'?') == std::wstring::npos) {
                    cur_url += query_suffix;
                }
                WinHttpCloseHandle(hReq);
                continue;
            }
        }

        // Inspect X-Blink-Thumb BEFORE reading a single byte of response body!
        wchar_t xthumb_buf[32]{};
        DWORD xthumb_sz = sizeof(xthumb_buf);
        std::wstring xthumb;
        if (WinHttpQueryHeaders(hReq, WINHTTP_QUERY_CUSTOM, L"X-Blink-Thumb",
                                xthumb_buf, &xthumb_sz, WINHTTP_NO_HEADER_INDEX)) {
            xthumb = TrimHeaderWide(xthumb_buf);
        }

        if (xthumb == L"0") {
            // Peer explicitly speaks ?blink_thumb, and this specific file has no server thumbnail.
            // Drain tiny 404 body (<= 256 B) before closing hReq so WinHTTP returns the Keep-Alive socket to pool!
            char drain[256];
            DWORD davail = 0, dgot = 0;
            if (WinHttpQueryDataAvailable(hReq, &davail) && davail > 0 && davail <= sizeof(drain)) {
                WinHttpReadData(hReq, drain, davail, &dgot);
            }
            WinHttpCloseHandle(hReq);
            set_capability(WebDavThumbCapability::Supported);
            res.outcome = WebDavThumbFetchOutcome::NoThumbOnServer;
            return res;
        }

        if (status >= 200 && status < 300) {
            if (xthumb != L"1") {
                // 3rd-party WebDAV server (Nextcloud / Synology / OpenList / Alist / Apache) ignored
                // ?blink_thumb and started returning the raw file! Abort connection IMMEDIATELY with
                // ZERO body bytes read and circuit-break this baseUrl to Unsupported!
                WinHttpCloseHandle(hReq);
                set_capability(WebDavThumbCapability::Unsupported);
                res.outcome = WebDavThumbFetchOutcome::UnsupportedServer;
                return res;
            }

            set_capability(WebDavThumbCapability::Supported);

            wchar_t ct_buf[128]{};
            DWORD ct_sz = sizeof(ct_buf);
            if (WinHttpQueryHeaders(hReq, WINHTTP_QUERY_CONTENT_TYPE, WINHTTP_HEADER_NAME_BY_INDEX,
                                    ct_buf, &ct_sz, WINHTTP_NO_HEADER_INDEX)) {
                res.content_type = WideToUtf8(TrimHeaderWide(ct_buf));
            }

            wchar_t cl_buf[64]{};
            DWORD cl_sz = sizeof(cl_buf);
            if (WinHttpQueryHeaders(hReq, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX,
                                    cl_buf, &cl_sz, WINHTTP_NO_HEADER_INDEX)) {
                const uint64_t declared_len = _wcstoui64(cl_buf, nullptr, 10);
                if (declared_len > kMaxThumbResponseBytes) {
                    WinHttpCloseHandle(hReq);
                    res.outcome = WebDavThumbFetchOutcome::NoThumbOnServer;
                    return res;
                }
                if (declared_len > 0) {
                    res.image_bytes.reserve(static_cast<size_t>(declared_len));
                }
            }

            char buf[32768];
            DWORD avail = 0;
            bool overflow = false;
            while (WinHttpQueryDataAvailable(hReq, &avail) && avail > 0) {
                DWORD got = 0;
                const DWORD want = std::min<DWORD>(avail, sizeof(buf));
                if (!WinHttpReadData(hReq, buf, want, &got) || got == 0) break;
                if (res.image_bytes.size() + got > kMaxThumbResponseBytes) {
                    overflow = true;
                    break;
                }
                res.image_bytes.append(buf, got);
            }
            WinHttpCloseHandle(hReq);

            if (!overflow && !res.image_bytes.empty()) {
                res.outcome = WebDavThumbFetchOutcome::Hit;
            } else {
                res.image_bytes.clear();
                res.outcome = WebDavThumbFetchOutcome::NoThumbOnServer;
            }
            return res;
        }

        // Non-2xx without X-Blink-Thumb: 0 -> if 400 / 405 / 501, circuit-break immediately
        WinHttpCloseHandle(hReq);
        if (status == 400 || status == 405 || status == 501) {
            set_capability(WebDavThumbCapability::Unsupported);
            res.outcome = WebDavThumbFetchOutcome::UnsupportedServer;
            return res;
        }
        break;
    }

    return res;
}

} // namespace blink::remote

#include "Blink/Remote/RemoteClient.h"
#include "Blink/Core/Logger.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <vector>
#include <windows.h>
#include <winhttp.h>

namespace blink::remote {

namespace {

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                                      nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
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

std::string Base64Encode(const std::string& in) {
    static constexpr char kTbl[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((in.size() + 2) / 3) * 4);
    int val = 0, valb = -6;
    for (unsigned char c : in) {
        val = (val << 8) + c;
        valb += 8;
        while (valb >= 0) {
            out.push_back(kTbl[(val >> valb) & 0x3F]);
            valb -= 6;
        }
    }
    if (valb > -6) out.push_back(kTbl[((val << 8) >> (valb + 8)) & 0x3F]);
    while (out.size() % 4) out.push_back('=');
    return out;
}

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

std::wstring UrlEncodePath(const std::wstring& path) {
    const std::string utf8 = WideToUtf8(path);
    std::wstring out;
    out.reserve(utf8.size() * 2);
    static constexpr wchar_t kHex[] = L"0123456789ABCDEF";
    for (unsigned char c : utf8) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '/' || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<wchar_t>(c));
        } else {
            out.push_back(L'%');
            out.push_back(kHex[(c >> 4) & 0xF]);
            out.push_back(kHex[c & 0xF]);
        }
    }
    return out;
}

struct ParsedUrl {
    bool ok = false;
    bool is_https = false;
    std::wstring host;
    INTERNET_PORT port = 80;
    std::wstring path;
};

ParsedUrl ParseEndpointUrl(const std::wstring& raw_url) {
    ParsedUrl u;
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256]{};
    wchar_t path[2048]{};
    uc.lpszHostName = host;
    uc.dwHostNameLength = static_cast<DWORD>(std::size(host));
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = static_cast<DWORD>(std::size(path));
    if (!WinHttpCrackUrl(raw_url.c_str(), 0, 0, &uc)) return u;
    u.ok = (uc.nScheme == INTERNET_SCHEME_HTTP || uc.nScheme == INTERNET_SCHEME_HTTPS);
    u.is_https = (uc.nScheme == INTERNET_SCHEME_HTTPS);
    u.host = host;
    u.port = uc.nPort;
    u.path = path[0] ? std::wstring(path) : L"/";
    return u;
}

std::wstring CombineUrlPath(const std::wstring& base_path, const std::wstring& rel_path) {
    std::wstring p = base_path;
    while (p.size() > 1 && p.back() == L'/') p.pop_back();
    std::wstring r = rel_path;
    for (auto& ch : r) if (ch == L'\\') ch = L'/';
    if (r.empty() || r == L"/") return p.empty() ? L"/" : p;
    if (r.front() != L'/') r.insert(r.begin(), L'/');
    if (p == L"/") return r;
    return p + r;
}

struct HttpResponse {
    bool ok = false;
    DWORD status = 0;
    std::string body;
    std::wstring error;
};

bool IsPrivateLanOrLoopbackHost(const std::wstring& host) {
    if (host.empty()) return false;
    if (_wcsicmp(host.c_str(), L"localhost") == 0) return true;
    if (host.starts_with(L"127.") || host.starts_with(L"10.") || host.starts_with(L"192.168.")) return true;
    if (host.starts_with(L"172.")) {
        const size_t dot2 = host.find(L'.', 4);
        if (dot2 != std::wstring::npos) {
            const int b = _wtoi(host.substr(4, dot2 - 4).c_str());
            if (b >= 16 && b <= 31) return true;
        }
    }
    if (host.ends_with(L".local") || host.ends_with(L".lan")) return true;
    return false;
}

HttpResponse ExecuteWinHttp(const RemoteProfile& prof, const wchar_t* verb,
                            const std::wstring& target_url,
                            const std::wstring& extra_headers,
                            const void* upload_data, DWORD upload_len,
                            const std::wstring* download_file_path = nullptr,
                            const std::wstring* upload_file_path = nullptr) {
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
    }

    auto close_up_file = [&]() {
        if (hUpFile != INVALID_HANDLE_VALUE) {
            CloseHandle(hUpFile);
            hUpFile = INVALID_HANDLE_VALUE;
        }
    };

    if (blink::core::IsFullLogEnabled()) {
        const uint64_t log_up_bytes = upload_file_path ? stream_up_total : static_cast<uint64_t>(upload_len);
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

    // Bypass system proxy (e.g. Clash/VPN) for private LAN & loopback hosts to prevent WinHTTP 12029!
    const DWORD access_type = IsPrivateLanOrLoopbackHost(orig.host)
        ? WINHTTP_ACCESS_TYPE_NO_PROXY
        : WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY;
    HINTERNET hSession = WinHttpOpen(L"BlinkV2/2.9.2", access_type,
                                     WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) {
        close_up_file();
        res.error = L"WinHTTP 初始化失败";
        return res;
    }
    const bool is_transfer = (upload_file_path != nullptr || download_file_path != nullptr);
    WinHttpSetTimeouts(hSession,
                       is_transfer ? 8000 : 4000,
                       is_transfer ? 10000 : 5000,
                       is_transfer ? 120000 : 15000,
                       is_transfer ? 120000 : 20000);

    std::vector<char> stream_buf;
    if (upload_file_path) {
        stream_buf.resize(65536); // 64 KB streaming chunks (supports >4 GB without RAM spike)
    }

    for (int hop = 0; hop < 5; ++hop) {
        ParsedUrl u = ParseEndpointUrl(cur_url);
        if (!u.ok) { res.error = L"重定向地址无效"; break; }
        // If user specified port in the Port box without embedding :port in endpoint URL, honor prof.port!
        if (hop == 0 && prof.port > 0) {
            const size_t scheme_end = cur_url.find(L"://");
            const size_t auth_start = (scheme_end == std::wstring::npos) ? 0 : (scheme_end + 3);
            const size_t slash_pos = cur_url.find(L'/', auth_start);
            const std::wstring authority = (slash_pos == std::wstring::npos)
                ? cur_url.substr(auth_start)
                : cur_url.substr(auth_start, slash_pos - auth_start);
            if (authority.find(L':') == std::wstring::npos) {
                u.port = prof.port;
            }
        }
        if (orig.is_https && !u.is_https) {
            res.error = L"已阻止不安全的 HTTPS -> HTTP 降级重定向";
            break;
        }

        HINTERNET hConn = WinHttpConnect(hSession, u.host.c_str(), u.port, 0);
        if (!hConn) { res.error = L"无法连接到服务器"; break; }

        const DWORD req_flags = u.is_https ? WINHTTP_FLAG_SECURE : 0;
        HINTERNET hReq = WinHttpOpenRequest(hConn, verb, u.path.c_str(), nullptr,
                                            WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, req_flags);
        if (!hReq) {
            WinHttpCloseHandle(hConn);
            res.error = L"创建 HTTP 请求失败";
            break;
        }

        // Handle redirects manually so we allow Alist/reverse-proxy 302s while protecting credentials!
        DWORD disable_red = WINHTTP_DISABLE_REDIRECTS;
        WinHttpSetOption(hReq, WINHTTP_OPTION_DISABLE_FEATURE, &disable_red, sizeof(disable_red));

        if (u.is_https && prof.allow_self_signed) {
            DWORD sec = SECURITY_FLAG_IGNORE_UNKNOWN_CA | SECURITY_FLAG_IGNORE_CERT_CN_INVALID |
                        SECURITY_FLAG_IGNORE_CERT_DATE_INVALID;
            WinHttpSetOption(hReq, WINHTTP_OPTION_SECURITY_FLAGS, &sec, sizeof(sec));
        }

        std::wstring hdrs = extra_headers;
        // Only send Basic credentials to the original host (never leak across redirect hosts!)
        const bool same_host = (_wcsicmp(u.host.c_str(), orig.host.c_str()) == 0 && u.port == orig.port);
        if (same_host && !prof.username.empty()) {
            const std::string creds = WideToUtf8(prof.username) + ":" + WideToUtf8(prof.password);
            hdrs += L"Authorization: Basic " + Utf8ToWide(Base64Encode(creds)) + L"\r\n";
        }
        const bool use_chunked_up = (upload_file_path != nullptr && stream_up_total > 0xFFFFFFFFULL);
        if (use_chunked_up) {
            hdrs += L"Transfer-Encoding: chunked\r\n";
        }
        if (!hdrs.empty()) {
            WinHttpAddRequestHeaders(hReq, hdrs.c_str(), static_cast<DWORD>(-1),
                                     WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
        }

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
            auto write_all_winhttp = [&](const char* ptr, DWORD len) -> bool {
                DWORD off = 0;
                while (off < len) {
                    DWORD written = 0;
                    if (!WinHttpWriteData(hReq, ptr + off, len - off, &written)) return false;
                    off += written;
                }
                return true;
            };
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
        } else {
            sent = WinHttpSendRequest(
                hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                const_cast<void*>(upload_data), upload_len, upload_len, 0);
        }

        if (!sent || !stream_write_ok || !WinHttpReceiveResponse(hReq, nullptr)) {
            const DWORD err = GetLastError();
            WinHttpCloseHandle(hReq);
            WinHttpCloseHandle(hConn);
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
                WinHttpCloseHandle(hConn);
                continue;
            }
        }

        std::ofstream dl_out;
        if (download_file_path && status >= 200 && status < 300) {
            dl_out.open(*download_file_path, std::ios::binary | std::ios::trunc);
            if (!dl_out.is_open()) {
                WinHttpCloseHandle(hReq);
                WinHttpCloseHandle(hConn);
                res.ok = false;
                res.error = L"无法创建本地目标文件";
                break;
            }
        }

        char buf[65536];
        DWORD avail = 0;
        while (WinHttpQueryDataAvailable(hReq, &avail) && avail > 0) {
            DWORD got = 0;
            const DWORD want = std::min<DWORD>(avail, sizeof(buf));
            if (!WinHttpReadData(hReq, buf, want, &got) || got == 0) break;
            if (dl_out.is_open()) dl_out.write(buf, got);
            else if (res.body.size() < 8 * 1024 * 1024) res.body.append(buf, got);
        }

        WinHttpCloseHandle(hReq);
        WinHttpCloseHandle(hConn);
        res.ok = (status >= 200 && status < 300) && (!download_file_path || dl_out.good());
        if (!res.ok && res.error.empty()) {
            if (download_file_path && !dl_out.good()) {
                res.error = L"写入本地文件失败";
            } else if (status == 401) {
                res.error = L"WebDAV 身份认证失败 (HTTP 401)，请检查用户名和密码";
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
    WinHttpCloseHandle(hSession);
    return res;
}

std::string ExtractTagValue(const std::string& xml, const std::string& tag_local, size_t start, size_t end) {
    // Matches <tag>, <D:tag>, <d:tag>, <lp1:tag>, etc. case-insensitively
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

} // namespace

RemoteOpResult WebDavList(const RemoteProfile& prof, const std::wstring& remote_dir) {
    RemoteOpResult out;
    const ParsedUrl base = ParseEndpointUrl(prof.endpoint);
    if (!base.ok) { out.message = L"WebDAV 地址无效"; return out; }

    const std::wstring full_path = UrlEncodePath(CombineUrlPath(base.path, remote_dir));
    const std::wstring scheme = base.is_https ? L"https://" : L"http://";
    const std::wstring url = scheme + base.host + L":" + std::to_wstring(base.port) + full_path;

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

    // Tolerant PROPFIND XML parsing (accepts reverse-proxy absolute hrefs & missing resourcetype)
    const std::string& xml = http.body;
    std::string low = xml;
    for (auto& c : low) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');

    std::string self_path_norm = UrlDecodeUtf8(WideToUtf8(CombineUrlPath(base.path, remote_dir)));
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

        std::string href = ExtractTagValue(xml, "href", r_start, r_end);
        if (!href.empty()) {
            // Strip scheme://host if server/reverse-proxy returned absolute href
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
                    const std::string mod_str = ExtractTagValue(xml, "getlastmodified", r_start, r_end);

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
    const ParsedUrl base = ParseEndpointUrl(prof.endpoint);
    if (!base.ok) { out.message = L"WebDAV 地址无效"; return out; }
    const std::wstring url = (base.is_https ? L"https://" : L"http://") + base.host + L":" +
                             std::to_wstring(base.port) + UrlEncodePath(CombineUrlPath(base.path, remote_path));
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
    const ParsedUrl base = ParseEndpointUrl(prof.endpoint);
    if (!base.ok) { out.message = L"WebDAV 地址无效"; return out; }
    const std::wstring url = (base.is_https ? L"https://" : L"http://") + base.host + L":" +
                             std::to_wstring(base.port) + UrlEncodePath(CombineUrlPath(base.path, remote_path));
    // Never force If-None-Match: * unless caller explicitly forbids overwrite!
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
    const ParsedUrl base = ParseEndpointUrl(prof.endpoint);
    if (!base.ok) return out;
    const std::wstring url = (base.is_https ? L"https://" : L"http://") + base.host + L":" +
                             std::to_wstring(base.port) + UrlEncodePath(CombineUrlPath(base.path, remote_dir));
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
    const ParsedUrl base = ParseEndpointUrl(prof.endpoint);
    if (!base.ok) return out;
    const std::wstring url = (base.is_https ? L"https://" : L"http://") + base.host + L":" +
                             std::to_wstring(base.port) + UrlEncodePath(CombineUrlPath(base.path, remote_path));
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
    const ParsedUrl base = ParseEndpointUrl(prof.endpoint);
    if (!base.ok) { out.message = L"WebDAV 地址无效"; return out; }
    const bool default_port = (base.is_https && base.port == 443) || (!base.is_https && base.port == 80);
    const std::wstring origin = (base.is_https ? L"https://" : L"http://") + base.host +
                                (default_port ? L"" : (L":" + std::to_wstring(base.port)));
    const std::wstring src_url = origin + UrlEncodePath(CombineUrlPath(base.path, src_remote_path));
    const std::wstring dst_url = origin + UrlEncodePath(CombineUrlPath(base.path, dst_remote_path));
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
    const ParsedUrl base = ParseEndpointUrl(prof.endpoint);
    if (!base.ok) { out.message = L"WebDAV 地址无效"; return out; }
    const bool default_port = (base.is_https && base.port == 443) || (!base.is_https && base.port == 80);
    const std::wstring origin = (base.is_https ? L"https://" : L"http://") + base.host +
                                (default_port ? L"" : (L":" + std::to_wstring(base.port)));
    const std::wstring src_url = origin + UrlEncodePath(CombineUrlPath(base.path, src_remote_path));
    const std::wstring dst_url = origin + UrlEncodePath(CombineUrlPath(base.path, dst_remote_path));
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

} // namespace blink::remote

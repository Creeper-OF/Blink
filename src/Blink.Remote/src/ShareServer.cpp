#include "Blink/Remote/ShareServer.h"
#include "RemoteInternal.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace blink::remote {

namespace detail {
void StartOrUpdateLanBeacon(const ShareConfig& cfg);
void StopLanBeacon();
void StartOrUpdateFtpServer(const ShareConfig& cfg);
void StopFtpServer();
bool StartOrUpdateSftpServer(const ShareConfig& cfg, std::wstring* out_err);
void StopSftpServer();
bool IsSftpServerRunning();
}

namespace {

std::mutex g_srv_mu;
std::atomic<bool> g_srv_running{false};
std::thread g_srv_thread;
SOCKET g_listen_sock = INVALID_SOCKET;
ShareConfig g_srv_cfg;
uint16_t g_active_port = 0;

std::string UrlDecodeUtf8(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '%' && i + 2 < in.size()) {
            auto hex = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                if (c >= 'A' && c <= 'F') return c - 'A' + 10;
                return -1;
            };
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

std::string XmlEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 16);
    for (char c : s) {
        if (c == '&') out += "&amp;";
        else if (c == '<') out += "&lt;";
        else if (c == '>') out += "&gt;";
        else if (c == '"') out += "&quot;";
        else out.push_back(c);
    }
    return out;
}

bool SendAll(SOCKET s, const char* data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        const int n = send(s, data + sent, static_cast<int>(std::min<size_t>(len - sent, 65536)), 0);
        if (n <= 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

void SendHttpText(SOCKET s, int code, const char* status, const char* content_type,
                  const std::string& body, const std::string& extra_headers = {}) {
    std::ostringstream oss;
    oss << "HTTP/1.1 " << code << " " << status << "\r\n"
        << "Content-Type: " << content_type << "\r\n"
        << "Content-Length: " << body.size() << "\r\n"
        << "Connection: close\r\n"
        << extra_headers << "\r\n";
    const std::string hdr = oss.str();
    SendAll(s, hdr.data(), hdr.size());
    if (!body.empty()) SendAll(s, body.data(), body.size());
}

void SendUnauthorized(SOCKET s) {
    SendHttpText(s, 401, "Unauthorized", "text/plain; charset=utf-8", "401 Unauthorized",
                 "WWW-Authenticate: Basic realm=\"Blink File Share\", charset=\"UTF-8\"\r\n");
}

bool CheckBasicAuth(const ShareConfig& cfg, const std::string& auth_header) {
    if (!cfg.require_auth) return true;
    const std::string prefix = "Basic ";
    if (auth_header.size() <= prefix.size() ||
        _strnicmp(auth_header.c_str(), prefix.c_str(), prefix.size()) != 0) {
        return false;
    }
    const std::string expected_raw = detail::WideToUtf8(cfg.username) + ":" + detail::WideToUtf8(cfg.password);
    const std::string expected_b64 = detail::Base64Encode(expected_raw);
    std::string got = auth_header.substr(prefix.size());
    while (!got.empty() && (got.back() == ' ' || got.back() == '\r' || got.back() == '\n')) got.pop_back();
    return got == expected_b64;
}

// Safely resolve "/<alias>/<rel...>" to an on-disk path inside the share root (blocks .. traversal!)
bool ResolveShareSubpath(const ShareConfig& cfg, const std::wstring& sub_uri,
                         std::wstring& out_local, ShareItem* out_item) {
    std::wstring p = sub_uri;
    while (!p.empty() && p.front() == L'/') p.erase(p.begin());
    while (!p.empty() && p.back() == L'/') p.pop_back();
    if (p.empty()) return false;

    const size_t slash = p.find(L'/');
    const std::wstring alias = (slash == std::wstring::npos) ? p : p.substr(0, slash);
    const std::wstring rel = (slash == std::wstring::npos) ? L"" : p.substr(slash + 1);

    const ShareItem* found = nullptr;
    for (const auto& s : cfg.shares) {
        if (s.enabled && _wcsicmp(s.alias.c_str(), alias.c_str()) == 0) {
            found = &s;
            break;
        }
    }
    if (!found) return false;

    // Reject path traversal segments
    std::wstring clean_rel;
    size_t pos = 0;
    while (pos < rel.size()) {
        const size_t next = rel.find(L'/', pos);
        const std::wstring seg = (next == std::wstring::npos) ? rel.substr(pos) : rel.substr(pos, next - pos);
        if (seg == L".." || seg == L"." || seg.find(L'\\') != std::wstring::npos) return false;
        if (!seg.empty()) {
            if (!clean_rel.empty()) clean_rel.push_back(L'\\');
            clean_rel += seg;
        }
        if (next == std::wstring::npos) break;
        pos = next + 1;
    }

    std::wstring base = found->local_path;
    if (base.size() > 3 && (base.back() == L'\\' || base.back() == L'/')) base.pop_back();
    if (clean_rel.empty()) {
        out_local = base;
    } else {
        out_local = (base.back() == L'\\') ? (base + clean_rel) : (base + L"\\" + clean_rel);
    }
    if (out_item) *out_item = *found;
    return true;
}

void SendFileWithRange(SOCKET s, const std::wstring& file_path, const std::wstring& download_name,
                       const std::string& range_hdr, bool head_only, bool as_attachment) {
    HANDLE hf = CreateFileW(file_path.c_str(), GENERIC_READ,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (hf == INVALID_HANDLE_VALUE) {
        SendHttpText(s, 404, "Not Found", "text/plain; charset=utf-8", "404 File Not Found");
        return;
    }
    LARGE_INTEGER fsz{};
    GetFileSizeEx(hf, &fsz);
    const uint64_t total = static_cast<uint64_t>(std::max<LONGLONG>(0, fsz.QuadPart));

    uint64_t start = 0;
    uint64_t end = (total > 0) ? (total - 1) : 0;
    bool partial = false;
    if (range_hdr.starts_with("bytes=") && total > 0) {
        const std::string spec = range_hdr.substr(6);
        const size_t dash = spec.find('-');
        if (dash != std::string::npos) {
            const std::string a = spec.substr(0, dash);
            const std::string b = spec.substr(dash + 1);
            if (!a.empty()) start = _strtoui64(a.c_str(), nullptr, 10);
            if (!b.empty()) end = _strtoui64(b.c_str(), nullptr, 10);
            if (start >= total) {
                CloseHandle(hf);
                SendHttpText(s, 416, "Range Not Satisfiable", "text/plain", "",
                             "Content-Range: bytes */" + std::to_string(total) + "\r\n");
                return;
            }
            if (end >= total) end = total - 1;
            if (end >= start) partial = true;
        }
    }
    const uint64_t send_len = (total == 0) ? 0 : (end - start + 1);

    std::ostringstream hdr;
    hdr << "HTTP/1.1 " << (partial ? "206 Partial Content" : "200 OK") << "\r\n"
        << "Content-Type: application/octet-stream\r\n"
        << "Accept-Ranges: bytes\r\n"
        << "Content-Length: " << send_len << "\r\n";
    if (partial) {
        hdr << "Content-Range: bytes " << start << "-" << end << "/" << total << "\r\n";
    }
    if (as_attachment && !download_name.empty()) {
        const std::string enc = detail::WideToUtf8(detail::UrlEncodePath(download_name));
        hdr << "Content-Disposition: attachment; filename*=UTF-8''" << enc << "\r\n";
    }
    hdr << "Connection: close\r\n\r\n";
    const std::string hs = hdr.str();
    if (!SendAll(s, hs.data(), hs.size()) || head_only || send_len == 0) {
        CloseHandle(hf);
        return;
    }

    LARGE_INTEGER off{};
    off.QuadPart = static_cast<LONGLONG>(start);
    SetFilePointerEx(hf, off, nullptr, FILE_BEGIN);
    std::vector<char> buf(65536);
    uint64_t rem = send_len;
    while (rem > 0) {
        DWORD want = static_cast<DWORD>(std::min<uint64_t>(rem, buf.size()));
        DWORD got = 0;
        if (!ReadFile(hf, buf.data(), want, &got, nullptr) || got == 0) break;
        if (!SendAll(s, buf.data(), got)) break;
        rem -= got;
    }
    CloseHandle(hf);
}

std::string FormatHttpSize(uint64_t bytes) {
    char buf[64]{};
    if (bytes >= 1024ULL * 1024 * 1024) std::snprintf(buf, sizeof(buf), "%.2f GB", bytes / (1024.0 * 1024.0 * 1024.0));
    else if (bytes >= 1024ULL * 1024) std::snprintf(buf, sizeof(buf), "%.1f MB", bytes / (1024.0 * 1024.0));
    else if (bytes >= 1024ULL) std::snprintf(buf, sizeof(buf), "%.1f KB", bytes / 1024.0);
    else std::snprintf(buf, sizeof(buf), "%llu B", static_cast<unsigned long long>(bytes));
    return buf;
}

std::string DavResponseEntry(const std::wstring& href_path, const std::wstring& display_name,
                             bool is_dir, uint64_t size_bytes) {
    const std::string href = detail::WideToUtf8(detail::UrlEncodePath(href_path)) + (is_dir && !href_path.ends_with(L"/") ? "/" : "");
    std::ostringstream oss;
    oss << "<D:response><D:href>" << XmlEscape(href) << "</D:href><D:propstat><D:prop>"
        << "<D:displayname>" << XmlEscape(detail::WideToUtf8(display_name)) << "</D:displayname>";
    if (is_dir) {
        oss << "<D:resourcetype><D:collection/></D:resourcetype>";
    } else {
        oss << "<D:resourcetype/><D:getcontentlength>" << size_bytes << "</D:getcontentlength>";
    }
    oss << "</D:prop><D:status>HTTP/1.1 200 OK</D:status></D:propstat></D:response>";
    return oss.str();
}

void HandleWebDavPropfind(SOCKET s, const ShareConfig& cfg, const std::wstring& sub_uri, int depth) {
    std::ostringstream xml;
    xml << "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
        << "<D:multistatus xmlns:D=\"DAV:\">";

    std::wstring clean = sub_uri;
    while (!clean.empty() && clean.front() == L'/') clean.erase(clean.begin());
    while (!clean.empty() && clean.back() == L'/') clean.pop_back();

    if (clean.empty()) {
        xml << DavResponseEntry(L"/dav/", L"dav", true, 0);
        if (depth > 0) {
            for (const auto& sh : cfg.shares) {
                if (!sh.enabled) continue;
                xml << DavResponseEntry(L"/dav/" + sh.alias + L"/", sh.alias, true, 0);
            }
        }
    } else {
        std::wstring local;
        if (!ResolveShareSubpath(cfg, clean, local, nullptr)) {
            SendHttpText(s, 404, "Not Found", "text/plain", "Not Found");
            return;
        }
        const DWORD attr = GetFileAttributesW(local.c_str());
        if (attr == INVALID_FILE_ATTRIBUTES) {
            SendHttpText(s, 404, "Not Found", "text/plain", "Not Found");
            return;
        }
        const bool is_dir = (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
        const size_t sl = clean.find_last_of(L'/');
        const std::wstring leaf = (sl == std::wstring::npos) ? clean : clean.substr(sl + 1);
        uint64_t fsz = 0;
        if (!is_dir) {
            WIN32_FILE_ATTRIBUTE_DATA fad{};
            if (GetFileAttributesExW(local.c_str(), GetFileExInfoStandard, &fad)) {
                fsz = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
            }
        }
        xml << DavResponseEntry(L"/dav/" + clean, leaf, is_dir, fsz);
        if (is_dir && depth > 0) {
            std::wstring pat = local;
            if (!pat.ends_with(L"\\")) pat.push_back(L'\\');
            pat += L"*";
            WIN32_FIND_DATAW fd{};
            HANDLE hfind = FindFirstFileW(pat.c_str(), &fd);
            if (hfind != INVALID_HANDLE_VALUE) {
                do {
                    if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
                    const bool cdir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                    const uint64_t csz = (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
                    xml << DavResponseEntry(L"/dav/" + clean + L"/" + fd.cFileName, fd.cFileName, cdir, csz);
                } while (FindNextFileW(hfind, &fd));
                FindClose(hfind);
            }
        }
    }
    xml << "</D:multistatus>";
    SendHttpText(s, 207, "Multi-Status", "application/xml; charset=utf-8", xml.str(), "DAV: 1, 2\r\n");
}

void HandleBrowserDir(SOCKET s, const ShareConfig& cfg, const std::wstring& sub_uri) {
    std::wstring clean = sub_uri;
    while (!clean.empty() && clean.front() == L'/') clean.erase(clean.begin());
    while (!clean.empty() && clean.back() == L'/') clean.pop_back();

    std::ostringstream html;
    const std::string title = XmlEscape(detail::WideToUtf8(cfg.device_name.empty() ? L"Blink Share" : cfg.device_name));
    html << "<!doctype html><html><head><meta charset='utf-8'><meta name='viewport' content='width=device-width,initial-scale=1'>"
         << "<title>" << title << " - Blink 文件共享</title>"
         << "<style>body{font-family:system-ui,-apple-system,Segoe UI,sans-serif;background:#111318;color:#eef2f7;margin:0;padding:24px}"
         << ".wrap{max-width:920px;margin:0 auto}h1{font-size:20px;margin:0 0 16px}.card{background:#1b1f27;border-radius:12px;padding:8px 16px;border:1px solid #2b3140}"
         << "a{color:#7cc4ff;text-decoration:none}a:hover{text-decoration:underline}.row{display:flex;justify-content:space-between;padding:10px 4px;border-bottom:1px solid #252b38}"
         << ".row:last-child{border-bottom:none}.meta{color:#8c96a8;font-size:13px}</style></head><body><div class='wrap'>"
         << "<h1>" << title << " · Blink 共享中心</h1><div class='card'>";

    if (clean.empty()) {
        int cnt = 0;
        for (const auto& sh : cfg.shares) {
            if (!sh.enabled) continue;
            ++cnt;
            const std::string href = "/browse/" + detail::WideToUtf8(detail::UrlEncodePath(sh.alias)) + "/";
            html << "<div class='row'><a href='" << XmlEscape(href) << "'>📁 "
                 << XmlEscape(detail::WideToUtf8(sh.alias)) << "</a><span class='meta'>"
                 << (sh.read_only ? "只读共享" : "读写共享") << "</span></div>";
        }
        if (cnt == 0) html << "<div class='row'><span class='meta'>暂无已启用的共享文件夹</span></div>";
    } else {
        std::wstring local;
        if (!ResolveShareSubpath(cfg, clean, local, nullptr)) {
            SendHttpText(s, 404, "Not Found", "text/plain; charset=utf-8", "404 Not Found");
            return;
        }
        const DWORD attr = GetFileAttributesW(local.c_str());
        if (attr == INVALID_FILE_ATTRIBUTES) {
            SendHttpText(s, 404, "Not Found", "text/plain; charset=utf-8", "404 Not Found");
            return;
        }
        if ((attr & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            const size_t sl = clean.find_last_of(L'/');
            const std::wstring fname = (sl == std::wstring::npos) ? clean : clean.substr(sl + 1);
            SendFileWithRange(s, local, fname, "", false, true);
            return;
        }
        const size_t sl = clean.find_last_of(L'/');
        const std::string parent_href = (sl == std::wstring::npos)
            ? "/browse/"
            : ("/browse/" + detail::WideToUtf8(detail::UrlEncodePath(clean.substr(0, sl))) + "/");
        html << "<div class='row'><a href='" << XmlEscape(parent_href) << "'>⬅ 返回上一级</a><span class='meta'>目录</span></div>";

        std::wstring pat = local;
        if (!pat.ends_with(L"\\")) pat.push_back(L'\\');
        pat += L"*";
        struct WebItem { std::wstring name; bool is_dir = false; uint64_t size = 0; };
        std::vector<WebItem> web_items;
        WIN32_FIND_DATAW fd{};
        HANDLE hfind = FindFirstFileW(pat.c_str(), &fd);
        if (hfind != INVALID_HANDLE_VALUE) {
            do {
                if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
                const bool cdir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                const uint64_t csz = (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
                web_items.push_back({fd.cFileName, cdir, csz});
            } while (FindNextFileW(hfind, &fd));
            FindClose(hfind);
        }
        std::sort(web_items.begin(), web_items.end(), [](const WebItem& a, const WebItem& b) {
            if (a.is_dir != b.is_dir) return a.is_dir > b.is_dir;
            return _wcsicmp(a.name.c_str(), b.name.c_str()) < 0;
        });
        for (const auto& wi : web_items) {
            const std::string href = "/browse/" + detail::WideToUtf8(detail::UrlEncodePath(clean + L"/" + wi.name)) + (wi.is_dir ? "/" : "");
            html << "<div class='row'><a href='" << XmlEscape(href) << "'>" << (wi.is_dir ? "📁 " : "📄 ")
                 << XmlEscape(detail::WideToUtf8(wi.name)) << "</a><span class='meta'>"
                 << (wi.is_dir ? "文件夹" : FormatHttpSize(wi.size)) << "</span></div>";
        }
    }
    html << "</div></div></body></html>";
    SendHttpText(s, 200, "OK", "text/html; charset=utf-8", html.str());
}

void HandleClientConnection(SOCKET s) {
    DWORD rto = 10000;
    DWORD sto = 20000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&rto), sizeof(rto));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&sto), sizeof(sto));

    std::string req;
    req.reserve(4096);
    char chunk[2048]{};
    size_t hdr_end = std::string::npos;
    while (req.size() < 65536) {
        const int n = recv(s, chunk, sizeof(chunk), 0);
        if (n <= 0) break;
        req.append(chunk, static_cast<size_t>(n));
        hdr_end = req.find("\r\n\r\n");
        if (hdr_end != std::string::npos) break;
    }
    if (hdr_end == std::string::npos) { closesocket(s); return; }

    std::istringstream iss(req.substr(0, hdr_end));
    std::string method, raw_uri, ver;
    iss >> method >> raw_uri >> ver;
    if (method.empty() || raw_uri.empty()) { closesocket(s); return; }

    const size_t qpos = raw_uri.find('?');
    const std::string uri_path_enc = (qpos == std::string::npos) ? raw_uri : raw_uri.substr(0, qpos);
    const std::wstring uri_path = detail::Utf8ToWide(UrlDecodeUtf8(uri_path_enc));

    std::string auth_hdr, range_hdr;
    int depth = 1;
    uint64_t content_len = 0;
    std::string line;
    std::getline(iss, line);
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const size_t col = line.find(':');
        if (col == std::string::npos) continue;
        std::string k = line.substr(0, col);
        std::string v = line.substr(col + 1);
        while (!v.empty() && v.front() == ' ') v.erase(v.begin());
        if (_stricmp(k.c_str(), "Authorization") == 0) auth_hdr = v;
        else if (_stricmp(k.c_str(), "Range") == 0) range_hdr = v;
        else if (_stricmp(k.c_str(), "Depth") == 0) depth = (v == "0") ? 0 : 1;
        else if (_stricmp(k.c_str(), "Content-Length") == 0) content_len = _strtoui64(v.c_str(), nullptr, 10);
    }

    ShareConfig cfg;
    {
        std::lock_guard<std::mutex> lock(g_srv_mu);
        cfg = g_srv_cfg;
    }

    // 1. Single-file temporary direct browser download link: /t/<token>/<filename>
    if (uri_path.starts_with(L"/t/")) {
        const std::wstring rest = uri_path.substr(3);
        const size_t sl = rest.find(L'/');
        const std::wstring tok = (sl == std::wstring::npos) ? rest : rest.substr(0, sl);
        const TempFileLink* match = nullptr;
        for (const auto& tl : cfg.temp_links) {
            if (tl.token == tok) { match = &tl; break; }
        }
        if (!match) {
            SendHttpText(s, 404, "Not Found", "text/plain; charset=utf-8", "临时分享链接不存在或已失效");
        } else {
            SendFileWithRange(s, match->local_path, match->file_name, range_hdr, method == "HEAD", true);
        }
        closesocket(s);
        return;
    }

    // 2. All folder/drive endpoints require independent Blink Basic Auth when require_auth == true
    if (!CheckBasicAuth(cfg, auth_hdr)) {
        SendUnauthorized(s);
        closesocket(s);
        return;
    }

    // 3. WebDAV endpoint (/dav/... OR root PROPFIND/OPTIONS so http://ip:port/ works directly!)
    const bool is_dav_method = (method == "PROPFIND" || method == "OPTIONS" || method == "MKCOL" || method == "PUT" || method == "DELETE");
    if (uri_path == L"/dav" || uri_path.starts_with(L"/dav/") || (cfg.enable_webdav && is_dav_method)) {
        if (!cfg.enable_webdav) {
            SendHttpText(s, 403, "Forbidden", "text/plain; charset=utf-8", "WebDAV 文件共享未启用（当前为仅浏览器下载模式）");
            closesocket(s);
            return;
        }
        const std::wstring sub = (uri_path == L"/dav") ? L"/"
                               : (uri_path.starts_with(L"/dav/") ? uri_path.substr(4) : uri_path);
        if (method == "OPTIONS") {
            SendHttpText(s, 200, "OK", "text/plain", "",
                         "DAV: 1, 2\r\nAllow: OPTIONS, PROPFIND, GET, HEAD, PUT, MKCOL, DELETE\r\nMS-Author-Via: DAV\r\n");
        } else if (method == "PROPFIND") {
            HandleWebDavPropfind(s, cfg, sub, depth);
        } else if (method == "GET" || method == "HEAD") {
            std::wstring local;
            if (!ResolveShareSubpath(cfg, sub, local, nullptr)) {
                SendHttpText(s, 404, "Not Found", "text/plain", "Not Found");
            } else {
                const DWORD attr = GetFileAttributesW(local.c_str());
                if (attr == INVALID_FILE_ATTRIBUTES) {
                    SendHttpText(s, 404, "Not Found", "text/plain", "Not Found");
                } else if (attr & FILE_ATTRIBUTE_DIRECTORY) {
                    HandleBrowserDir(s, cfg, sub);
                } else {
                    SendFileWithRange(s, local, L"", range_hdr, method == "HEAD", false);
                }
            }
        } else if (method == "MKCOL" || method == "DELETE" || method == "PUT") {
            std::wstring local;
            ShareItem item;
            if (!ResolveShareSubpath(cfg, sub, local, &item)) {
                SendHttpText(s, 404, "Not Found", "text/plain", "Not Found");
            } else if (item.read_only) {
                SendHttpText(s, 403, "Forbidden", "text/plain; charset=utf-8", "只读共享禁止写入");
            } else if (method == "MKCOL") {
                const bool ok = CreateDirectoryW(local.c_str(), nullptr) || GetLastError() == ERROR_ALREADY_EXISTS;
                SendHttpText(s, ok ? 201 : 405, ok ? "Created" : "Method Not Allowed", "text/plain", "");
            } else if (method == "DELETE") {
                std::error_code ec;
                const bool ok = std::filesystem::remove_all(local, ec) > 0 && !ec;
                SendHttpText(s, ok ? 204 : 404, ok ? "No Content" : "Not Found", "text/plain", "");
            } else if (method == "PUT") {
                HANDLE hf = CreateFileW(local.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (hf == INVALID_HANDLE_VALUE) {
                    SendHttpText(s, 500, "Internal Server Error", "text/plain", "Cannot create file");
                } else {
                    const size_t body_off = hdr_end + 4;
                    uint64_t written_total = 0;
                    if (body_off < req.size()) {
                        DWORD w = 0;
                        const size_t take = static_cast<size_t>(std::min<uint64_t>(req.size() - body_off, content_len));
                        WriteFile(hf, req.data() + body_off, static_cast<DWORD>(take), &w, nullptr);
                        written_total += w;
                    }
                    std::vector<char> buf(65536);
                    while (written_total < content_len) {
                        const int want = static_cast<int>(std::min<uint64_t>(content_len - written_total, buf.size()));
                        const int n = recv(s, buf.data(), want, 0);
                        if (n <= 0) break;
                        DWORD w = 0;
                        WriteFile(hf, buf.data(), static_cast<DWORD>(n), &w, nullptr);
                        written_total += w;
                    }
                    CloseHandle(hf);
                    SendHttpText(s, 201, "Created", "text/plain", "");
                }
            }
        } else {
            SendHttpText(s, 405, "Method Not Allowed", "text/plain", "");
        }
        closesocket(s);
        return;
    }

    // 4. Browser HTML5 download interface (/ or /browse/...)
    std::wstring browse_sub = L"/";
    if (uri_path.starts_with(L"/browse")) browse_sub = uri_path.substr(7);
    if (method == "GET" || method == "HEAD") {
        HandleBrowserDir(s, cfg, browse_sub);
    } else {
        SendHttpText(s, 405, "Method Not Allowed", "text/plain", "");
    }
    closesocket(s);
}

void AcceptThreadProc() {
    while (g_srv_running.load()) {
        SOCKET ls = INVALID_SOCKET;
        {
            std::lock_guard<std::mutex> lock(g_srv_mu);
            ls = g_listen_sock;
        }
        if (ls == INVALID_SOCKET) break;

        fd_set rfds{};
        FD_ZERO(&rfds);
        FD_SET(ls, &rfds);
        timeval tv{};
        tv.tv_sec = 0;
        tv.tv_usec = 250000;
        if (select(0, &rfds, nullptr, nullptr, &tv) <= 0) continue;

        SOCKET cli = accept(ls, nullptr, nullptr);
        if (cli == INVALID_SOCKET) continue;
        std::thread(HandleClientConnection, cli).detach();
    }
}

} // namespace

bool StartOrUpdateShareServer(const ShareConfig& cfg, std::wstring* out_err) {
    if (!cfg.enabled) {
        StopShareServer();
        return true;
    }
    if (!detail::EnsureNetStackInit()) {
        if (out_err) *out_err = L"Winsock 初始化失败";
        return false;
    }

    // 1. Built-in SFTP & FTP servers (independent of WebDAV toggle)
    std::wstring sftp_err;
    const bool sftp_ok = detail::StartOrUpdateSftpServer(cfg, &sftp_err);
    detail::StartOrUpdateFtpServer(cfg);

    // 2. Built-in HTTP / WebDAV server
    if (!cfg.enable_webdav || !cfg.webdav_http_enabled) {
        g_srv_running.store(false);
        {
            std::lock_guard<std::mutex> lock(g_srv_mu);
            if (g_listen_sock != INVALID_SOCKET) {
                closesocket(g_listen_sock);
                g_listen_sock = INVALID_SOCKET;
            }
            g_active_port = 0;
            g_srv_cfg = cfg;
        }
        if (g_srv_thread.joinable()) g_srv_thread.join();
        detail::StartOrUpdateLanBeacon(cfg);
        if (!sftp_ok && out_err) *out_err = sftp_err;
        return sftp_ok;
    }

    bool need_rebind = false;
    {
        std::lock_guard<std::mutex> lock(g_srv_mu);
        need_rebind = (!g_srv_running.load() || g_active_port != cfg.port);
        if (!need_rebind) {
            g_srv_cfg = cfg;
        }
    }
    if (!need_rebind) {
        detail::StartOrUpdateLanBeacon(cfg);
        if (!sftp_ok && out_err) *out_err = sftp_err;
        return sftp_ok;
    }

    g_srv_running.store(false);
    {
        std::lock_guard<std::mutex> lock(g_srv_mu);
        if (g_listen_sock != INVALID_SOCKET) {
            closesocket(g_listen_sock);
            g_listen_sock = INVALID_SOCKET;
        }
        g_active_port = 0;
    }
    if (g_srv_thread.joinable()) g_srv_thread.join();

    SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (ls == INVALID_SOCKET) {
        if (out_err) *out_err = L"创建监听套接字失败";
        return false;
    }
    BOOL reuse = TRUE;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(cfg.port);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(ls, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0 || listen(ls, SOMAXCONN) != 0) {
        closesocket(ls);
        if (out_err) *out_err = L"端口 " + std::to_wstring(cfg.port) + L" 已被占用或无监听权限，请更换端口";
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(g_srv_mu);
        g_srv_cfg = cfg;
        g_listen_sock = ls;
        g_active_port = cfg.port;
        g_srv_running.store(true);
    }
    g_srv_thread = std::thread(AcceptThreadProc);
    detail::StartOrUpdateLanBeacon(cfg);
    if (!sftp_ok && out_err) *out_err = sftp_err;
    return sftp_ok;
}

void StopShareServer() {
    detail::StopLanBeacon();
    detail::StopSftpServer();
    detail::StopFtpServer();
    g_srv_running.store(false);
    {
        std::lock_guard<std::mutex> lock(g_srv_mu);
        if (g_listen_sock != INVALID_SOCKET) {
            closesocket(g_listen_sock);
            g_listen_sock = INVALID_SOCKET;
        }
        g_active_port = 0;
    }
    if (g_srv_thread.joinable()) g_srv_thread.join();
}

bool IsShareServerRunning() { return g_srv_running.load(); }
uint16_t ActiveShareServerPort() {
    std::lock_guard<std::mutex> lock(g_srv_mu);
    return g_active_port;
}

} // namespace blink::remote

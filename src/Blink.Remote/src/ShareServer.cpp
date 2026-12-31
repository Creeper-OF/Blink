#include "Blink/Remote/ShareServer.h"
#include "RemoteInternal.h"
#include "Blink/Core/FileBrowser.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mutex>
#include <shobjidl.h>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>
#include <wincodec.h>
#include <wrl/client.h>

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

using Microsoft::WRL::ComPtr;

std::string FormatRfc1123FileTime(const FILETIME& ft) {
    SYSTEMTIME st{};
    if (!FileTimeToSystemTime(&ft, &st) || st.wMonth < 1 || st.wMonth > 12 || st.wDayOfWeek > 6) {
        GetSystemTime(&st);
    }
    static constexpr const char* kWeekdays[7] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    static constexpr const char* kMonths[12] = {
        "Jan", "Feb", "Mar", "Apr", "May", "Jun",
        "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
    };
    char buf[64]{};
    std::snprintf(buf, sizeof(buf), "%s, %02u %s %04u %02u:%02u:%02u GMT",
                  kWeekdays[st.wDayOfWeek % 7],
                  static_cast<unsigned>(st.wDay),
                  kMonths[(st.wMonth - 1) % 12],
                  static_cast<unsigned>(st.wYear),
                  static_cast<unsigned>(st.wHour),
                  static_cast<unsigned>(st.wMinute),
                  static_cast<unsigned>(st.wSecond));
    return buf;
}

bool StrContainsCaseInsensitive(const std::string& haystack, const char* needle) {
    if (!needle || !*needle) return true;
    const size_t nlen = std::strlen(needle);
    if (haystack.size() < nlen) return false;
    for (size_t i = 0; i + nlen <= haystack.size(); ++i) {
        if (_strnicmp(haystack.c_str() + i, needle, nlen) == 0) return true;
    }
    return false;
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

const char* ConnectionHeaderBlock(bool keep_alive) noexcept {
    return keep_alive
        ? "Connection: keep-alive\r\nKeep-Alive: timeout=5, max=128\r\n"
        : "Connection: close\r\n";
}

bool SendHttpText(SOCKET s, int code, const char* status, const char* content_type,
                  const std::string& body, const std::string& extra_headers = {},
                  bool keep_alive = false) {
    std::ostringstream oss;
    oss << "HTTP/1.1 " << code << " " << status << "\r\n"
        << "Content-Type: " << content_type << "\r\n"
        << "Content-Length: " << body.size() << "\r\n"
        << ConnectionHeaderBlock(keep_alive)
        << extra_headers << "\r\n";
    std::string pkt = oss.str();
    if (!body.empty() && body.size() <= 65536) {
        pkt.append(body);
        return SendAll(s, pkt.data(), pkt.size());
    }
    if (!SendAll(s, pkt.data(), pkt.size())) return false;
    return body.empty() || SendAll(s, body.data(), body.size());
}

bool SendUnauthorized(SOCKET s, bool keep_alive = false) {
    return SendHttpText(s, 401, "Unauthorized", "text/plain; charset=utf-8", "401 Unauthorized",
                        "WWW-Authenticate: Basic realm=\"Blink File Share\", charset=\"UTF-8\"\r\n",
                        keep_alive);
}

void GracefulCloseHttpSocket(SOCKET s) {
    if (s == INVALID_SOCKET) return;
    shutdown(s, SD_SEND);
    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);
    char discard[4096];
    for (int i = 0; i < 8; ++i) {
        if (recv(s, discard, sizeof(discard), 0) <= 0) break;
    }
    closesocket(s);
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

std::wstring ExtractDavSubpathFromUri(const std::wstring& uri_path) {
    if (uri_path == L"/dav") return L"/";
    if (uri_path.starts_with(L"/dav/")) return uri_path.substr(4);
    return uri_path;
}

std::wstring ParseDestinationDavSubpath(const std::string& raw_dest_hdr) {
    std::string d = raw_dest_hdr;
    while (!d.empty() && (d.front() == ' ' || d.front() == '\t')) d.erase(d.begin());
    while (!d.empty() && (d.back() == ' ' || d.back() == '\t' || d.back() == '\r' || d.back() == '\n')) d.pop_back();
    if (d.empty()) return {};

    // Strip optional scheme://authority
    if (_strnicmp(d.c_str(), "http://", 7) == 0 || _strnicmp(d.c_str(), "https://", 8) == 0) {
        const size_t auth_start = d.find("://") + 3;
        const size_t sl = d.find('/', auth_start);
        d = (sl != std::string::npos) ? d.substr(sl) : "/";
    }
    const size_t q = d.find('?');
    if (q != std::string::npos) d = d.substr(0, q);
    const std::wstring decoded = detail::Utf8ToWide(UrlDecodeUtf8(d));
    return ExtractDavSubpathFromUri(decoded);
}

// Safely resolve "/<alias>/<rel...>" to an on-disk path inside the share root (blocks .. traversal!)
bool ResolveShareSubpath(const ShareConfig& cfg, const std::wstring& sub_uri,
                         std::wstring& out_local, ShareItem* out_item, bool* out_is_share_root = nullptr) {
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
    if (out_is_share_root) *out_is_share_root = clean_rel.empty();
    return true;
}

bool IsLocalSubPathOf(const std::wstring& child_path, const std::wstring& parent_path) {
    std::wstring c = child_path;
    std::wstring p = parent_path;
    for (auto& ch : c) if (ch == L'/') ch = L'\\';
    for (auto& ch : p) if (ch == L'/') ch = L'\\';
    while (c.size() > 3 && c.back() == L'\\') c.pop_back();
    while (p.size() > 3 && p.back() == L'\\') p.pop_back();
    if (_wcsicmp(c.c_str(), p.c_str()) == 0) return true;
    if (!p.empty() && p.back() != L'\\') p.push_back(L'\\');
    return c.size() >= p.size() && _wcsnicmp(c.c_str(), p.c_str(), p.size()) == 0;
}

bool ReceiveChunkedBodyToFile(SOCKET s, std::string leftover, HANDLE hf) {
    auto recv_more = [&]() -> bool {
        char tmp[65536];
        const int n = recv(s, tmp, sizeof(tmp), 0);
        if (n <= 0) return false;
        leftover.append(tmp, static_cast<size_t>(n));
        return true;
    };

    auto read_crlf_line = [&](std::string& out_line) -> bool {
        for (;;) {
            const size_t eol = leftover.find("\r\n");
            if (eol != std::string::npos) {
                out_line = leftover.substr(0, eol);
                leftover.erase(0, eol + 2);
                return true;
            }
            if (leftover.size() > 16384) return false;
            if (!recv_more()) return false;
        }
    };

    std::vector<char> io_buf(65536);
    for (;;) {
        std::string sz_line;
        if (!read_crlf_line(sz_line)) return false;
        const size_t semi = sz_line.find(';');
        if (semi != std::string::npos) sz_line.resize(semi);
        while (!sz_line.empty() && (sz_line.front() == ' ' || sz_line.front() == '\t')) sz_line.erase(sz_line.begin());
        while (!sz_line.empty() && (sz_line.back() == ' ' || sz_line.back() == '\t')) sz_line.pop_back();
        if (sz_line.empty()) return false;

        uint64_t chunk_sz = 0;
        for (char c : sz_line) {
            int v = -1;
            if (c >= '0' && c <= '9') v = c - '0';
            else if (c >= 'a' && c <= 'f') v = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') v = c - 'A' + 10;
            if (v < 0) return false;
            chunk_sz = (chunk_sz << 4) | static_cast<uint64_t>(v);
        }

        if (chunk_sz == 0) {
            // Drain optional chunked trailers terminated by empty CRLF line
            std::string trailer;
            while (read_crlf_line(trailer)) {
                if (trailer.empty()) return true;
            }
            return false;
        }

        uint64_t rem = chunk_sz;
        if (!leftover.empty()) {
            const size_t take = static_cast<size_t>(std::min<uint64_t>(rem, leftover.size()));
            DWORD written = 0;
            if (!WriteFile(hf, leftover.data(), static_cast<DWORD>(take), &written, nullptr) || written != take) {
                return false;
            }
            leftover.erase(0, take);
            rem -= take;
        }
        while (rem > 0) {
            const int want = static_cast<int>(std::min<uint64_t>(rem, io_buf.size()));
            const int n = recv(s, io_buf.data(), want, 0);
            if (n <= 0) return false;
            DWORD written = 0;
            if (!WriteFile(hf, io_buf.data(), static_cast<DWORD>(n), &written, nullptr) ||
                written != static_cast<DWORD>(n)) {
                return false;
            }
            rem -= static_cast<uint64_t>(n);
        }

        // Consume trailing CRLF after chunk payload
        while (leftover.size() < 2) {
            if (!recv_more()) return false;
        }
        if (leftover[0] != '\r' || leftover[1] != '\n') return false;
        leftover.erase(0, 2);
    }
}

bool SendFileWithRange(SOCKET s, const std::wstring& file_path, const std::wstring& download_name,
                       const std::string& range_hdr, bool head_only, bool as_attachment,
                       bool keep_alive = false) {
    DWORD sto = 120000;
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&sto), sizeof(sto));

    HANDLE hf = CreateFileW(file_path.c_str(), GENERIC_READ,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (hf == INVALID_HANDLE_VALUE) {
        return SendHttpText(s, 404, "Not Found", "text/plain; charset=utf-8", "404 File Not Found", {}, keep_alive);
    }
    LARGE_INTEGER fsz{};
    GetFileSizeEx(hf, &fsz);
    const uint64_t total = static_cast<uint64_t>(std::max<LONGLONG>(0, fsz.QuadPart));

    FILETIME mtime_ft{};
    GetFileTime(hf, nullptr, nullptr, &mtime_ft);
    const std::string last_mod = FormatRfc1123FileTime(mtime_ft);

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
                return SendHttpText(s, 416, "Range Not Satisfiable", "text/plain", "",
                                    "Content-Range: bytes */" + std::to_string(total) + "\r\n",
                                    keep_alive);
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
        << "Last-Modified: " << last_mod << "\r\n"
        << "Content-Length: " << send_len << "\r\n";
    if (partial) {
        hdr << "Content-Range: bytes " << start << "-" << end << "/" << total << "\r\n";
    }
    if (as_attachment && !download_name.empty()) {
        const std::string enc = detail::WideToUtf8(detail::UrlEncodePath(download_name));
        hdr << "Content-Disposition: attachment; filename*=UTF-8''" << enc << "\r\n";
    }
    hdr << ConnectionHeaderBlock(keep_alive) << "\r\n";
    const std::string hs = hdr.str();
    if (!SendAll(s, hs.data(), hs.size())) {
        CloseHandle(hf);
        return false;
    }
    if (head_only || send_len == 0) {
        CloseHandle(hf);
        return true;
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
    return rem == 0;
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
                             bool is_dir, uint64_t size_bytes, const FILETIME& mtime_ft) {
    const std::string href = detail::WideToUtf8(detail::UrlEncodePath(href_path)) + (is_dir && !href_path.ends_with(L"/") ? "/" : "");
    const std::string rfc1123 = FormatRfc1123FileTime(mtime_ft);
    std::ostringstream oss;
    oss << "<D:response><D:href>" << XmlEscape(href) << "</D:href><D:propstat><D:prop>"
        << "<D:displayname>" << XmlEscape(detail::WideToUtf8(display_name)) << "</D:displayname>"
        << "<D:getlastmodified>" << XmlEscape(rfc1123) << "</D:getlastmodified>";
    if (is_dir) {
        oss << "<D:resourcetype><D:collection/></D:resourcetype>";
    } else {
        oss << "<D:resourcetype/><D:getcontentlength>" << size_bytes << "</D:getcontentlength>";
    }
    oss << "</D:prop><D:status>HTTP/1.1 200 OK</D:status></D:propstat></D:response>";
    return oss.str();
}

bool HandleWebDavPropfind(SOCKET s, const ShareConfig& cfg, const std::wstring& sub_uri,
                          int depth, const std::wstring& dav_prefix, bool keep_alive) {
    std::ostringstream xml;
    xml << "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
        << "<D:multistatus xmlns:D=\"DAV:\">";

    FILETIME now_ft{};
    GetSystemTimeAsFileTime(&now_ft);

    std::wstring clean = sub_uri;
    while (!clean.empty() && clean.front() == L'/') clean.erase(clean.begin());
    while (!clean.empty() && clean.back() == L'/') clean.pop_back();

    const std::wstring root_href = dav_prefix.empty() ? L"/" : (dav_prefix + L"/");
    const std::wstring root_label = dav_prefix.empty() ? L"/" : L"dav";

    if (clean.empty()) {
        xml << DavResponseEntry(root_href, root_label, true, 0, now_ft);
        if (depth > 0) {
            for (const auto& sh : cfg.shares) {
                if (!sh.enabled) continue;
                WIN32_FILE_ATTRIBUTE_DATA s_fad{};
                const FILETIME sh_ft = GetFileAttributesExW(sh.local_path.c_str(), GetFileExInfoStandard, &s_fad)
                    ? s_fad.ftLastWriteTime : now_ft;
                xml << DavResponseEntry(dav_prefix + L"/" + sh.alias + L"/", sh.alias, true, 0, sh_ft);
            }
        }
    } else {
        std::wstring local;
        if (!ResolveShareSubpath(cfg, clean, local, nullptr)) {
            return SendHttpText(s, 404, "Not Found", "text/plain", "Not Found", {}, keep_alive);
        }
        WIN32_FILE_ATTRIBUTE_DATA fad{};
        if (!GetFileAttributesExW(local.c_str(), GetFileExInfoStandard, &fad)) {
            return SendHttpText(s, 404, "Not Found", "text/plain", "Not Found", {}, keep_alive);
        }
        const bool is_dir = (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        const size_t sl = clean.find_last_of(L'/');
        const std::wstring leaf = (sl == std::wstring::npos) ? clean : clean.substr(sl + 1);
        const uint64_t fsz = is_dir ? 0ULL : ((static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow);
        xml << DavResponseEntry(dav_prefix + L"/" + clean, leaf, is_dir, fsz, fad.ftLastWriteTime);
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
                    xml << DavResponseEntry(dav_prefix + L"/" + clean + L"/" + fd.cFileName, fd.cFileName, cdir, csz, fd.ftLastWriteTime);
                } while (FindNextFileW(hfind, &fd));
                FindClose(hfind);
            }
        }
    }
    xml << "</D:multistatus>";
    return SendHttpText(s, 207, "Multi-Status", "application/xml; charset=utf-8", xml.str(), "DAV: 1, 2\r\n", keep_alive);
}

bool HandleBrowserDir(SOCKET s, const ShareConfig& cfg, const std::wstring& sub_uri, bool keep_alive) {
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
            return SendHttpText(s, 404, "Not Found", "text/plain; charset=utf-8", "404 Not Found", {}, keep_alive);
        }
        const DWORD attr = GetFileAttributesW(local.c_str());
        if (attr == INVALID_FILE_ATTRIBUTES) {
            return SendHttpText(s, 404, "Not Found", "text/plain; charset=utf-8", "404 Not Found", {}, keep_alive);
        }
        if ((attr & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            const size_t sl = clean.find_last_of(L'/');
            const std::wstring fname = (sl == std::wstring::npos) ? clean : clean.substr(sl + 1);
            return SendFileWithRange(s, local, fname, "", false, true, keep_alive);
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
    return SendHttpText(s, 200, "OK", "text/html; charset=utf-8", html.str(), {}, keep_alive);
}

bool HandleWebDavMoveOrCopy(SOCKET s, const ShareConfig& cfg, const std::wstring& src_sub,
                            const std::string& dest_hdr, bool allow_overwrite,
                            bool is_move, int depth, bool keep_alive) {
    std::wstring src_local;
    ShareItem src_item;
    bool src_is_root = false;
    if (!ResolveShareSubpath(cfg, src_sub, src_local, &src_item, &src_is_root)) {
        return SendHttpText(s, 404, "Not Found", "text/plain", "Not Found", {}, keep_alive);
    }
    const DWORD src_attr = GetFileAttributesW(src_local.c_str());
    if (src_attr == INVALID_FILE_ATTRIBUTES) {
        return SendHttpText(s, 404, "Not Found", "text/plain", "Not Found", {}, keep_alive);
    }
    if (is_move && (src_is_root || src_item.read_only)) {
        return SendHttpText(s, 403, "Forbidden", "text/plain; charset=utf-8", "只读共享或共享根目录禁止移动", {}, keep_alive);
    }

    const std::wstring dst_sub = ParseDestinationDavSubpath(dest_hdr);
    std::wstring dst_local;
    ShareItem dst_item;
    bool dst_is_root = false;
    if (dst_sub.empty() || !ResolveShareSubpath(cfg, dst_sub, dst_local, &dst_item, &dst_is_root) || dst_is_root) {
        return SendHttpText(s, 400, "Bad Request", "text/plain; charset=utf-8", "无效的 Destination 目标路径", {}, keep_alive);
    }
    if (dst_item.read_only) {
        return SendHttpText(s, 403, "Forbidden", "text/plain; charset=utf-8", "目标共享为只读，禁止写入", {}, keep_alive);
    }

    const bool src_is_dir = (src_attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
    if (_wcsicmp(src_local.c_str(), dst_local.c_str()) == 0 ||
        (src_is_dir && IsLocalSubPathOf(dst_local, src_local))) {
        return SendHttpText(s, 403, "Forbidden", "text/plain; charset=utf-8", "无法移动或复制到自身或子目录中", {}, keep_alive);
    }

    const std::filesystem::path dst_fs_path(dst_local);
    std::error_code ec;
    if (dst_fs_path.has_parent_path() && !std::filesystem::exists(dst_fs_path.parent_path(), ec)) {
        return SendHttpText(s, 409, "Conflict", "text/plain; charset=utf-8", "目标父目录不存在", {}, keep_alive);
    }

    const DWORD dst_attr = GetFileAttributesW(dst_local.c_str());
    const bool dst_existed = (dst_attr != INVALID_FILE_ATTRIBUTES);
    if (dst_existed && !allow_overwrite) {
        return SendHttpText(s, 412, "Precondition Failed", "text/plain; charset=utf-8",
                            "目标文件或目录已存在 (Overwrite: F)", {}, keep_alive);
    }

    if (dst_existed) {
        std::filesystem::remove_all(dst_fs_path, ec);
        if (ec) {
            return SendHttpText(s, 500, "Internal Server Error", "text/plain; charset=utf-8", "无法覆盖已存在的目标项", {}, keep_alive);
        }
    }

    bool ok = false;
    if (is_move) {
        if (MoveFileExW(src_local.c_str(), dst_local.c_str(),
                        MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED)) {
            ok = true;
        } else if (src_is_dir && GetLastError() == ERROR_NOT_SAME_DEVICE) {
            std::filesystem::copy(std::filesystem::path(src_local), dst_fs_path,
                                  std::filesystem::copy_options::recursive |
                                  std::filesystem::copy_options::overwrite_existing, ec);
            if (!ec) {
                std::filesystem::remove_all(std::filesystem::path(src_local), ec);
                ok = !ec;
            }
        }
    } else {
        if (src_is_dir && depth == 0) {
            ok = (CreateDirectoryW(dst_local.c_str(), nullptr) != FALSE) ||
                 (GetLastError() == ERROR_ALREADY_EXISTS);
        } else {
            const auto opts = src_is_dir
                ? (std::filesystem::copy_options::recursive | std::filesystem::copy_options::overwrite_existing)
                : std::filesystem::copy_options::overwrite_existing;
            std::filesystem::copy(std::filesystem::path(src_local), dst_fs_path, opts, ec);
            ok = !ec;
        }
    }

    if (!ok) {
        return SendHttpText(s, 500, "Internal Server Error", "text/plain; charset=utf-8",
                            is_move ? "移动或重命名失败" : "复制失败", {}, keep_alive);
    }
    return SendHttpText(s, dst_existed ? 204 : 201, dst_existed ? "No Content" : "Created", "text/plain", "", {}, keep_alive);
}

// ---------------------------------------------------------------------------
// Blink Dual-End WebDAV Fast Thumbnail Direct-Out (?blink_thumb=<px>)
// - Server clamp: clamp(px, 64, 512)
// - Mandatory response header: X-Blink-Thumb: 1 (200 OK) or X-Blink-Thumb: 0 (404 Not Found)
// - Process-wide 512-entry / 32 MiB LRU cache keyed by lower_path|size|mtime|clamped_px
// - HTTP/1.1 Keep-Alive persistent connection reuse + WIC native JPEG DCT scaling
// ---------------------------------------------------------------------------
struct ServerThumbLruEntry {
    std::string bytes;
    std::string content_type;
    uint64_t lru_seq = 0;
};

struct ServerThumbLruState {
    std::mutex mu;
    std::unordered_map<std::wstring, ServerThumbLruEntry> map;
    size_t total_bytes = 0;
    uint64_t seq = 0;
};

ServerThumbLruState& ServerThumbLru() {
    static ServerThumbLruState st;
    return st;
}

constexpr size_t kMaxServerThumbLruEntries = 512;
constexpr size_t kMaxServerThumbLruBytes   = 32ULL * 1024ULL * 1024ULL;
constexpr size_t kMaxSingleThumbBytes      = 2ULL * 1024ULL * 1024ULL;

bool TryParseBlinkThumbQueryPx(const std::string& query_raw, int& out_clamped_px) {
    out_clamped_px = 240;
    if (query_raw.empty()) return false;
    std::string q = query_raw;
    const size_t hash = q.find('#');
    if (hash != std::string::npos) q.resize(hash);

    size_t pos = 0;
    while (pos < q.size()) {
        const size_t amp = q.find('&', pos);
        const std::string pair = (amp == std::string::npos) ? q.substr(pos) : q.substr(pos, amp - pos);
        const size_t eq = pair.find('=');
        const std::string key = (eq == std::string::npos) ? pair : pair.substr(0, eq);
        if (key == "blink_thumb") {
            const std::string val = (eq == std::string::npos) ? std::string{} : pair.substr(eq + 1);
            if (!val.empty()) {
                char* endp = nullptr;
                const long long parsed = std::strtoll(val.c_str(), &endp, 10);
                if (endp != val.c_str() && parsed > 0) {
                    out_clamped_px = static_cast<int>(std::clamp<long long>(parsed, 64, 512));
                }
            }
            return true;
        }
        if (amp == std::string::npos) break;
        pos = amp + 1;
    }
    return false;
}

std::wstring ToLongPathForServer(const std::wstring& p) {
    if (p.size() < MAX_PATH || p.starts_with(L"\\\\?\\")) return p;
    if (p.starts_with(L"\\\\")) return L"\\\\?\\UNC\\" + p.substr(2);
    return L"\\\\?\\" + p;
}

ComPtr<IWICImagingFactory> CreateServerWicFactory() {
    ComPtr<IWICImagingFactory> fac;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory2, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&fac)))) {
        CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&fac));
    }
    return fac;
}

WICBitmapTransformOptions QueryServerExifTransform(IWICBitmapFrameDecode* frame) {
    if (!frame) return WICBitmapTransformRotate0;
    ComPtr<IWICMetadataQueryReader> meta;
    if (FAILED(frame->GetMetadataQueryReader(&meta)) || !meta) return WICBitmapTransformRotate0;
    PROPVARIANT pv{};
    PropVariantInit(&pv);
    uint16_t orient = 1;
    if (SUCCEEDED(meta->GetMetadataByName(L"/app1/ifd/{ushort=274}", &pv)) ||
        SUCCEEDED(meta->GetMetadataByName(L"/ifd/{ushort=274}", &pv))) {
        if (pv.vt == VT_UI2) orient = pv.uiVal;
        else if (pv.vt == VT_UI4) orient = static_cast<uint16_t>(pv.ulVal);
        else if (pv.vt == VT_I2) orient = static_cast<uint16_t>(pv.iVal);
    }
    PropVariantClear(&pv);
    switch (orient) {
        case 2: return WICBitmapTransformFlipHorizontal;
        case 3: return WICBitmapTransformRotate180;
        case 4: return WICBitmapTransformFlipVertical;
        case 5: return static_cast<WICBitmapTransformOptions>(WICBitmapTransformRotate270 | WICBitmapTransformFlipVertical);
        case 6: return WICBitmapTransformRotate90;
        case 7: return static_cast<WICBitmapTransformOptions>(WICBitmapTransformRotate90 | WICBitmapTransformFlipVertical);
        case 8: return WICBitmapTransformRotate270;
        default: return WICBitmapTransformRotate0;
    }
}

bool TryServerWicSourceTransformDct(IWICImagingFactory* fac,
                                    IWICBitmapFrameDecode* frame,
                                    UINT sw,
                                    UINT sh,
                                    UINT target_w,
                                    UINT target_h,
                                    ComPtr<IWICBitmap>& out_bmp,
                                    UINT& out_dct_w,
                                    UINT& out_dct_h,
                                    std::vector<uint8_t>& backing_buf) {
    out_bmp.Reset();
    out_dct_w = 0;
    out_dct_h = 0;
    if (!fac || !frame || target_w == 0 || target_h == 0) return false;

    ComPtr<IWICBitmapSourceTransform> xform;
    if (FAILED(frame->QueryInterface(IID_PPV_ARGS(&xform))) || !xform) return false;

    UINT cw = target_w;
    UINT ch = target_h;
    if (FAILED(xform->GetClosestSize(&cw, &ch)) || cw == 0 || ch == 0) return false;
    if (cw >= sw && ch >= sh) return false;

    WICPixelFormatGUID cfmt = GUID_WICPixelFormat32bppBGRA;
    if (FAILED(xform->GetClosestPixelFormat(&cfmt))) return false;

    ComPtr<IWICComponentInfo> cinfo;
    ComPtr<IWICPixelFormatInfo> pfinfo;
    UINT bpp = 0;
    if (FAILED(fac->CreateComponentInfo(cfmt, &cinfo)) || !cinfo ||
        FAILED(cinfo.As(&pfinfo)) || !pfinfo ||
        FAILED(pfinfo->GetBitsPerPixel(&bpp)) || bpp == 0) {
        return false;
    }

    const uint64_t stride64 = ((static_cast<uint64_t>(cw) * bpp + 31ULL) / 32ULL) * 4ULL;
    const uint64_t total64 = stride64 * static_cast<uint64_t>(ch);
    if (stride64 == 0 || total64 == 0 || total64 > 64ULL * 1024ULL * 1024ULL) return false;

    const UINT stride = static_cast<UINT>(stride64);
    backing_buf.resize(static_cast<size_t>(total64));
    if (FAILED(xform->CopyPixels(nullptr, cw, ch, &cfmt, WICBitmapTransformRotate0,
                                 stride, static_cast<UINT>(backing_buf.size()), backing_buf.data()))) {
        backing_buf.clear();
        return false;
    }

    if (FAILED(fac->CreateBitmapFromMemory(cw, ch, cfmt, stride,
                                           static_cast<UINT>(backing_buf.size()),
                                           backing_buf.data(), &out_bmp)) || !out_bmp) {
        backing_buf.clear();
        return false;
    }
    out_dct_w = cw;
    out_dct_h = ch;
    return true;
}

bool DecodeWicToStraightBgra(IWICImagingFactory* fac, IWICBitmapDecoder* dec, int max_px,
                             uint32_t& out_w, uint32_t& out_h, std::vector<uint8_t>& out_bgra) {
    if (!fac || !dec || max_px <= 0) return false;
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(dec->GetFrame(0, &frame)) || !frame) return false;

    UINT sw = 0, sh = 0;
    if (FAILED(frame->GetSize(&sw, &sh)) || sw == 0 || sh == 0) return false;

    const float sc = std::min(1.0f, static_cast<float>(max_px) / static_cast<float>(std::max(sw, sh)));
    UINT dw = std::max<UINT>(1, static_cast<UINT>(std::round(sw * sc)));
    UINT dh = std::max<UINT>(1, static_cast<UINT>(std::round(sh * sc)));

    ComPtr<IWICBitmapSource> src = frame;
    UINT cur_w = sw;
    UINT cur_h = sh;
    std::vector<uint8_t> dct_backing;

    const UINT u_max_px = static_cast<UINT>(max_px);
    if (std::max(sw, sh) > u_max_px * 2) {
        ComPtr<IWICBitmapSource> emb;
        if (SUCCEEDED(frame->GetThumbnail(&emb)) && emb) {
            UINT tw = 0, th = 0;
            if (SUCCEEDED(emb->GetSize(&tw, &th)) && tw > 0 && th > 0 && std::max(tw, th) >= u_max_px) {
                const double src_ar = static_cast<double>(sw) / static_cast<double>(sh);
                const double emb_ar = static_cast<double>(tw) / static_cast<double>(th);
                if (std::abs(src_ar - emb_ar) <= 0.03 * std::max(1.0, src_ar)) {
                    src = emb;
                    cur_w = tw;
                    cur_h = th;
                }
            }
        }
    }

    if (src.Get() == frame.Get() && std::max(sw, sh) >= u_max_px * 2) {
        ComPtr<IWICBitmap> dct_bmp;
        UINT dct_w = 0, dct_h = 0;
        if (TryServerWicSourceTransformDct(fac, frame.Get(), sw, sh, dw, dh, dct_bmp, dct_w, dct_h, dct_backing)) {
            src = dct_bmp;
            cur_w = dct_w;
            cur_h = dct_h;
        }
    }

    if (dw != cur_w || dh != cur_h) {
        ComPtr<IWICBitmapScaler> scaler;
        const WICBitmapInterpolationMode interp = (cur_w <= dw * 3 && cur_h <= dh * 3)
            ? WICBitmapInterpolationModeHighQualityCubic
            : WICBitmapInterpolationModeFant;
        if (SUCCEEDED(fac->CreateBitmapScaler(&scaler)) && scaler &&
            SUCCEEDED(scaler->Initialize(src.Get(), dw, dh, interp))) {
            src = scaler;
        }
    }

    const WICBitmapTransformOptions xform = QueryServerExifTransform(frame.Get());
    if (xform != WICBitmapTransformRotate0) {
        ComPtr<IWICBitmapFlipRotator> rot;
        if (SUCCEEDED(fac->CreateBitmapFlipRotator(&rot)) && rot &&
            SUCCEEDED(rot->Initialize(src.Get(), xform))) {
            UINT rw = 0, rh = 0;
            if (SUCCEEDED(rot->GetSize(&rw, &rh)) && rw > 0 && rh > 0) {
                src = rot;
                dw = rw;
                dh = rh;
            }
        }
    }

    ComPtr<IWICFormatConverter> conv;
    if (FAILED(fac->CreateFormatConverter(&conv)) || !conv) return false;
    if (FAILED(conv->Initialize(src.Get(), GUID_WICPixelFormat32bppBGRA,
                                WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
        return false;
    }

    out_w = dw;
    out_h = dh;
    out_bgra.resize(static_cast<size_t>(dw) * dh * 4);
    if (FAILED(conv->CopyPixels(nullptr, dw * 4, static_cast<UINT>(out_bgra.size()), out_bgra.data()))) {
        out_bgra.clear();
        return false;
    }
    return true;
}

bool EncodeBgraToWicStreamBytes(IWICImagingFactory* fac, uint32_t w, uint32_t h,
                                const std::vector<uint8_t>& bgra, bool use_png, float jpeg_quality,
                                std::string& out_bytes, std::string& out_content_type) {
    out_bytes.clear();
    out_content_type.clear();
    if (!fac || w == 0 || h == 0 || bgra.size() != static_cast<size_t>(w) * h * 4) return false;

    ComPtr<IStream> mem_stream;
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &mem_stream)) || !mem_stream) return false;

    ComPtr<IWICBitmap> src_bmp;
    if (FAILED(fac->CreateBitmapFromMemory(
            w, h, GUID_WICPixelFormat32bppBGRA, w * 4,
            static_cast<UINT>(bgra.size()),
            const_cast<BYTE*>(bgra.data()), &src_bmp)) || !src_bmp) {
        return false;
    }

    ComPtr<IWICBitmapEncoder> enc;
    if (FAILED(fac->CreateEncoder(use_png ? GUID_ContainerFormatPng : GUID_ContainerFormatJpeg,
                                  nullptr, &enc)) || !enc) {
        return false;
    }
    if (FAILED(enc->Initialize(mem_stream.Get(), WICBitmapEncoderNoCache))) return false;

    ComPtr<IWICBitmapFrameEncode> frame;
    ComPtr<IPropertyBag2> bag;
    if (FAILED(enc->CreateNewFrame(&frame, &bag)) || !frame) return false;

    if (!use_png && bag) {
        PROPBAG2 opt{};
        wchar_t opt_name[] = L"ImageQuality";
        opt.pstrName = opt_name;
        VARIANT var{};
        var.vt = VT_R4;
        var.fltVal = jpeg_quality;
        bag->Write(1, &opt, &var);
    }

    if (FAILED(frame->Initialize(bag.Get()))) return false;
    if (FAILED(frame->SetSize(w, h))) return false;
    if (FAILED(frame->WriteSource(src_bmp.Get(), nullptr))) return false;
    if (FAILED(frame->Commit()) || FAILED(enc->Commit())) return false;

    STATSTG st{};
    if (FAILED(mem_stream->Stat(&st, STATFLAG_NONAME)) ||
        st.cbSize.QuadPart == 0 || st.cbSize.QuadPart > kMaxSingleThumbBytes) {
        return false;
    }
    HGLOBAL hg = nullptr;
    if (FAILED(GetHGlobalFromStream(mem_stream.Get(), &hg)) || !hg) return false;
    const void* ptr = GlobalLock(hg);
    if (!ptr) return false;
    out_bytes.assign(static_cast<const char*>(ptr), static_cast<size_t>(st.cbSize.QuadPart));
    GlobalUnlock(hg);
    out_content_type = use_png ? "image/png" : "image/jpeg";
    return true;
}

bool ExtractHbitmapToStraightBgra(HBITMAP hbmp, int max_px,
                                  uint32_t& out_w, uint32_t& out_h, std::vector<uint8_t>& out_bgra) {
    BITMAP bm{};
    if (!GetObjectW(hbmp, sizeof(bm), &bm) || bm.bmWidth <= 0 || bm.bmHeight <= 0) return false;
    const uint32_t sw = static_cast<uint32_t>(bm.bmWidth);
    const uint32_t sh = static_cast<uint32_t>(bm.bmHeight);

    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = static_cast<LONG>(sw);
    bi.bmiHeader.biHeight = -static_cast<LONG>(sh);
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    std::vector<uint8_t> raw(static_cast<size_t>(sw) * sh * 4);
    HDC hdc = GetDC(nullptr);
    const int lines = GetDIBits(hdc, hbmp, 0, sh, raw.data(), &bi, DIB_RGB_COLORS);
    ReleaseDC(nullptr, hdc);
    if (lines == 0) return false;

    bool any_alpha = false;
    for (size_t i = 3; i < raw.size(); i += 4) {
        if (raw[i] != 0) { any_alpha = true; break; }
    }
    if (!any_alpha) {
        for (size_t i = 3; i < raw.size(); i += 4) raw[i] = 255;
    }

    const float sc = std::min(1.0f, static_cast<float>(max_px) / static_cast<float>(std::max(sw, sh)));
    out_w = std::max<uint32_t>(1, static_cast<uint32_t>(std::round(sw * sc)));
    out_h = std::max<uint32_t>(1, static_cast<uint32_t>(std::round(sh * sc)));
    if (out_w == sw && out_h == sh) {
        out_bgra = std::move(raw);
        return true;
    }

    out_bgra.resize(static_cast<size_t>(out_w) * out_h * 4);
    for (uint32_t y = 0; y < out_h; ++y) {
        const uint32_t sy = std::min(sh - 1, (y * sh) / out_h);
        const uint8_t* srow = raw.data() + static_cast<size_t>(sy) * sw * 4;
        uint8_t* drow = out_bgra.data() + static_cast<size_t>(y) * out_w * 4;
        for (uint32_t x = 0; x < out_w; ++x) {
            const uint32_t sx = std::min(sw - 1, (x * sw) / out_w);
            std::memcpy(drow + static_cast<size_t>(x) * 4, srow + static_cast<size_t>(sx) * 4, 4);
        }
    }
    return true;
}

bool TryExtractVideoFrameViaMediaFoundation(const std::wstring& local_path, int max_px,
                                            uint32_t& out_w, uint32_t& out_h, std::vector<uint8_t>& out_bgra) {
    const HRESULT mf_hr = MFStartup(MF_VERSION, MFSTARTUP_LITE);
    struct MfGuard {
        HRESULT hr;
        ~MfGuard() { if (SUCCEEDED(hr)) MFShutdown(); }
    } mf_guard{mf_hr};
    if (FAILED(mf_hr)) return false;

    ComPtr<IMFAttributes> attrs;
    if (FAILED(MFCreateAttributes(&attrs, 2))) return false;
    attrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
    attrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);

    ComPtr<IMFSourceReader> reader;
    if (FAILED(MFCreateSourceReaderFromURL(local_path.c_str(), attrs.Get(), &reader)) || !reader) return false;
    reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE);
    if (FAILED(reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), TRUE))) return false;

    ComPtr<IMFMediaType> out_type;
    if (FAILED(MFCreateMediaType(&out_type))) return false;
    out_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    out_type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
    if (FAILED(reader->SetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), nullptr, out_type.Get()))) {
        return false;
    }

    PROPVARIANT pos{};
    PropVariantInit(&pos);
    pos.vt = VT_I8;
    pos.hVal.QuadPart = 12000000LL;
    reader->SetCurrentPosition(GUID_NULL, pos);
    PropVariantClear(&pos);

    ComPtr<IMFSample> sample;
    for (int attempt = 0; attempt < 6; ++attempt) {
        DWORD flags = 0;
        LONGLONG ts = 0;
        sample.Reset();
        if (FAILED(reader->ReadSample(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0, nullptr, &flags, &ts, &sample))) break;
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
            if (attempt == 0) {
                PROPVARIANT zero{};
                PropVariantInit(&zero);
                zero.vt = VT_I8;
                zero.hVal.QuadPart = 0;
                reader->SetCurrentPosition(GUID_NULL, zero);
                PropVariantClear(&zero);
                continue;
            }
            break;
        }
        if (sample) break;
    }
    if (!sample) return false;

    ComPtr<IMFMediaType> cur_type;
    if (FAILED(reader->GetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), &cur_type)) || !cur_type) return false;
    UINT32 fw = 0, fh = 0;
    if (FAILED(MFGetAttributeSize(cur_type.Get(), MF_MT_FRAME_SIZE, &fw, &fh)) || fw == 0 || fh == 0) return false;
    LONG stride = static_cast<LONG>(fw * 4);
    UINT32 raw_stride = 0;
    if (SUCCEEDED(cur_type->GetUINT32(MF_MT_DEFAULT_STRIDE, &raw_stride)) && raw_stride != 0) {
        stride = static_cast<LONG>(raw_stride);
    }

    ComPtr<IMFMediaBuffer> buf;
    if (FAILED(sample->ConvertToContiguousBuffer(&buf)) || !buf) return false;
    BYTE* data = nullptr;
    DWORD cur_len = 0;
    if (FAILED(buf->Lock(&data, nullptr, &cur_len)) || !data) return false;

    const int abs_stride = (stride < 0) ? -stride : stride;
    const bool ok = (cur_len >= static_cast<size_t>(abs_stride) * fh);
    if (ok) {
        const float sc = std::min(1.0f, static_cast<float>(max_px) / static_cast<float>(std::max(fw, fh)));
        out_w = std::max<uint32_t>(1, static_cast<uint32_t>(std::round(fw * sc)));
        out_h = std::max<uint32_t>(1, static_cast<uint32_t>(std::round(fh * sc)));
        out_bgra.resize(static_cast<size_t>(out_w) * out_h * 4);
        const bool bottom_up = (stride < 0);
        const uint8_t* base = bottom_up ? (data + static_cast<ptrdiff_t>(fh - 1) * stride) : data;
        for (uint32_t y = 0; y < out_h; ++y) {
            const uint32_t sy = std::min<uint32_t>(fh - 1, (y * fh) / out_h);
            const uint8_t* srow = bottom_up
                ? (base - static_cast<ptrdiff_t>(sy) * abs_stride)
                : (base + static_cast<ptrdiff_t>(sy) * abs_stride);
            uint8_t* drow = out_bgra.data() + static_cast<size_t>(y) * out_w * 4;
            for (uint32_t x = 0; x < out_w; ++x) {
                const uint32_t sx = std::min<uint32_t>(fw - 1, (x * fw) / out_w);
                const uint8_t* sp = srow + static_cast<size_t>(sx) * 4;
                uint8_t* dp = drow + static_cast<size_t>(x) * 4;
                dp[0] = sp[0];
                dp[1] = sp[1];
                dp[2] = sp[2];
                dp[3] = 255;
            }
        }
    }
    buf->Unlock();
    return ok;
}

bool GenerateServerThumbnailBytes(const std::wstring& local_path, bool is_cloud_offline, int clamped_px,
                                  std::string& out_bytes, std::string& out_content_type) {
    out_bytes.clear();
    out_content_type.clear();

    const HRESULT co_hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    struct CoGuard {
        HRESULT hr;
        ~CoGuard() { if (SUCCEEDED(hr)) CoUninitialize(); }
    } co_guard{co_hr};

    auto fac = CreateServerWicFactory();
    if (!fac) return false;

    std::wstring ext_low;
    const size_t dot = local_path.find_last_of(L'.');
    if (dot != std::wstring::npos && dot + 1 < local_path.size()) {
        ext_low = core::ToLowerFast(local_path.substr(dot + 1));
    }
    const auto cat = core::ClassifyExtension(ext_low, false);

    uint32_t w = 0, h = 0;
    std::vector<uint8_t> bgra;
    bool decoded = false;

    // 1. Embedded MP3 ID3v2 APIC / FLAC METADATA_BLOCK_PICTURE cover art (front 192 KB fast-path)
    if (!is_cloud_offline && (ext_low == L"mp3" || ext_low == L"flac")) {
        std::vector<uint8_t> raw_cover;
        if (core::ReadAudioEmbeddedCoverFromFile(local_path, raw_cover) && !raw_cover.empty()) {
            ComPtr<IWICStream> mem;
            ComPtr<IWICBitmapDecoder> dec;
            if (SUCCEEDED(fac->CreateStream(&mem)) && mem &&
                SUCCEEDED(mem->InitializeFromMemory(raw_cover.data(), static_cast<DWORD>(raw_cover.size()))) &&
                SUCCEEDED(fac->CreateDecoderFromStream(mem.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &dec)) && dec) {
                decoded = DecodeWicToStraightBgra(fac.Get(), dec.Get(), clamped_px, w, h, bgra);
            }
        }
    }

    // 2. Direct WIC decoding with EXIF orientation & native JPEG DCT block downscaling for local hydrated images
    if (!decoded && !is_cloud_offline && cat == core::FileCategory::Image) {
        const std::wstring open_p = ToLongPathForServer(local_path);
        HANDLE hf = CreateFileW(open_p.c_str(), GENERIC_READ,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (hf != INVALID_HANDLE_VALUE) {
            ComPtr<IWICBitmapDecoder> dec;
            if (SUCCEEDED(fac->CreateDecoderFromFileHandle(
                    reinterpret_cast<ULONG_PTR>(hf), nullptr, WICDecodeMetadataCacheOnDemand, &dec)) && dec) {
                decoded = DecodeWicToStraightBgra(fac.Get(), dec.Get(), clamped_px, w, h, bgra);
            }
            CloseHandle(hf);
        }
    }

    // 3. Windows Shell IShellItemImageFactory (SIIGBF_THUMBNAILONLY — never returns generic file icons!)
    if (!decoded && (cat == core::FileCategory::Image || cat == core::FileCategory::Video ||
                     cat == core::FileCategory::Audio || cat == core::FileCategory::Document)) {
        ComPtr<IShellItem> item;
        if (SUCCEEDED(SHCreateItemFromParsingName(local_path.c_str(), nullptr, IID_PPV_ARGS(&item))) && item) {
            ComPtr<IShellItemImageFactory> sh_fac;
            if (SUCCEEDED(item.As(&sh_fac)) && sh_fac) {
                const SIIGBF flags = is_cloud_offline
                    ? static_cast<SIIGBF>(SIIGBF_THUMBNAILONLY | SIIGBF_INCACHEONLY | SIIGBF_BIGGERSIZEOK)
                    : static_cast<SIIGBF>(SIIGBF_THUMBNAILONLY | SIIGBF_BIGGERSIZEOK);
                HBITMAP hbmp = nullptr;
                if (SUCCEEDED(sh_fac->GetImage(SIZE{clamped_px, clamped_px}, flags, &hbmp)) && hbmp) {
                    decoded = ExtractHbitmapToStraightBgra(hbmp, clamped_px, w, h, bgra);
                    DeleteObject(hbmp);
                }
            }
        }
    }

    // 4. Media Foundation video keyframe fallback for local videos (works even on headless Windows Server)
    if (!decoded && !is_cloud_offline && cat == core::FileCategory::Video) {
        decoded = TryExtractVideoFrameViaMediaFoundation(ToLongPathForServer(local_path), clamped_px, w, h, bgra);
    }

    if (!decoded || w == 0 || h == 0 || bgra.empty()) return false;

    bool has_transparency = false;
    for (size_t i = 3; i < bgra.size(); i += 4) {
        if (bgra[i] < 250) { has_transparency = true; break; }
    }

    if (has_transparency && EncodeBgraToWicStreamBytes(fac.Get(), w, h, bgra, true, 0.82f, out_bytes, out_content_type)) {
        return true;
    }
    if (EncodeBgraToWicStreamBytes(fac.Get(), w, h, bgra, false, 0.82f, out_bytes, out_content_type)) {
        return true;
    }
    return EncodeBgraToWicStreamBytes(fac.Get(), w, h, bgra, false, 0.65f, out_bytes, out_content_type);
}

bool SendBlinkThumbNotFound(SOCKET s, bool head_only, bool keep_alive) {
    const std::string body = head_only ? std::string{} : std::string("No thumbnail");
    std::ostringstream oss;
    oss << "HTTP/1.1 404 Not Found\r\n"
        << "X-Blink-Thumb: 0\r\n"
        << "Content-Type: text/plain; charset=utf-8\r\n"
        << "Content-Length: " << (head_only ? 0 : body.size()) << "\r\n"
        << ConnectionHeaderBlock(keep_alive) << "\r\n";
    std::string pkt = oss.str();
    if (!body.empty()) pkt.append(body);
    return SendAll(s, pkt.data(), pkt.size());
}

bool HandleWebDavBlinkThumb(SOCKET s, const ShareConfig& cfg, const std::wstring& sub,
                            int clamped_px, bool head_only, bool keep_alive) {
    std::wstring local;
    if (!ResolveShareSubpath(cfg, sub, local, nullptr)) {
        return SendBlinkThumbNotFound(s, head_only, keep_alive);
    }

    const std::wstring open_p = ToLongPathForServer(local);
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(open_p.c_str(), GetFileExInfoStandard, &fad) ||
        (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        return SendBlinkThumbNotFound(s, head_only, keep_alive);
    }

    const uint64_t fsize = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
    const uint64_t mtime_ft = (static_cast<uint64_t>(fad.ftLastWriteTime.dwHighDateTime) << 32) |
                              fad.ftLastWriteTime.dwLowDateTime;
    const bool is_cloud_offline = (fad.dwFileAttributes &
        (FILE_ATTRIBUTE_OFFLINE | FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS | FILE_ATTRIBUTE_RECALL_ON_OPEN)) != 0;

    const std::wstring lru_key = core::ToLowerFast(local) + L"|" + std::to_wstring(fsize) + L"|" +
                                 std::to_wstring(mtime_ft) + L"|" + std::to_wstring(clamped_px);

    std::string thumb_bytes;
    std::string content_type;
    bool hit_lru = false;
    {
        auto& lru = ServerThumbLru();
        std::lock_guard<std::mutex> lk(lru.mu);
        auto it = lru.map.find(lru_key);
        if (it != lru.map.end()) {
            it->second.lru_seq = ++lru.seq;
            thumb_bytes = it->second.bytes;
            content_type = it->second.content_type;
            hit_lru = true;
        }
    }

    if (!hit_lru) {
        if (!GenerateServerThumbnailBytes(local, is_cloud_offline, clamped_px, thumb_bytes, content_type) ||
            thumb_bytes.empty() || thumb_bytes.size() > kMaxSingleThumbBytes) {
            return SendBlinkThumbNotFound(s, head_only, keep_alive);
        }
        auto& lru = ServerThumbLru();
        std::lock_guard<std::mutex> lk(lru.mu);
        auto existing = lru.map.find(lru_key);
        if (existing != lru.map.end()) {
            lru.total_bytes -= existing->second.bytes.size();
            lru.map.erase(existing);
        }
        while (!lru.map.empty() &&
               (lru.map.size() >= kMaxServerThumbLruEntries ||
                lru.total_bytes + thumb_bytes.size() > kMaxServerThumbLruBytes)) {
            auto oldest = lru.map.begin();
            for (auto it = lru.map.begin(); it != lru.map.end(); ++it) {
                if (it->second.lru_seq < oldest->second.lru_seq) oldest = it;
            }
            lru.total_bytes -= oldest->second.bytes.size();
            lru.map.erase(oldest);
        }
        lru.total_bytes += thumb_bytes.size();
        lru.map.emplace(lru_key, ServerThumbLruEntry{thumb_bytes, content_type, ++lru.seq});
    }

    const std::string last_mod = FormatRfc1123FileTime(fad.ftLastWriteTime);
    std::ostringstream hdr;
    hdr << "HTTP/1.1 200 OK\r\n"
        << "X-Blink-Thumb: 1\r\n"
        << "Content-Type: " << content_type << "\r\n"
        << "Content-Length: " << thumb_bytes.size() << "\r\n"
        << "Cache-Control: public, max-age=86400\r\n"
        << "Last-Modified: " << last_mod << "\r\n"
        << ConnectionHeaderBlock(keep_alive) << "\r\n";
    std::string pkt = hdr.str();
    if (!head_only && thumb_bytes.size() <= 131072) {
        // Coalesce HTTP header + thumbnail payload into a single send() to eliminate Nagle + Delayed-ACK latency!
        pkt.append(thumb_bytes);
        return SendAll(s, pkt.data(), pkt.size());
    }
    if (!SendAll(s, pkt.data(), pkt.size())) return false;
    return head_only || SendAll(s, thumb_bytes.data(), thumb_bytes.size());
}

bool WaitReadableWithStopCheck(SOCKET s, int total_timeout_ms) {
    int waited = 0;
    while (waited < total_timeout_ms) {
        if (!g_srv_running.load()) return false;
        const int slice_ms = std::min(200, total_timeout_ms - waited);
        fd_set rfds{};
        FD_ZERO(&rfds);
        FD_SET(s, &rfds);
        timeval tv{};
        tv.tv_sec = slice_ms / 1000;
        tv.tv_usec = (slice_ms % 1000) * 1000;
        const int rc = select(0, &rfds, nullptr, nullptr, &tv);
        if (rc > 0) return true;
        if (rc < 0) return false;
        waited += slice_ms;
    }
    return false;
}

void HandleClientConnection(SOCKET s) {
    DWORD rto = 15000;
    DWORD sto = 30000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&rto), sizeof(rto));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&sto), sizeof(sto));
    BOOL nodelay = TRUE;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));

    std::string recv_buf;
    recv_buf.reserve(4096);
    char chunk[4096]{};

    constexpr int kMaxKeepAliveReqs = 128;
    for (int req_idx = 0; req_idx < kMaxKeepAliveReqs && g_srv_running.load(); ++req_idx) {
        size_t hdr_end = recv_buf.find("\r\n\r\n");
        if (hdr_end == std::string::npos && req_idx > 0) {
            // Idle Keep-Alive wait (5s max, polled in 200ms slices so StopShareServer exits immediately)
            if (!WaitReadableWithStopCheck(s, 5000)) break;
        }
        while (hdr_end == std::string::npos && recv_buf.size() < 65536) {
            const int n = recv(s, chunk, sizeof(chunk), 0);
            if (n <= 0) break;
            recv_buf.append(chunk, static_cast<size_t>(n));
            hdr_end = recv_buf.find("\r\n\r\n");
        }
        if (hdr_end == std::string::npos) break;

        std::istringstream iss(recv_buf.substr(0, hdr_end));
        std::string method, raw_uri, ver;
        iss >> method >> raw_uri >> ver;
        if (method.empty() || raw_uri.empty()) break;

        const size_t qpos = raw_uri.find('?');
        const std::string uri_path_enc = (qpos == std::string::npos) ? raw_uri : raw_uri.substr(0, qpos);
        const std::string query_raw = (qpos == std::string::npos) ? std::string{} : raw_uri.substr(qpos + 1);
        const std::wstring uri_path = detail::Utf8ToWide(UrlDecodeUtf8(uri_path_enc));
        int blink_thumb_px = 240;
        const bool has_blink_thumb = TryParseBlinkThumbQueryPx(query_raw, blink_thumb_px);

        std::string auth_hdr, range_hdr, dest_hdr, overwrite_hdr, transfer_enc_hdr, if_none_match_hdr, expect_hdr, conn_hdr;
        int depth = 1;
        uint64_t content_len = 0;
        bool has_content_len = false;
        std::string line;
        std::getline(iss, line);
        while (std::getline(iss, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            const size_t col = line.find(':');
            if (col == std::string::npos) continue;
            std::string k = line.substr(0, col);
            std::string v = line.substr(col + 1);
            while (!v.empty() && (v.front() == ' ' || v.front() == '\t')) v.erase(v.begin());
            while (!v.empty() && (v.back() == ' ' || v.back() == '\t')) v.pop_back();
            if (_stricmp(k.c_str(), "Authorization") == 0) auth_hdr = v;
            else if (_stricmp(k.c_str(), "Range") == 0) range_hdr = v;
            else if (_stricmp(k.c_str(), "Depth") == 0) depth = (v == "0") ? 0 : 1;
            else if (_stricmp(k.c_str(), "Content-Length") == 0) {
                content_len = _strtoui64(v.c_str(), nullptr, 10);
                has_content_len = true;
            }
            else if (_stricmp(k.c_str(), "Transfer-Encoding") == 0) transfer_enc_hdr = v;
            else if (_stricmp(k.c_str(), "Destination") == 0) dest_hdr = v;
            else if (_stricmp(k.c_str(), "Overwrite") == 0) overwrite_hdr = v;
            else if (_stricmp(k.c_str(), "If-None-Match") == 0) if_none_match_hdr = v;
            else if (_stricmp(k.c_str(), "Expect") == 0) expect_hdr = v;
            else if (_stricmp(k.c_str(), "Connection") == 0) conn_hdr = v;
        }

        const bool is_http11 = (ver == "HTTP/1.1");
        bool keep_alive =
            (req_idx + 1 < kMaxKeepAliveReqs) &&
            g_srv_running.load() &&
            ((is_http11 && !StrContainsCaseInsensitive(conn_hdr, "close")) ||
             (!is_http11 && StrContainsCaseInsensitive(conn_hdr, "keep-alive")));

        if (method == "PUT" || uri_path.starts_with(L"/t/") ||
            StrContainsCaseInsensitive(transfer_enc_hdr, "chunked") ||
            (has_content_len && content_len > 1048576)) {
            keep_alive = false;
        }

        // Drain small non-PUT request bodies (e.g., PROPFIND/PROPPATCH/LOCK XML) cleanly while preserving
        // any pipelined bytes belonging to the next Keep-Alive request!
        const size_t hdr_body_off = hdr_end + 4;
        std::string req;
        if (method == "PUT") {
            req = std::move(recv_buf);
            recv_buf.clear();
        } else {
            const size_t body_need = (has_content_len && content_len <= 1048576) ? static_cast<size_t>(content_len) : 0;
            bool body_drained = true;
            while ((recv_buf.size() - hdr_body_off) < body_need) {
                const size_t rem_body = body_need - (recv_buf.size() - hdr_body_off);
                const int n = recv(s, chunk, static_cast<int>(std::min(rem_body, sizeof(chunk))), 0);
                if (n <= 0) { body_drained = false; break; }
                recv_buf.append(chunk, static_cast<size_t>(n));
            }
            if (!body_drained) break;
            recv_buf.erase(0, hdr_body_off + body_need);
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
                SendHttpText(s, 404, "Not Found", "text/plain; charset=utf-8", "临时分享链接不存在或已失效", {}, false);
            } else {
                SendFileWithRange(s, match->local_path, match->file_name, range_hdr, method == "HEAD", true, false);
            }
            break;
        }

        // 2. All folder/drive endpoints require independent Blink Basic Auth when require_auth == true
        if (!CheckBasicAuth(cfg, auth_hdr)) {
            if (!SendUnauthorized(s, keep_alive) || !keep_alive) break;
            continue;
        }

        bool send_ok = false;

        // 3. WebDAV endpoint (/dav/... OR root WebDAV mount http://ip:port/ with full RFC 4918 Class 2 verbs!)
        const bool explicit_dav_uri = (uri_path == L"/dav" || uri_path.starts_with(L"/dav/"));
        const bool is_dav_method = (method == "PROPFIND" || method == "PROPPATCH" || method == "OPTIONS" ||
                                    method == "MKCOL" || method == "PUT" || method == "DELETE" ||
                                    method == "MOVE" || method == "COPY" || method == "LOCK" || method == "UNLOCK");
        const bool is_root_dav_get = cfg.enable_webdav &&
                                     (method == "GET" || method == "HEAD") &&
                                     !explicit_dav_uri &&
                                     (has_blink_thumb || (uri_path != L"/" && !uri_path.starts_with(L"/browse")));
        if (explicit_dav_uri || (cfg.enable_webdav && is_dav_method) || is_root_dav_get) {
            if (!cfg.enable_webdav) {
                SendHttpText(s, 403, "Forbidden", "text/plain; charset=utf-8", "WebDAV 文件共享未启用（当前为仅浏览器下载模式）", {}, false);
                break;
            }
            const std::wstring dav_prefix = explicit_dav_uri ? L"/dav" : L"";
            const std::wstring sub = ExtractDavSubpathFromUri(uri_path);
            if (method == "OPTIONS") {
                send_ok = SendHttpText(s, 200, "OK", "text/plain", "",
                    "DAV: 1, 2\r\nAllow: OPTIONS, PROPFIND, PROPPATCH, GET, HEAD, PUT, MKCOL, DELETE, MOVE, COPY, LOCK, UNLOCK\r\nMS-Author-Via: DAV\r\n",
                    keep_alive);
            } else if (method == "PROPFIND") {
                send_ok = HandleWebDavPropfind(s, cfg, sub, depth, dav_prefix, keep_alive);
            } else if (method == "PROPPATCH") {
                const std::string href_u8 = detail::WideToUtf8(detail::UrlEncodePath(uri_path.empty() ? L"/" : uri_path));
                const std::string body_xml =
                    "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
                    "<D:multistatus xmlns:D=\"DAV:\"><D:response><D:href>" + XmlEscape(href_u8) +
                    "</D:href><D:propstat><D:prop/><D:status>HTTP/1.1 200 OK</D:status></D:propstat></D:response></D:multistatus>";
                send_ok = SendHttpText(s, 207, "Multi-Status", "application/xml; charset=utf-8", body_xml, "DAV: 1, 2\r\n", keep_alive);
            } else if (method == "LOCK") {
                const std::string tok = "opaquelocktoken:blink-" + detail::WideToUtf8(GenerateShareToken().substr(0, 16));
                const std::string href_u8 = detail::WideToUtf8(detail::UrlEncodePath(uri_path.empty() ? L"/" : uri_path));
                const std::string lock_xml =
                    "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
                    "<D:prop xmlns:D=\"DAV:\"><D:lockdiscovery><D:activelock>"
                    "<D:locktype><D:write/></D:locktype><D:lockscope><D:exclusive/></D:lockscope>"
                    "<D:depth>infinity</D:depth><D:timeout>Second-3600</D:timeout>"
                    "<D:locktoken><D:href>" + tok + "</D:href></D:locktoken>"
                    "<D:lockroot><D:href>" + XmlEscape(href_u8) + "</D:href></D:lockroot>"
                    "</D:activelock></D:lockdiscovery></D:prop>";
                send_ok = SendHttpText(s, 200, "OK", "application/xml; charset=utf-8", lock_xml,
                                       "DAV: 1, 2\r\nLock-Token: <" + tok + ">\r\n", keep_alive);
            } else if (method == "UNLOCK") {
                send_ok = SendHttpText(s, 204, "No Content", "text/plain", "", "DAV: 1, 2\r\n", keep_alive);
            } else if (method == "GET" || method == "HEAD") {
                if (has_blink_thumb) {
                    send_ok = HandleWebDavBlinkThumb(s, cfg, sub, blink_thumb_px, method == "HEAD", keep_alive);
                } else {
                    std::wstring local;
                    if (!ResolveShareSubpath(cfg, sub, local, nullptr)) {
                        send_ok = SendHttpText(s, 404, "Not Found", "text/plain", "Not Found", {}, keep_alive);
                    } else {
                        const DWORD attr = GetFileAttributesW(local.c_str());
                        if (attr == INVALID_FILE_ATTRIBUTES) {
                            send_ok = SendHttpText(s, 404, "Not Found", "text/plain", "Not Found", {}, keep_alive);
                        } else if (attr & FILE_ATTRIBUTE_DIRECTORY) {
                            send_ok = HandleBrowserDir(s, cfg, sub, keep_alive);
                        } else {
                            send_ok = SendFileWithRange(s, local, L"", range_hdr, method == "HEAD", false, keep_alive);
                        }
                    }
                }
            } else if (method == "MOVE" || method == "COPY") {
                const bool allow_overwrite = (_stricmp(overwrite_hdr.c_str(), "F") != 0);
                send_ok = HandleWebDavMoveOrCopy(s, cfg, sub, dest_hdr, allow_overwrite, method == "MOVE", depth, keep_alive);
            } else if (method == "MKCOL" || method == "DELETE" || method == "PUT") {
                std::wstring local;
                ShareItem item;
                bool is_share_root = false;
                if (!ResolveShareSubpath(cfg, sub, local, &item, &is_share_root)) {
                    send_ok = SendHttpText(s, 404, "Not Found", "text/plain", "Not Found", {}, keep_alive);
                } else if (item.read_only || (method == "DELETE" && is_share_root)) {
                    send_ok = SendHttpText(s, 403, "Forbidden", "text/plain; charset=utf-8", "只读共享禁止写入", {}, keep_alive);
                } else if (method == "MKCOL") {
                    const bool ok = CreateDirectoryW(local.c_str(), nullptr) || GetLastError() == ERROR_ALREADY_EXISTS;
                    send_ok = SendHttpText(s, ok ? 201 : 405, ok ? "Created" : "Method Not Allowed", "text/plain", "", {}, keep_alive);
                } else if (method == "DELETE") {
                    std::error_code ec;
                    const bool ok = std::filesystem::remove_all(local, ec) > 0 && !ec;
                    send_ok = SendHttpText(s, ok ? 204 : 404, ok ? "No Content" : "Not Found", "text/plain", "", {}, keep_alive);
                } else if (method == "PUT") {
                    keep_alive = false;
                    const bool existed = (GetFileAttributesW(local.c_str()) != INVALID_FILE_ATTRIBUTES);
                    if (existed && if_none_match_hdr == "*") {
                        SendHttpText(s, 412, "Precondition Failed", "text/plain; charset=utf-8", "412 Precondition Failed", {}, false);
                    } else {
                        if (StrContainsCaseInsensitive(expect_hdr, "100-continue")) {
                            const char kCont[] = "HTTP/1.1 100 Continue\r\n\r\n";
                            SendAll(s, kCont, sizeof(kCont) - 1);
                        }
                        DWORD put_rto = 120000;
                        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&put_rto), sizeof(put_rto));

                        HANDLE hf = INVALID_HANDLE_VALUE;
                        DWORD err = 0;
                        for (int open_try = 0; open_try < 5; ++open_try) {
                            hf = CreateFileW(local.c_str(), GENERIC_WRITE, FILE_SHARE_READ,
                                             nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
                            if (hf != INVALID_HANDLE_VALUE) break;
                            err = GetLastError();
                            if (err != ERROR_SHARING_VIOLATION && err != ERROR_LOCK_VIOLATION && err != ERROR_ACCESS_DENIED) {
                                break;
                            }
                            Sleep(15);
                        }
                        if (hf == INVALID_HANDLE_VALUE) {
                            SendHttpText(s, (err == ERROR_PATH_NOT_FOUND) ? 409 : 500,
                                         (err == ERROR_PATH_NOT_FOUND) ? "Conflict" : "Internal Server Error",
                                         "text/plain", "Cannot create file", {}, false);
                        } else {
                            const size_t body_off = hdr_body_off;
                            const bool is_chunked = StrContainsCaseInsensitive(transfer_enc_hdr, "chunked");
                            bool stream_ok = true;
                            if (is_chunked) {
                                const std::string leftover = (body_off < req.size()) ? req.substr(body_off) : std::string{};
                                stream_ok = ReceiveChunkedBodyToFile(s, leftover, hf);
                            } else if (has_content_len) {
                                uint64_t written_total = 0;
                                if (body_off < req.size() && content_len > 0) {
                                    DWORD w = 0;
                                    const size_t take = static_cast<size_t>(std::min<uint64_t>(req.size() - body_off, content_len));
                                    if (!WriteFile(hf, req.data() + body_off, static_cast<DWORD>(take), &w, nullptr) || w != take) {
                                        stream_ok = false;
                                    }
                                    written_total += w;
                                }
                                std::vector<char> buf(65536);
                                while (stream_ok && written_total < content_len) {
                                    const int want = static_cast<int>(std::min<uint64_t>(content_len - written_total, buf.size()));
                                    const int n = recv(s, buf.data(), want, 0);
                                    if (n <= 0) { stream_ok = false; break; }
                                    DWORD w = 0;
                                    if (!WriteFile(hf, buf.data(), static_cast<DWORD>(n), &w, nullptr) || w != static_cast<DWORD>(n)) {
                                        stream_ok = false;
                                        break;
                                    }
                                    written_total += w;
                                }
                            } else {
                                if (body_off < req.size()) {
                                    DWORD w = 0;
                                    const DWORD take = static_cast<DWORD>(req.size() - body_off);
                                    if (!WriteFile(hf, req.data() + body_off, take, &w, nullptr) || w != take) {
                                        stream_ok = false;
                                    }
                                }
                                std::vector<char> buf(65536);
                                while (stream_ok) {
                                    const int n = recv(s, buf.data(), static_cast<int>(buf.size()), 0);
                                    if (n == 0) break;
                                    if (n < 0) { stream_ok = false; break; }
                                    DWORD w = 0;
                                    if (!WriteFile(hf, buf.data(), static_cast<DWORD>(n), &w, nullptr) || w != static_cast<DWORD>(n)) {
                                        stream_ok = false;
                                        break;
                                    }
                                }
                            }
                            CloseHandle(hf);
                            if (!stream_ok) {
                                if (!existed) DeleteFileW(local.c_str());
                                SendHttpText(s, 400, "Bad Request", "text/plain", "Incomplete upload stream", {}, false);
                            } else {
                                SendHttpText(s, 201, "Created", "text/plain", "", {}, false);
                            }
                        }
                    }
                }
            } else {
                send_ok = SendHttpText(s, 405, "Method Not Allowed", "text/plain", "", {}, keep_alive);
            }
            if (!keep_alive || !send_ok) break;
            continue;
        }

        // 4. Browser HTML5 download interface (/ or /browse/...)
        std::wstring browse_sub = L"/";
        if (uri_path.starts_with(L"/browse")) browse_sub = uri_path.substr(7);
        if (method == "GET" || method == "HEAD") {
            send_ok = HandleBrowserDir(s, cfg, browse_sub, keep_alive);
        } else {
            send_ok = SendHttpText(s, 405, "Method Not Allowed", "text/plain", "", {}, keep_alive);
        }
        if (!keep_alive || !send_ok) break;
    }

    GracefulCloseHttpSocket(s);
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

    // 2. Built-in HTTP / WebDAV server: keep HTTP listening whenever enable_webdav == true
    //    (built-in server provides plain HTTP; HTTPS requires an external reverse proxy).
    if (!cfg.enable_webdav) {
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

void ClearShareServerThumbCache() {
    auto& lru = ServerThumbLru();
    std::lock_guard<std::mutex> lk(lru.mu);
    lru.map.clear();
    lru.total_bytes = 0;
}

size_t ShareServerThumbCacheCount() {
    auto& lru = ServerThumbLru();
    std::lock_guard<std::mutex> lk(lru.mu);
    return lru.map.size();
}

} // namespace blink::remote

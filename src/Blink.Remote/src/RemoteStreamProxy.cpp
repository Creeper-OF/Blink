#include "Blink/Remote/RemoteClient.h"
#include "RemoteInternal.h"

#include <winhttp.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace blink::remote {

namespace {

using detail::Base64Encode;
using detail::EnsureNetStackInit;
using detail::UrlEncodePath;
using detail::WideToUtf8;

std::wstring LowerExt(const std::wstring& file_name) {
    const size_t dot = file_name.find_last_of(L'.');
    if (dot == std::wstring::npos || dot + 1 >= file_name.size()) return {};
    std::wstring ext = file_name.substr(dot + 1);
    for (auto& ch : ext) {
        if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch - L'A' + L'a');
    }
    return ext;
}

std::string MimeTypeForFile(const std::wstring& file_name) {
    const std::wstring ext = LowerExt(file_name);
    if (ext == L"mp4" || ext == L"m4v") return "video/mp4";
    if (ext == L"mkv") return "video/x-matroska";
    if (ext == L"webm") return "video/webm";
    if (ext == L"mov") return "video/quicktime";
    if (ext == L"avi") return "video/x-msvideo";
    if (ext == L"wmv") return "video/x-ms-wmv";
    if (ext == L"flv") return "video/x-flv";
    if (ext == L"ts" || ext == L"m2ts") return "video/mp2t";
    if (ext == L"mp3") return "audio/mpeg";
    if (ext == L"flac") return "audio/flac";
    if (ext == L"wav") return "audio/wav";
    if (ext == L"m4a" || ext == L"aac") return "audio/mp4";
    if (ext == L"ogg" || ext == L"opus") return "audio/ogg";
    return "application/octet-stream";
}

std::wstring UrlEncodeSegment(const std::wstring& w) {
    const std::string utf8 = WideToUtf8(w);
    static constexpr wchar_t kHex[] = L"0123456789ABCDEF";
    std::wstring out;
    out.reserve(utf8.size() * 2);
    for (unsigned char c : utf8) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<wchar_t>(c));
        } else {
            out.push_back(L'%');
            out.push_back(kHex[(c >> 4) & 0xF]);
            out.push_back(kHex[c & 0xF]);
        }
    }
    return out;
}

bool SendAll(SOCKET s, const char* data, size_t len) {
    size_t sent_total = 0;
    while (sent_total < len) {
        const int n = send(s, data + sent_total, static_cast<int>(std::min<size_t>(len - sent_total, 65536)), 0);
        if (n <= 0) return false;
        sent_total += static_cast<size_t>(n);
    }
    return true;
}

void SendSimpleHttpError(SOCKET s, int code, const char* reason) {
    std::ostringstream oss;
    oss << "HTTP/1.1 " << code << " " << reason << "\r\n"
        << "Content-Length: 0\r\nConnection: close\r\n\r\n";
    const std::string msg = oss.str();
    SendAll(s, msg.data(), msg.size());
}

// Per-media-token head/tail 256 KB RAM cache: absorbs repeated Media Foundation ftyp/moov atom Range probes
// in < 0.05ms without hitting the remote NAS over SFTP or WebDAV!
constexpr size_t kStreamEdgeCacheWindow = 262144; // 256 KB head + 256 KB tail

struct StreamEdgeCache {
    std::mutex mu;
    uint64_t total_size = 0;
    std::vector<char> head_bytes; // Valid bytes [0, head_bytes.size())
    uint64_t tail_start = 0;
    std::vector<char> tail_bytes; // Valid bytes [tail_start, tail_start + tail_bytes.size())

    bool TryReadCachedRange(uint64_t start, uint64_t len, uint64_t& out_total, std::string& out_slice) {
        std::lock_guard<std::mutex> lk(mu);
        if (total_size == 0 || len == 0 || start + len > total_size) return false;
        out_total = total_size;
        if (start + len <= head_bytes.size()) {
            out_slice.assign(head_bytes.data() + static_cast<size_t>(start), static_cast<size_t>(len));
            return true;
        }
        if (!tail_bytes.empty() && start >= tail_start &&
            (start - tail_start) + len <= tail_bytes.size()) {
            out_slice.assign(tail_bytes.data() + static_cast<size_t>(start - tail_start), static_cast<size_t>(len));
            return true;
        }
        return false;
    }

    uint64_t KnownTotal() {
        std::lock_guard<std::mutex> lk(mu);
        return total_size;
    }

    void SetTotalIfKnown(uint64_t total) {
        if (total == 0) return;
        std::lock_guard<std::mutex> lk(mu);
        if (total_size == 0) total_size = total;
    }

    void RecordChunk(uint64_t file_total, uint64_t chunk_off, const char* data, size_t len) {
        if (!data || len == 0) return;
        std::lock_guard<std::mutex> lk(mu);
        if (file_total > 0 && total_size == 0) total_size = file_total;

        // Opportunistically populate contiguous head window [0 .. 256 KB)
        if (chunk_off <= head_bytes.size() && head_bytes.size() < kStreamEdgeCacheWindow) {
            const size_t overlap = static_cast<size_t>(head_bytes.size() - chunk_off);
            if (len > overlap) {
                const char* src = data + overlap;
                const size_t add = std::min<size_t>(len - overlap, kStreamEdgeCacheWindow - head_bytes.size());
                if (head_bytes.empty()) head_bytes.reserve(std::min<size_t>(kStreamEdgeCacheWindow, static_cast<size_t>(std::max<uint64_t>(file_total, add))));
                head_bytes.insert(head_bytes.end(), src, src + add);
            }
        }

        // Opportunistically capture a complete EOF-anchored tail block (where MP4 moov atoms frequently reside)
        if (total_size > 0 && chunk_off + len == total_size && len <= kStreamEdgeCacheWindow && len > tail_bytes.size()) {
            tail_start = chunk_off;
            tail_bytes.assign(data, data + len);
        }
    }
};

struct StreamEntry {
    RemoteProfile profile;
    std::wstring remote_path;
    std::wstring file_name;
    uint64_t known_size = 0;
    std::shared_ptr<StreamEdgeCache> cache;
};

bool ParseByteRange(const std::string& range_hdr, uint64_t total_size,
                    uint64_t& out_start, uint64_t& out_end) {
    if (total_size == 0) return false;
    const size_t eq = range_hdr.find("bytes=");
    if (eq == std::string::npos) return false;
    std::string spec = range_hdr.substr(eq + 6);
    const size_t comma = spec.find(',');
    if (comma != std::string::npos) spec = spec.substr(0, comma);
    const size_t dash = spec.find('-');
    if (dash == std::string::npos) return false;
    const std::string a = spec.substr(0, dash);
    const std::string b = spec.substr(dash + 1);
    try {
        if (a.empty()) {
            const uint64_t suffix = std::stoull(b);
            out_start = (suffix >= total_size) ? 0 : (total_size - suffix);
            out_end = total_size - 1;
        } else {
            out_start = std::stoull(a);
            out_end = b.empty() ? (total_size - 1) : std::min<uint64_t>(std::stoull(b), total_size - 1);
        }
    } catch (...) {
        return false;
    }
    return out_start <= out_end && out_start < total_size;
}

bool TryServeFromEdgeCache(SOCKET client, const StreamEntry& entry,
                           const std::string& method, const std::string& range_hdr) {
    if (!entry.cache) return false;
    const uint64_t total = entry.cache->KnownTotal();
    if (total == 0) return false;

    if (method == "HEAD" && range_hdr.empty()) {
        std::ostringstream hdr;
        hdr << "HTTP/1.1 200 OK\r\n"
            << "Content-Type: " << MimeTypeForFile(entry.file_name) << "\r\n"
            << "Accept-Ranges: bytes\r\n"
            << "Content-Length: " << total << "\r\n"
            << "Connection: close\r\n\r\n";
        const std::string hs = hdr.str();
        SendAll(client, hs.data(), hs.size());
        return true;
    }

    if (range_hdr.empty()) return false;
    uint64_t start = 0, end = 0;
    if (!ParseByteRange(range_hdr, total, start, end)) return false;
    const uint64_t want_len = end - start + 1;
    if (want_len > kStreamEdgeCacheWindow) return false;

    uint64_t cached_total = 0;
    std::string slice;
    if (!entry.cache->TryReadCachedRange(start, want_len, cached_total, slice)) {
        return false;
    }

    std::ostringstream hdr;
    hdr << "HTTP/1.1 206 Partial Content\r\n"
        << "Content-Range: bytes " << start << "-" << end << "/" << cached_total << "\r\n"
        << "Content-Type: " << MimeTypeForFile(entry.file_name) << "\r\n"
        << "Accept-Ranges: bytes\r\n"
        << "Content-Length: " << slice.size() << "\r\n"
        << "Connection: close\r\n\r\n";
    std::string pkt = hdr.str();
    if (method != "HEAD") {
        pkt.append(slice);
    }
    SendAll(client, pkt.data(), pkt.size());
    return true;
}

void StreamSftpToClient(SOCKET client, const StreamEntry& entry,
                        const std::string& method, const std::string& range_hdr) {
    if (TryServeFromEdgeCache(client, entry, method, range_hdr)) {
        return;
    }

    const uint64_t known_total = entry.cache ? entry.cache->KnownTotal() : entry.known_size;
    uint64_t resolved_file_total = known_total;
    bool headers_sent = false;

    const auto status = detail::SftpStreamRangeFromPool(
        entry.profile,
        entry.remote_path,
        known_total,
        [&](uint64_t total, uint64_t& out_offset, uint64_t& out_length, bool& out_head_only) -> bool {
            resolved_file_total = total;
            if (entry.cache) entry.cache->SetTotalIfKnown(total);

            uint64_t start = 0;
            uint64_t end = (total > 0) ? (total - 1) : 0;
            const bool is_range = !range_hdr.empty() && ParseByteRange(range_hdr, total, start, end);
            const uint64_t content_len = (total > 0) ? (end - start + 1) : 0;

            std::ostringstream hdr;
            if (is_range) {
                hdr << "HTTP/1.1 206 Partial Content\r\n"
                    << "Content-Range: bytes " << start << "-" << end << "/" << total << "\r\n";
            } else {
                hdr << "HTTP/1.1 200 OK\r\n";
            }
            hdr << "Content-Type: " << MimeTypeForFile(entry.file_name) << "\r\n"
                << "Accept-Ranges: bytes\r\n"
                << "Content-Length: " << content_len << "\r\n"
                << "Connection: close\r\n\r\n";
            const std::string hdr_str = hdr.str();
            headers_sent = true;
            if (!SendAll(client, hdr_str.data(), hdr_str.size())) {
                return false;
            }
            out_offset = start;
            out_length = content_len;
            out_head_only = (method == "HEAD");
            return true;
        },
        [&](const char* chunk, size_t len, uint64_t chunk_off) -> bool {
            if (entry.cache) {
                entry.cache->RecordChunk(resolved_file_total, chunk_off, chunk, len);
            }
            return SendAll(client, chunk, len);
        });

    if (!headers_sent) {
        if (status == detail::SftpRangeStreamStatus::NotFound) {
            SendSimpleHttpError(client, 404, "Not Found");
        } else {
            SendSimpleHttpError(client, 502, "Bad Gateway");
        }
    }
}

void StreamWebDavToClient(SOCKET client, const StreamEntry& entry,
                          const std::string& method, const std::string& range_hdr) {
    if (TryServeFromEdgeCache(client, entry, method, range_hdr)) {
        return;
    }

    const auto ep = ResolveWebDavEndpoint(entry.profile);
    if (!ep.ok) {
        SendSimpleHttpError(client, 502, "Bad Gateway");
        return;
    }
    if (!ep.is_https && !entry.profile.allow_http) {
        SendSimpleHttpError(client, 403, "Forbidden");
        return;
    }

    std::wstring full_path = ep.base_path;
    while (full_path.size() > 1 && full_path.back() == L'/') full_path.pop_back();
    const std::wstring rel = NormalizeRemotePath(entry.remote_path);
    if (full_path == L"/") full_path = rel;
    else full_path += rel;
    const std::wstring encoded_path = UrlEncodePath(full_path);

    HINTERNET hConn = detail::AcquirePooledWinHttpConnect(ep.host, ep.port, ep.is_https);
    if (!hConn) { SendSimpleHttpError(client, 502, "Bad Gateway"); return; }

    const std::wstring verb = (method == "HEAD") ? L"HEAD" : L"GET";
    HINTERNET hReq = WinHttpOpenRequest(hConn, verb.c_str(), encoded_path.c_str(), nullptr,
                                        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                        ep.is_https ? WINHTTP_FLAG_SECURE : 0);
    if (!hReq) {
        SendSimpleHttpError(client, 502, "Bad Gateway");
        return;
    }
    WinHttpSetTimeouts(hReq, 8000, 10000, 120000, 120000);
    if (ep.is_https && entry.profile.allow_self_signed) {
        DWORD sec = SECURITY_FLAG_IGNORE_UNKNOWN_CA | SECURITY_FLAG_IGNORE_CERT_CN_INVALID |
                    SECURITY_FLAG_IGNORE_CERT_DATE_INVALID;
        WinHttpSetOption(hReq, WINHTTP_OPTION_SECURITY_FLAGS, &sec, sizeof(sec));
    }

    std::wstring hdrs;
    if (!entry.profile.username.empty()) {
        const std::string creds = WideToUtf8(entry.profile.username) + ":" + WideToUtf8(entry.profile.password);
        const std::string b64 = Base64Encode(creds);
        hdrs += L"Authorization: Basic " + std::wstring(b64.begin(), b64.end()) + L"\r\n";
    }
    if (!range_hdr.empty()) {
        hdrs += L"Range: " + std::wstring(range_hdr.begin(), range_hdr.end()) + L"\r\n";
    }
    if (!hdrs.empty()) {
        WinHttpAddRequestHeaders(hReq, hdrs.c_str(), static_cast<DWORD>(-1),
                                 WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
    }

    if (!WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0, nullptr, 0, 0, 0) ||
        !WinHttpReceiveResponse(hReq, nullptr)) {
        WinHttpCloseHandle(hReq);
        SendSimpleHttpError(client, 502, "Bad Gateway");
        return;
    }

    DWORD status = 200, st_sz = sizeof(status);
    WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX, &status, &st_sz, WINHTTP_NO_HEADER_INDEX);
    wchar_t cl_buf[64]{}, cr_buf[128]{};
    DWORD cl_sz = sizeof(cl_buf), cr_sz = sizeof(cr_buf);
    const bool has_cl = WinHttpQueryHeaders(hReq, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX,
                                            cl_buf, &cl_sz, WINHTTP_NO_HEADER_INDEX) != FALSE;
    const bool has_cr = WinHttpQueryHeaders(hReq, WINHTTP_QUERY_CONTENT_RANGE, WINHTTP_HEADER_NAME_BY_INDEX,
                                            cr_buf, &cr_sz, WINHTTP_NO_HEADER_INDEX) != FALSE;

    uint64_t range_start = 0;
    uint64_t total_file_sz = entry.cache ? entry.cache->KnownTotal() : entry.known_size;
    if (status == 200 && has_cl) {
        total_file_sz = _wcstoui64(cl_buf, nullptr, 10);
        if (entry.cache) entry.cache->SetTotalIfKnown(total_file_sz);
    } else if (status == 206 && has_cr) {
        unsigned long long s_val = 0, e_val = 0, t_val = 0;
        if (swscanf_s(cr_buf, L"bytes %llu-%llu/%llu", &s_val, &e_val, &t_val) == 3) {
            range_start = s_val;
            total_file_sz = t_val;
            if (entry.cache) entry.cache->SetTotalIfKnown(total_file_sz);
        }
    }

    const char* reason = (status == 206) ? " Partial Content\r\n"
                       : (status == 200) ? " OK\r\n"
                       : (status == 416) ? " Range Not Satisfiable\r\n"
                       : (status == 404) ? " Not Found\r\n"
                       : (status == 401) ? " Unauthorized\r\n"
                                         : " Error\r\n";
    std::ostringstream resp;
    resp << "HTTP/1.1 " << status << reason
         << "Content-Type: " << MimeTypeForFile(entry.file_name) << "\r\n"
         << "Accept-Ranges: bytes\r\n";
    if (has_cl) resp << "Content-Length: " << WideToUtf8(cl_buf) << "\r\n";
    if (has_cr) resp << "Content-Range: " << WideToUtf8(cr_buf) << "\r\n";
    resp << "Connection: close\r\n\r\n";
    const std::string resp_s = resp.str();

    if (SendAll(client, resp_s.data(), resp_s.size()) && method != "HEAD" && (status == 200 || status == 206)) {
        std::vector<char> buf(65536);
        std::string small_tail_accum;
        const bool collect_tail = (entry.cache && total_file_sz > 0 && has_cl &&
                                   _wcstoui64(cl_buf, nullptr, 10) <= kStreamEdgeCacheWindow &&
                                   range_start + _wcstoui64(cl_buf, nullptr, 10) == total_file_sz);
        uint64_t cur_off = range_start;
        DWORD avail = 0;
        while (WinHttpQueryDataAvailable(hReq, &avail) && avail > 0) {
            DWORD got = 0;
            const DWORD want = std::min<DWORD>(avail, static_cast<DWORD>(buf.size()));
            if (!WinHttpReadData(hReq, buf.data(), want, &got) || got == 0) break;
            if (entry.cache && cur_off < kStreamEdgeCacheWindow) {
                entry.cache->RecordChunk(total_file_sz, cur_off, buf.data(), got);
            }
            if (collect_tail) {
                small_tail_accum.append(buf.data(), got);
            }
            cur_off += got;
            if (!SendAll(client, buf.data(), got)) break;
        }
        if (collect_tail && range_start + small_tail_accum.size() == total_file_sz) {
            entry.cache->RecordChunk(total_file_sz, range_start, small_tail_accum.data(), small_tail_accum.size());
        }
    }

    WinHttpCloseHandle(hReq);
}

std::mutex g_proxy_mu;
std::unordered_map<std::string, StreamEntry> g_stream_tokens;
std::unordered_map<std::wstring, std::string> g_stream_key_to_token;
SOCKET g_listen_sock = INVALID_SOCKET;
uint16_t g_listen_port = 0;
std::atomic<bool> g_proxy_running{false};
std::thread g_accept_thread;

void HandleClient(SOCKET client) {
    DWORD rto = 10000;
    setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&rto), sizeof(rto));
    BOOL nodelay = TRUE;
    setsockopt(client, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));

    std::string req;
    char buf[2048];
    while (req.find("\r\n\r\n") == std::string::npos && req.size() < 16384) {
        const int n = recv(client, buf, sizeof(buf), 0);
        if (n <= 0) break;
        req.append(buf, static_cast<size_t>(n));
    }
    if (req.empty()) { closesocket(client); return; }

    std::istringstream iss(req);
    std::string method, target;
    iss >> method >> target;
    if (method != "GET" && method != "HEAD") {
        SendSimpleHttpError(client, 405, "Method Not Allowed");
        closesocket(client);
        return;
    }

    std::string token;
    if (target.size() > 1 && target[0] == '/') {
        const size_t slash = target.find('/', 1);
        token = (slash == std::string::npos) ? target.substr(1) : target.substr(1, slash - 1);
    }

    std::string range_hdr;
    std::string line;
    std::getline(iss, line);
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.size() > 6 && _strnicmp(line.c_str(), "Range:", 6) == 0) {
            size_t p = 6;
            while (p < line.size() && line[p] == ' ') ++p;
            range_hdr = line.substr(p);
            break;
        }
    }

    StreamEntry entry;
    bool found = false;
    {
        std::lock_guard<std::mutex> lock(g_proxy_mu);
        auto it = g_stream_tokens.find(token);
        if (it != g_stream_tokens.end()) {
            entry = it->second;
            found = true;
        }
    }
    if (!found) {
        SendSimpleHttpError(client, 404, "Not Found");
        closesocket(client);
        return;
    }

    if (entry.profile.protocol == RemoteProtocol::WebDav) {
        StreamWebDavToClient(client, entry, method, range_hdr);
    } else {
        StreamSftpToClient(client, entry, method, range_hdr);
    }
    closesocket(client);
}

bool EnsureProxyServerStartedLocked() {
    if (g_proxy_running.load() && g_listen_port != 0) return true;

    if (!EnsureNetStackInit()) return false;

    SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (ls == INVALID_SOCKET) return false;

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (bind(ls, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || listen(ls, 32) != 0) {
        closesocket(ls);
        return false;
    }

    int alen = sizeof(addr);
    if (getsockname(ls, reinterpret_cast<sockaddr*>(&addr), &alen) != 0) {
        closesocket(ls);
        return false;
    }
    g_listen_sock = ls;
    g_listen_port = ntohs(addr.sin_port);
    g_proxy_running.store(true);

    g_accept_thread = std::thread([]() {
        while (g_proxy_running.load()) {
            SOCKET c = accept(g_listen_sock, nullptr, nullptr);
            if (c == INVALID_SOCKET) break;
            std::thread(HandleClient, c).detach();
        }
    });
    return true;
}

} // namespace

bool IsStreamableMediaExtension(const std::wstring& file_name) {
    const std::wstring ext = LowerExt(file_name);
    static const wchar_t* kMediaExts[] = {
        L"mp4", L"mkv", L"avi", L"mov", L"webm", L"wmv", L"flv", L"m4v", L"ts", L"m2ts", L"mpg", L"mpeg",
        L"mp3", L"flac", L"wav", L"aac", L"m4a", L"ogg", L"opus", L"wma"
    };
    for (const wchar_t* m : kMediaExts) {
        if (ext == m) return true;
    }
    return false;
}

std::wstring RegisterRemoteStreamUrl(const RemoteProfile& prof, const std::wstring& remote_path,
                                     const std::wstring& file_name, uint64_t known_size) {
    std::lock_guard<std::mutex> lock(g_proxy_mu);
    if (!EnsureProxyServerStartedLocked()) return {};

    const std::wstring norm_path = NormalizeRemotePath(remote_path);
    const std::wstring dedup_key = RemotePeerKey(prof) + L"|" + norm_path + L"|" + std::to_wstring(known_size);
    auto existing_it = g_stream_key_to_token.find(dedup_key);
    if (existing_it != g_stream_key_to_token.end()) {
        const std::string& tok = existing_it->second;
        if (g_stream_tokens.find(tok) != g_stream_tokens.end()) {
            const std::wstring tok_w(tok.begin(), tok.end());
            return L"http://127.0.0.1:" + std::to_wstring(g_listen_port) + L"/" + tok_w + L"/" + UrlEncodeSegment(file_name);
        }
    }

    std::random_device rd;
    uint64_t r = (static_cast<uint64_t>(rd()) << 32) ^ static_cast<uint64_t>(rd());
    char hex[24]{};
    std::snprintf(hex, sizeof(hex), "%016llx", static_cast<unsigned long long>(r));
    std::string tok(hex);

    if (g_stream_tokens.size() >= 128) {
        g_stream_tokens.clear();
        g_stream_key_to_token.clear();
    }

    auto edge_cache = std::make_shared<StreamEdgeCache>();
    edge_cache->total_size = known_size;
    g_stream_tokens[tok] = {prof, norm_path, file_name, known_size, std::move(edge_cache)};
    g_stream_key_to_token[dedup_key] = tok;

    const std::wstring tok_w(tok.begin(), tok.end());
    return L"http://127.0.0.1:" + std::to_wstring(g_listen_port) + L"/" + tok_w + L"/" + UrlEncodeSegment(file_name);
}

void ShutdownRemoteStreamProxy() {
    g_proxy_running.store(false);
    SOCKET ls = INVALID_SOCKET;
    {
        std::lock_guard<std::mutex> lock(g_proxy_mu);
        ls = g_listen_sock;
        g_listen_sock = INVALID_SOCKET;
        g_listen_port = 0;
        g_stream_tokens.clear();
        g_stream_key_to_token.clear();
    }
    if (ls != INVALID_SOCKET) {
        closesocket(ls);
    }
    if (g_accept_thread.joinable()) {
        g_accept_thread.join();
    }
}

} // namespace blink::remote

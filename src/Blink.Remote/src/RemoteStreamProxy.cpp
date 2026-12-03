#include "Blink/Remote/RemoteClient.h"
#include "RemoteInternal.h"

#include <winhttp.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace blink::remote {

namespace {

using detail::AuthenticateSshSession;
using detail::Base64Encode;
using detail::ConnectTcpWithTimeout;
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
        const int n = send(s, data + sent_total, static_cast<int>(len - sent_total), 0);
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

struct StreamEntry {
    RemoteProfile profile;
    std::wstring remote_path;
    std::wstring file_name;
    uint64_t known_size = 0;
};

struct StreamSftpConn {
    SOCKET sock = INVALID_SOCKET;
    LIBSSH2_SESSION* sess = nullptr;
    LIBSSH2_SFTP* sftp = nullptr;
    ~StreamSftpConn() {
        if (sftp) libssh2_sftp_shutdown(sftp);
        if (sess) { libssh2_session_disconnect(sess, "bye"); libssh2_session_free(sess); }
        if (sock != INVALID_SOCKET) closesocket(sock);
    }
};

bool OpenDedicatedSftp(const RemoteProfile& prof, StreamSftpConn& out) {
    out.sock = ConnectTcpWithTimeout(WideToUtf8(prof.endpoint), prof.port == 0 ? 22 : prof.port, 8000);
    if (out.sock == INVALID_SOCKET) return false;

    out.sess = libssh2_session_init();
    if (!out.sess) return false;
    libssh2_session_set_blocking(out.sess, 1);
    libssh2_session_set_timeout(out.sess, 15000);
    if (libssh2_session_handshake(out.sess, static_cast<libssh2_socket_t>(out.sock)) != 0) return false;
    if (!AuthenticateSshSession(out.sess, prof)) return false;

    out.sftp = libssh2_sftp_init(out.sess);
    return out.sftp != nullptr;
}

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

void StreamSftpToClient(SOCKET client, const StreamEntry& entry,
                        const std::string& method, const std::string& range_hdr) {
    StreamSftpConn conn;
    if (!OpenDedicatedSftp(entry.profile, conn)) {
        SendSimpleHttpError(client, 502, "Bad Gateway");
        return;
    }

    const std::string rpath = WideToUtf8(NormalizeRemotePath(entry.remote_path));
    LIBSSH2_SFTP_ATTRIBUTES st{};
    uint64_t total = entry.known_size;
    if (libssh2_sftp_stat(conn.sftp, rpath.c_str(), &st) == 0 && (st.flags & LIBSSH2_SFTP_ATTR_SIZE)) {
        total = st.filesize;
    }

    LIBSSH2_SFTP_HANDLE* fh = libssh2_sftp_open(conn.sftp, rpath.c_str(), LIBSSH2_FXF_READ, 0);
    if (!fh) {
        SendSimpleHttpError(client, 404, "Not Found");
        return;
    }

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
    if (!SendAll(client, hdr_str.data(), hdr_str.size()) || method == "HEAD") {
        libssh2_sftp_close(fh);
        return;
    }

    if (start > 0) {
        libssh2_sftp_seek64(fh, start);
    }

    std::vector<char> buf(131072);
    uint64_t remaining = content_len;
    while (remaining > 0) {
        const size_t want = static_cast<size_t>(std::min<uint64_t>(buf.size(), remaining));
        const ssize_t n = libssh2_sftp_read(fh, buf.data(), want);
        if (n <= 0) break;
        if (!SendAll(client, buf.data(), static_cast<size_t>(n))) break;
        remaining -= static_cast<uint64_t>(n);
    }
    libssh2_sftp_close(fh);
}

void StreamWebDavToClient(SOCKET client, const StreamEntry& entry,
                          const std::string& method, const std::string& range_hdr) {
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256]{};
    wchar_t base_path[1024]{};
    uc.lpszHostName = host;
    uc.dwHostNameLength = static_cast<DWORD>(std::size(host));
    uc.lpszUrlPath = base_path;
    uc.dwUrlPathLength = static_cast<DWORD>(std::size(base_path));
    if (!WinHttpCrackUrl(entry.profile.endpoint.c_str(), 0, 0, &uc)) {
        SendSimpleHttpError(client, 502, "Bad Gateway");
        return;
    }
    const bool is_https = (uc.nScheme == INTERNET_SCHEME_HTTPS);
    if (!is_https && !entry.profile.allow_http) {
        SendSimpleHttpError(client, 403, "Forbidden");
        return;
    }

    std::wstring full_path = base_path;
    while (full_path.size() > 1 && full_path.back() == L'/') full_path.pop_back();
    std::wstring rel = NormalizeRemotePath(entry.remote_path);
    if (full_path == L"/") full_path = rel;
    else full_path += rel;
    const std::wstring encoded_path = UrlEncodePath(full_path);

    HINTERNET hSession = WinHttpOpen(L"BlinkV2/2.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                     WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) { SendSimpleHttpError(client, 502, "Bad Gateway"); return; }
    HINTERNET hConn = WinHttpConnect(hSession, host, uc.nPort, 0);
    if (!hConn) { WinHttpCloseHandle(hSession); SendSimpleHttpError(client, 502, "Bad Gateway"); return; }

    const std::wstring verb = (method == "HEAD") ? L"HEAD" : L"GET";
    HINTERNET hReq = WinHttpOpenRequest(hConn, verb.c_str(), encoded_path.c_str(), nullptr,
                                        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                        is_https ? WINHTTP_FLAG_SECURE : 0);
    if (!hReq) {
        WinHttpCloseHandle(hConn);
        WinHttpCloseHandle(hSession);
        SendSimpleHttpError(client, 502, "Bad Gateway");
        return;
    }
    if (is_https && entry.profile.allow_self_signed) {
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
        WinHttpCloseHandle(hConn);
        WinHttpCloseHandle(hSession);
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

    std::ostringstream resp;
    resp << "HTTP/1.1 " << status << (status == 206 ? " Partial Content\r\n" : " OK\r\n")
         << "Content-Type: " << MimeTypeForFile(entry.file_name) << "\r\n"
         << "Accept-Ranges: bytes\r\n";
    if (has_cl) resp << "Content-Length: " << WideToUtf8(cl_buf) << "\r\n";
    if (has_cr) resp << "Content-Range: " << WideToUtf8(cr_buf) << "\r\n";
    resp << "Connection: close\r\n\r\n";
    const std::string resp_s = resp.str();

    if (SendAll(client, resp_s.data(), resp_s.size()) && method != "HEAD") {
        std::vector<char> buf(65536);
        DWORD avail = 0;
        while (WinHttpQueryDataAvailable(hReq, &avail) && avail > 0) {
            DWORD got = 0;
            const DWORD want = std::min<DWORD>(avail, static_cast<DWORD>(buf.size()));
            if (!WinHttpReadData(hReq, buf.data(), want, &got) || got == 0) break;
            if (!SendAll(client, buf.data(), got)) break;
        }
    }

    WinHttpCloseHandle(hReq);
    WinHttpCloseHandle(hConn);
    WinHttpCloseHandle(hSession);
}

std::mutex g_proxy_mu;
std::unordered_map<std::string, StreamEntry> g_stream_tokens;
SOCKET g_listen_sock = INVALID_SOCKET;
uint16_t g_listen_port = 0;
std::atomic<bool> g_proxy_running{false};
std::thread g_accept_thread;

void HandleClient(SOCKET client) {
    DWORD rto = 10000;
    setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&rto), sizeof(rto));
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

    // URL format: /<token>/<encoded_filename>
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
    addr.sin_port = 0; // OS assigns ephemeral port on 127.0.0.1 only
    if (bind(ls, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || listen(ls, 16) != 0) {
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

    // Generate 16-hex-char unguessable token
    std::random_device rd;
    uint64_t r = (static_cast<uint64_t>(rd()) << 32) ^ static_cast<uint64_t>(rd());
    char hex[24]{};
    std::snprintf(hex, sizeof(hex), "%016llx", static_cast<unsigned long long>(r));
    std::string tok(hex);

    if (g_stream_tokens.size() > 64) {
        g_stream_tokens.clear();
    }
    g_stream_tokens[tok] = {prof, remote_path, file_name, known_size};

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
    }
    if (ls != INVALID_SOCKET) {
        closesocket(ls);
    }
    if (g_accept_thread.joinable()) {
        g_accept_thread.join();
    }
}

} // namespace blink::remote

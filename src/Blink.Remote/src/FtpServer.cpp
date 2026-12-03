#include "Blink/Remote/ShareServer.h"
#include "RemoteInternal.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace blink::remote::detail {

namespace {

std::mutex g_ftp_mu;
std::atomic<bool> g_ftp_running{false};
std::thread g_ftp_thread;
SOCKET g_ftp_listen = INVALID_SOCKET;
ShareConfig g_ftp_cfg;
uint16_t g_ftp_port = 0;

void FtpSend(SOCKET s, const std::string& line) {
    const std::string msg = line + "\r\n";
    send(s, msg.data(), static_cast<int>(msg.size()), 0);
}

std::string UrlDecodePercent(const std::string& in) {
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

std::wstring DecodeFtpArg(const std::string& raw, bool* was_acp = nullptr) {
    if (was_acp) *was_acp = false;
    if (raw.empty()) return {};
    const std::string src = (raw.find('%') != std::string::npos) ? UrlDecodePercent(raw) : raw;
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, src.data(), static_cast<int>(src.size()), nullptr, 0);
    std::wstring out;
    if (n > 0) {
        out.resize(static_cast<size_t>(n));
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, src.data(), static_cast<int>(src.size()), out.data(), n);
    } else {
        if (was_acp) *was_acp = true;
        n = MultiByteToWideChar(CP_ACP, 0, src.data(), static_cast<int>(src.size()), nullptr, 0);
        if (n > 0) {
            out.resize(static_cast<size_t>(n));
            MultiByteToWideChar(CP_ACP, 0, src.data(), static_cast<int>(src.size()), out.data(), n);
        }
    }
    for (wchar_t& ch : out) if (ch == L'\\') ch = L'/';
    return out;
}

std::string EncodeFtpName(const std::wstring& w, bool use_utf8) {
    if (use_utf8) return WideToUtf8(w);
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_ACP, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return WideToUtf8(w);
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_ACP, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}

bool FtpResolvePath(const ShareConfig& cfg, const std::wstring& vpath, std::wstring& out_local, ShareItem* out_item = nullptr) {
    std::wstring p = vpath;
    while (!p.empty() && p.front() == L'/') p.erase(p.begin());
    while (!p.empty() && p.back() == L'/') p.pop_back();
    if (p.empty()) return false;
    const size_t sl = p.find(L'/');
    const std::wstring alias = (sl == std::wstring::npos) ? p : p.substr(0, sl);
    const std::wstring rel = (sl == std::wstring::npos) ? L"" : p.substr(sl + 1);
    const ShareItem* found = nullptr;
    for (const auto& s : cfg.shares) {
        if (s.enabled && _wcsicmp(s.alias.c_str(), alias.c_str()) == 0) { found = &s; break; }
    }
    if (!found) return false;
    std::wstring clean;
    size_t pos = 0;
    while (pos < rel.size()) {
        const size_t nxt = rel.find(L'/', pos);
        const std::wstring seg = (nxt == std::wstring::npos) ? rel.substr(pos) : rel.substr(pos, nxt - pos);
        if (seg == L".." || seg == L"." || seg.find(L'\\') != std::wstring::npos) return false;
        if (!seg.empty()) { if (!clean.empty()) clean.push_back(L'\\'); clean += seg; }
        if (nxt == std::wstring::npos) break;
        pos = nxt + 1;
    }
    std::wstring base = found->local_path;
    if (base.size() > 3 && (base.back() == L'\\' || base.back() == L'/')) base.pop_back();
    out_local = clean.empty() ? base : ((base.back() == L'\\') ? (base + clean) : (base + L"\\" + clean));
    if (out_item) *out_item = *found;
    return true;
}

std::wstring JoinVPath(const std::wstring& cwd, const std::wstring& arg) {
    std::wstring raw = (!arg.empty() && arg.front() == L'/') ? arg : ((cwd == L"/" ? L"/" : cwd + L"/") + arg);
    std::vector<std::wstring> segs;
    size_t pos = 0;
    while (pos < raw.size()) {
        const size_t nxt = raw.find(L'/', pos);
        const std::wstring s = (nxt == std::wstring::npos) ? raw.substr(pos) : raw.substr(pos, nxt - pos);
        if (s == L"..") { if (!segs.empty()) segs.pop_back(); }
        else if (!s.empty() && s != L".") segs.push_back(s);
        if (nxt == std::wstring::npos) break;
        pos = nxt + 1;
    }
    if (segs.empty()) return L"/";
    std::wstring out;
    for (const auto& s : segs) out += L"/" + s;
    return out;
}

SOCKET OpenPassiveListener(const ShareConfig& cfg, uint16_t& out_port) {
    const uint16_t lo = std::max<uint16_t>(1024, cfg.ftp_pasv_min);
    const uint16_t hi = std::max<uint16_t>(lo, cfg.ftp_pasv_max);
    static std::atomic<uint32_t> rr{0};
    const uint32_t span = static_cast<uint32_t>(hi - lo) + 1u;
    for (uint32_t tries = 0; tries < std::min<uint32_t>(span, 32u); ++tries) {
        const uint16_t cand = static_cast<uint16_t>(lo + ((rr.fetch_add(1) + tries) % span));
        SOCKET ds = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (ds == INVALID_SOCKET) continue;
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(cand);
        a.sin_addr.s_addr = htonl(INADDR_ANY);
        if (bind(ds, reinterpret_cast<const sockaddr*>(&a), sizeof(a)) == 0 && listen(ds, 1) == 0) {
            out_port = cand;
            return ds;
        }
        closesocket(ds);
    }
    return INVALID_SOCKET;
}

SOCKET AcceptDataConn(SOCKET& pasv_listen) {
    if (pasv_listen == INVALID_SOCKET) return INVALID_SOCKET;
    fd_set rfds{};
    FD_ZERO(&rfds);
    FD_SET(pasv_listen, &rfds);
    timeval tv{10, 0};
    SOCKET data = INVALID_SOCKET;
    if (select(0, &rfds, nullptr, nullptr, &tv) > 0) {
        data = accept(pasv_listen, nullptr, nullptr);
    }
    closesocket(pasv_listen);
    pasv_listen = INVALID_SOCKET;
    return data;
}

void HandleFtpClient(SOCKET cli) {
    ShareConfig cfg;
    {
        std::lock_guard<std::mutex> lock(g_ftp_mu);
        cfg = g_ftp_cfg;
    }
    DWORD idle_ms = std::clamp<DWORD>(cfg.ftp_idle_sec * 1000u, 30000u, 3600000u);
    setsockopt(cli, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&idle_ms), sizeof(idle_ms));
    setsockopt(cli, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&idle_ms), sizeof(idle_ms));
    BOOL nodelay = TRUE;
    setsockopt(cli, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));

    FtpSend(cli, "220 Blink FTP Server Ready");
    bool authed = !cfg.require_auth;
    bool use_utf8 = true;
    std::string pending_user;
    std::wstring cwd = L"/";
    std::wstring rename_from_local;
    SOCKET pasv_listen = INVALID_SOCKET;

    std::string rx;
    char buf[1024]{};
    while (true) {
        size_t nl = rx.find('\n');
        while (nl == std::string::npos) {
            const int n = recv(cli, buf, sizeof(buf), 0);
            if (n <= 0) { if (pasv_listen != INVALID_SOCKET) closesocket(pasv_listen); closesocket(cli); return; }
            rx.append(buf, static_cast<size_t>(n));
            if (rx.size() > 8192) { if (pasv_listen != INVALID_SOCKET) closesocket(pasv_listen); closesocket(cli); return; }
            nl = rx.find('\n');
        }
        std::string line = rx.substr(0, nl);
        rx.erase(0, nl + 1);
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
        if (line.empty()) continue;

        const size_t sp = line.find(' ');
        std::string cmd = (sp == std::string::npos) ? line : line.substr(0, sp);
        std::string arg = (sp == std::string::npos) ? "" : line.substr(sp + 1);
        for (char& ch : cmd) ch = static_cast<char>(toupper(static_cast<unsigned char>(ch)));

        if (cmd == "QUIT") { FtpSend(cli, "221 Goodbye"); break; }
        if (cmd == "OPTS") {
            std::string up = arg;
            for (char& ch : up) ch = static_cast<char>(toupper(static_cast<unsigned char>(ch)));
            if (up.find("UTF8 OFF") != std::string::npos) use_utf8 = false;
            else if (up.find("UTF8 ON") != std::string::npos) use_utf8 = true;
            FtpSend(cli, "200 OK");
            continue;
        }
        if (cmd == "NOOP") { FtpSend(cli, "200 OK"); continue; }
        if (cmd == "SYST") { FtpSend(cli, "215 UNIX Type: L8"); continue; }
        if (cmd == "FEAT") { FtpSend(cli, "211-Features:\r\n UTF8\r\n SIZE\r\n PASV\r\n211 End"); continue; }
        if (cmd == "USER") {
            pending_user = arg;
            if (!cfg.require_auth) { authed = true; FtpSend(cli, "230 Logged in"); }
            else FtpSend(cli, "331 Password required");
            continue;
        }
        if (cmd == "PASS") {
            if (!cfg.require_auth || (pending_user == WideToUtf8(cfg.username) && arg == WideToUtf8(cfg.password))) {
                authed = true;
                FtpSend(cli, "230 Logged in");
            } else {
                FtpSend(cli, "530 Login incorrect");
            }
            continue;
        }
        if (!authed) { FtpSend(cli, "530 Please login"); continue; }
        if (cmd == "TYPE") { FtpSend(cli, "200 Type set"); continue; }
        if (cmd == "PWD" || cmd == "XPWD") {
            FtpSend(cli, "257 \"" + EncodeFtpName(cwd, use_utf8) + "\" is current directory.");
            continue;
        }
        if (cmd == "CDUP" || cmd == "XCUP") { cwd = JoinVPath(cwd, L".."); FtpSend(cli, "250 OK"); continue; }
        if (cmd == "CWD" || cmd == "XCWD") {
            bool acp = false;
            const std::wstring decoded = DecodeFtpArg(arg, &acp);
            if (acp) use_utf8 = false;
            const std::wstring target = decoded.empty() ? L"/" : JoinVPath(cwd, decoded);
            if (target == L"/") { cwd = L"/"; FtpSend(cli, "250 OK"); continue; }
            std::wstring local;
            if (FtpResolvePath(cfg, target, local)) {
                const DWORD a = GetFileAttributesW(local.c_str());
                if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY)) {
                    cwd = target;
                    FtpSend(cli, "250 OK");
                    continue;
                }
            }
            FtpSend(cli, "550 Directory not found");
            continue;
        }
        if (cmd == "SIZE") {
            std::wstring local;
            if (FtpResolvePath(cfg, JoinVPath(cwd, DecodeFtpArg(arg)), local)) {
                WIN32_FILE_ATTRIBUTE_DATA fad{};
                if (GetFileAttributesExW(local.c_str(), GetFileExInfoStandard, &fad) &&
                    (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
                    const uint64_t sz = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
                    FtpSend(cli, "213 " + std::to_string(sz));
                    continue;
                }
            }
            FtpSend(cli, "550 File not found");
            continue;
        }
        if (cmd == "PASV" || cmd == "EPSV") {
            if (pasv_listen != INVALID_SOCKET) { closesocket(pasv_listen); pasv_listen = INVALID_SOCKET; }
            uint16_t dport = 0;
            pasv_listen = OpenPassiveListener(cfg, dport);
            if (pasv_listen == INVALID_SOCKET) { FtpSend(cli, "425 Cannot open passive socket"); continue; }
            if (cmd == "EPSV") {
                FtpSend(cli, "229 Entering Extended Passive Mode (|||" + std::to_string(dport) + "|)");
            } else {
                sockaddr_in local_addr{};
                int alen = sizeof(local_addr);
                getsockname(cli, reinterpret_cast<sockaddr*>(&local_addr), &alen);
                const uint32_t ip = ntohl(local_addr.sin_addr.s_addr);
                char pbuf[128]{};
                std::snprintf(pbuf, sizeof(pbuf), "227 Entering Passive Mode (%u,%u,%u,%u,%u,%u)",
                              (ip >> 24) & 255, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255,
                              (dport >> 8) & 255, dport & 255);
                FtpSend(cli, pbuf);
            }
            continue;
        }
        if (cmd == "LIST" || cmd == "NLST") {
            const bool names_only = (cmd == "NLST");
            // Strip optional flags like "-a", "-l", "-la" from LIST arg
            std::string list_arg = arg;
            while (list_arg.starts_with("-")) {
                const size_t sp2 = list_arg.find(' ');
                if (sp2 == std::string::npos) { list_arg.clear(); break; }
                list_arg = list_arg.substr(sp2 + 1);
                while (!list_arg.empty() && list_arg.front() == ' ') list_arg.erase(list_arg.begin());
            }
            const std::wstring list_dir = list_arg.empty() ? cwd : JoinVPath(cwd, DecodeFtpArg(list_arg));

            FtpSend(cli, "150 Opening data connection");
            SOCKET data = AcceptDataConn(pasv_listen);
            if (data == INVALID_SOCKET) { FtpSend(cli, "425 Can't open data connection"); continue; }
            std::ostringstream out;
            if (list_dir == L"/") {
                for (const auto& s : cfg.shares) {
                    if (!s.enabled) continue;
                    const std::string nm = EncodeFtpName(s.alias, use_utf8);
                    if (names_only) out << nm << "\r\n";
                    else out << "drwxr-xr-x 1 blink blink 0 Jan 01 12:00 " << nm << "\r\n";
                }
            } else {
                std::wstring local;
                if (FtpResolvePath(cfg, list_dir, local)) {
                    std::wstring pat = local.ends_with(L"\\") ? (local + L"*") : (local + L"\\*");
                    WIN32_FIND_DATAW fd{};
                    HANDLE hf = FindFirstFileW(pat.c_str(), &fd);
                    if (hf != INVALID_HANDLE_VALUE) {
                        do {
                            if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
                            const bool is_d = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                            const uint64_t sz = (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
                            const std::string nm = EncodeFtpName(fd.cFileName, use_utf8);
                            if (names_only) out << nm << "\r\n";
                            else out << (is_d ? "drwxr-xr-x 1 blink blink " : "-rw-r--r-- 1 blink blink ")
                                     << sz << " Jan 01 12:00 " << nm << "\r\n";
                        } while (FindNextFileW(hf, &fd));
                        FindClose(hf);
                    }
                }
            }
            const std::string ls = out.str();
            if (!ls.empty()) send(data, ls.data(), static_cast<int>(ls.size()), 0);
            closesocket(data);
            FtpSend(cli, "226 Transfer complete");
            continue;
        }
        if (cmd == "RETR") {
            std::wstring local;
            if (!FtpResolvePath(cfg, JoinVPath(cwd, DecodeFtpArg(arg)), local)) { FtpSend(cli, "550 Not found"); continue; }
            HANDLE hf = CreateFileW(local.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (hf == INVALID_HANDLE_VALUE) { FtpSend(cli, "550 Cannot open file"); continue; }
            FtpSend(cli, "150 Opening data connection");
            SOCKET data = AcceptDataConn(pasv_listen);
            if (data == INVALID_SOCKET) { CloseHandle(hf); FtpSend(cli, "425 Data failed"); continue; }
            std::vector<char> fbuf(65536);
            DWORD got = 0;
            while (ReadFile(hf, fbuf.data(), static_cast<DWORD>(fbuf.size()), &got, nullptr) && got > 0) {
                if (send(data, fbuf.data(), static_cast<int>(got), 0) <= 0) break;
            }
            CloseHandle(hf);
            closesocket(data);
            FtpSend(cli, "226 Transfer complete");
            continue;
        }
        if (cmd == "STOR") {
            std::wstring local;
            ShareItem si;
            if (!FtpResolvePath(cfg, JoinVPath(cwd, DecodeFtpArg(arg)), local, &si)) { FtpSend(cli, "550 Invalid path"); continue; }
            if (si.read_only) { FtpSend(cli, "550 Permission denied (read-only share)"); continue; }
            HANDLE hf = CreateFileW(local.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (hf == INVALID_HANDLE_VALUE) { FtpSend(cli, "550 Cannot create file"); continue; }
            FtpSend(cli, "150 Opening data connection for upload");
            SOCKET data = AcceptDataConn(pasv_listen);
            if (data == INVALID_SOCKET) { CloseHandle(hf); FtpSend(cli, "425 Data connection failed"); continue; }
            std::vector<char> fbuf(65536);
            int n = 0;
            while ((n = recv(data, fbuf.data(), static_cast<int>(fbuf.size()), 0)) > 0) {
                DWORD w = 0;
                WriteFile(hf, fbuf.data(), static_cast<DWORD>(n), &w, nullptr);
            }
            CloseHandle(hf);
            closesocket(data);
            FtpSend(cli, "226 Upload complete");
            continue;
        }
        if (cmd == "MKD" || cmd == "XMKD") {
            std::wstring local;
            ShareItem si;
            const std::wstring vtarget = JoinVPath(cwd, DecodeFtpArg(arg));
            if (!FtpResolvePath(cfg, vtarget, local, &si)) { FtpSend(cli, "550 Invalid path"); continue; }
            if (si.read_only) { FtpSend(cli, "550 Permission denied (read-only share)"); continue; }
            if (CreateDirectoryW(local.c_str(), nullptr) || GetLastError() == ERROR_ALREADY_EXISTS) {
                FtpSend(cli, "257 \"" + EncodeFtpName(vtarget, use_utf8) + "\" created");
            } else {
                FtpSend(cli, "550 Cannot create directory");
            }
            continue;
        }
        if (cmd == "DELE") {
            std::wstring local;
            ShareItem si;
            if (!FtpResolvePath(cfg, JoinVPath(cwd, DecodeFtpArg(arg)), local, &si)) { FtpSend(cli, "550 Not found"); continue; }
            if (si.read_only) { FtpSend(cli, "550 Permission denied (read-only share)"); continue; }
            FtpSend(cli, DeleteFileW(local.c_str()) ? "250 File deleted" : "550 Cannot delete file");
            continue;
        }
        if (cmd == "RMD" || cmd == "XRMD") {
            std::wstring local;
            ShareItem si;
            if (!FtpResolvePath(cfg, JoinVPath(cwd, DecodeFtpArg(arg)), local, &si)) { FtpSend(cli, "550 Not found"); continue; }
            if (si.read_only) { FtpSend(cli, "550 Permission denied (read-only share)"); continue; }
            FtpSend(cli, RemoveDirectoryW(local.c_str()) ? "250 Directory removed" : "550 Cannot remove directory");
            continue;
        }
        if (cmd == "RNFR") {
            std::wstring local;
            ShareItem si;
            if (!FtpResolvePath(cfg, JoinVPath(cwd, DecodeFtpArg(arg)), local, &si) || si.read_only) {
                FtpSend(cli, "550 Permission denied or not found");
                continue;
            }
            rename_from_local = local;
            FtpSend(cli, "350 Ready for RNTO");
            continue;
        }
        if (cmd == "RNTO") {
            std::wstring local;
            ShareItem si;
            if (rename_from_local.empty() || !FtpResolvePath(cfg, JoinVPath(cwd, DecodeFtpArg(arg)), local, &si) || si.read_only) {
                rename_from_local.clear();
                FtpSend(cli, "550 Rename failed");
                continue;
            }
            const bool ok = MoveFileExW(rename_from_local.c_str(), local.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
            rename_from_local.clear();
            FtpSend(cli, ok ? "250 Renamed" : "550 Rename failed");
            continue;
        }
        if (cmd == "MDTM") {
            std::wstring local;
            WIN32_FILE_ATTRIBUTE_DATA fad{};
            if (FtpResolvePath(cfg, JoinVPath(cwd, DecodeFtpArg(arg)), local) &&
                GetFileAttributesExW(local.c_str(), GetFileExInfoStandard, &fad)) {
                SYSTEMTIME st{};
                FileTimeToSystemTime(&fad.ftLastWriteTime, &st);
                char tbuf[32]{};
                std::snprintf(tbuf, sizeof(tbuf), "213 %04u%02u%02u%02u%02u%02u",
                              st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
                FtpSend(cli, tbuf);
            } else {
                FtpSend(cli, "550 Not found");
            }
            continue;
        }
        FtpSend(cli, "502 Command not implemented");
    }
    if (pasv_listen != INVALID_SOCKET) closesocket(pasv_listen);
    closesocket(cli);
}

void FtpAcceptLoop() {
    while (g_ftp_running.load()) {
        SOCKET ls = INVALID_SOCKET;
        { std::lock_guard<std::mutex> lock(g_ftp_mu); ls = g_ftp_listen; }
        if (ls == INVALID_SOCKET) break;
        fd_set rfds{};
        FD_ZERO(&rfds);
        FD_SET(ls, &rfds);
        timeval tv{0, 250000};
        if (select(0, &rfds, nullptr, nullptr, &tv) <= 0) continue;
        SOCKET cli = accept(ls, nullptr, nullptr);
        if (cli != INVALID_SOCKET) std::thread(HandleFtpClient, cli).detach();
    }
}

} // namespace

void StopFtpServer() {
    g_ftp_running.store(false);
    {
        std::lock_guard<std::mutex> lock(g_ftp_mu);
        if (g_ftp_listen != INVALID_SOCKET) { closesocket(g_ftp_listen); g_ftp_listen = INVALID_SOCKET; }
        g_ftp_port = 0;
    }
    if (g_ftp_thread.joinable()) g_ftp_thread.join();
}

void StartOrUpdateFtpServer(const ShareConfig& cfg) {
    if (!cfg.enabled || !cfg.enable_ftp) { StopFtpServer(); return; }
    bool need_rebind = false;
    {
        std::lock_guard<std::mutex> lock(g_ftp_mu);
        need_rebind = (!g_ftp_running.load() || g_ftp_port != cfg.ftp_port);
        if (!need_rebind) g_ftp_cfg = cfg;
    }
    if (!need_rebind) return;
    StopFtpServer();
    SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (ls == INVALID_SOCKET) return;
    BOOL reuse = TRUE;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(cfg.ftp_port);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(ls, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0 || listen(ls, SOMAXCONN) != 0) {
        closesocket(ls);
        return;
    }
    {
        std::lock_guard<std::mutex> lock(g_ftp_mu);
        g_ftp_cfg = cfg;
        g_ftp_listen = ls;
        g_ftp_port = cfg.ftp_port;
        g_ftp_running.store(true);
    }
    g_ftp_thread = std::thread(FtpAcceptLoop);
}

} // namespace blink::remote::detail

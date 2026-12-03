#pragma once

#include "Blink/Remote/RemoteClient.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <shlobj.h>

#include <libssh2.h>
#include <libssh2_sftp.h>

#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>
#include <string>

namespace blink::remote::detail {

inline bool EnsureNetStackInit() {
    static std::once_flag once;
    static bool ok = false;
    std::call_once(once, []() {
        WSADATA wsa{};
        if (WSAStartup(MAKEWORD(2, 2), &wsa) == 0 && libssh2_init(0) == 0) {
            ok = true;
        }
    });
    return ok;
}

inline std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                                      nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}

inline std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

inline std::string Base64Encode(const std::string& in) {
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

inline std::wstring UrlEncodePath(const std::wstring& path) {
    const std::string utf8 = WideToUtf8(path);
    static constexpr wchar_t kHex[] = L"0123456789ABCDEF";
    std::wstring out;
    out.reserve(utf8.size() * 2);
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

inline SOCKET ConnectTcpWithTimeout(const std::string& host, uint16_t port, int timeout_ms) {
    if (!EnsureNetStackInit()) return INVALID_SOCKET;
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;

    addrinfo* res = nullptr;
    const std::string port_str = std::to_string(port == 0 ? 22 : port);
    if (getaddrinfo(host.c_str(), port_str.c_str(), &hints, &res) != 0 || !res) {
        return INVALID_SOCKET;
    }

    SOCKET sock = INVALID_SOCKET;
    for (addrinfo* rp = res; rp; rp = rp->ai_next) {
        SOCKET s = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (s == INVALID_SOCKET) continue;

        u_long nonblock = 1;
        ioctlsocket(s, FIONBIO, &nonblock);
        const int rc = connect(s, rp->ai_addr, static_cast<int>(rp->ai_addrlen));
        bool connected = (rc == 0);
        if (!connected && WSAGetLastError() == WSAEWOULDBLOCK) {
            fd_set wfds{};
            FD_ZERO(&wfds);
            FD_SET(s, &wfds);
            timeval tv{};
            tv.tv_sec = timeout_ms / 1000;
            tv.tv_usec = (timeout_ms % 1000) * 1000;
            if (select(0, nullptr, &wfds, nullptr, &tv) > 0) {
                int so_err = 0;
                int len = sizeof(so_err);
                if (getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&so_err), &len) == 0 && so_err == 0) {
                    connected = true;
                }
            }
        }
        if (connected) {
            nonblock = 0;
            ioctlsocket(s, FIONBIO, &nonblock);
            DWORD rw_timeout = 20000;
            setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&rw_timeout), sizeof(rw_timeout));
            setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&rw_timeout), sizeof(rw_timeout));
            BOOL keepalive = TRUE;
            setsockopt(s, SOL_SOCKET, SO_KEEPALIVE, reinterpret_cast<const char*>(&keepalive), sizeof(keepalive));
            sock = s;
            break;
        }
        closesocket(s);
    }
    freeaddrinfo(res);
    return sock;
}

inline thread_local std::string g_kbd_auth_pw;

inline void SharedKbdInteractiveCb(const char*, int, const char*, int, int num_prompts,
                                   const LIBSSH2_USERAUTH_KBDINT_PROMPT*,
                                   LIBSSH2_USERAUTH_KBDINT_RESPONSE* responses, void**) {
    for (int i = 0; i < num_prompts; ++i) {
        const size_t n = g_kbd_auth_pw.size();
        responses[i].text = static_cast<char*>(std::malloc(n + 1));
        if (responses[i].text) {
            std::memcpy(responses[i].text, g_kbd_auth_pw.c_str(), n + 1);
            responses[i].length = static_cast<unsigned int>(n);
        }
    }
}

inline bool AuthenticateSshSession(LIBSSH2_SESSION* sess, const RemoteProfile& prof) {
    const std::string user = WideToUtf8(prof.username);
    const std::string pass = WideToUtf8(prof.password);
    if (!prof.key_path.empty()) {
        const std::string kp = WideToUtf8(prof.key_path);
        if (libssh2_userauth_publickey_fromfile(
                sess, user.c_str(), nullptr, kp.c_str(),
                pass.empty() ? nullptr : pass.c_str()) == 0) {
            return true;
        }
    }
    if (!pass.empty()) {
        if (libssh2_userauth_password(sess, user.c_str(), pass.c_str()) == 0) return true;
        g_kbd_auth_pw = pass;
        const bool kbd_ok = (libssh2_userauth_keyboard_interactive(sess, user.c_str(), &SharedKbdInteractiveCb) == 0);
        g_kbd_auth_pw.clear();
        if (kbd_ok) return true;
    }
    return libssh2_userauth_authenticated(sess) != 0;
}

inline std::wstring KnownHostsFilePath() {
    wchar_t buf[MAX_PATH]{};
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, buf))) {
        std::wstring dir = std::wstring(buf) + L"\\BlinkV2";
        CreateDirectoryW(dir.c_str(), nullptr);
        return dir + L"\\known_hosts.txt";
    }
    return {};
}

inline bool VerifySshHostKey(LIBSSH2_SESSION* sess, const RemoteProfile& prof, std::wstring& err_out) {
    const char* raw_hash = libssh2_hostkey_hash(sess, LIBSSH2_HOSTKEY_HASH_SHA256);
    if (!raw_hash) {
        err_out = L"无法获取 SFTP 服务器主机密钥指纹";
        return false;
    }
    std::string b64 = Base64Encode(std::string(raw_hash, 32));
    while (!b64.empty() && b64.back() == '=') b64.pop_back();
    const std::string fp = "SHA256:" + b64;

    const uint16_t port = prof.port == 0 ? 22 : prof.port;
    const std::string host_key = WideToUtf8(prof.endpoint) + ":" + std::to_string(port);

    static std::mutex kh_mu;
    std::lock_guard<std::mutex> lock(kh_mu);

    const std::wstring kh_path = KnownHostsFilePath();
    std::map<std::string, std::string> entries;
    if (!kh_path.empty()) {
        std::ifstream in(kh_path);
        std::string line;
        while (std::getline(in, line)) {
            while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
            const size_t sp = line.find(' ');
            if (sp != std::string::npos && sp > 0) {
                entries[line.substr(0, sp)] = line.substr(sp + 1);
            }
        }
    }

    auto it = entries.find(host_key);
    if (it != entries.end() && it->second == fp) {
        return true;
    }

    // Allow non-interactive automated tests to bypass modal confirmation
    wchar_t skip_env[8]{};
    if (GetEnvironmentVariableW(L"BLINK_SKIP_HOSTKEY_PROMPT", skip_env, 8) > 0 && skip_env[0] == L'1') {
        entries[host_key] = fp;
    } else {
        const bool changed = (it != entries.end());
        std::wstring msg;
        if (changed) {
            msg = L"警告：SFTP 服务器主机密钥已变更！这可能表示中间人攻击或服务器已重装系统。\n\n"
                  L"服务器：" + prof.endpoint + L":" + std::to_wstring(port) + L"\n"
                  L"原指纹：" + Utf8ToWide(it->second) + L"\n"
                  L"新指纹：" + Utf8ToWide(fp) + L"\n\n"
                  L"是否信任新指纹并继续连接？";
        } else {
            msg = L"首次连接到此 SFTP 服务器，请确认主机密钥指纹：\n\n"
                  L"服务器：" + prof.endpoint + L":" + std::to_wstring(port) + L"\n"
                  L"指纹：" + Utf8ToWide(fp) + L"\n\n"
                  L"确认信任并保存到 known_hosts 吗？";
        }
        const UINT flags = MB_YESNO | MB_TOPMOST | (changed ? (MB_ICONWARNING | MB_DEFBUTTON2) : MB_ICONQUESTION);
        if (MessageBoxW(nullptr, msg.c_str(), L"Blink — SSH 主机密钥验证", flags) != IDYES) {
            err_out = changed ? L"已拒绝变更的 SSH 主机密钥" : L"用户取消了 SSH 主机密钥信任";
            return false;
        }
        entries[host_key] = fp;
    }

    if (!kh_path.empty()) {
        std::ofstream out(kh_path, std::ios::trunc);
        for (const auto& kv : entries) {
            out << kv.first << ' ' << kv.second << '\n';
        }
    }
    return true;
}

} // namespace blink::remote::detail

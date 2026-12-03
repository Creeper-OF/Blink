#pragma once

#include "Blink/Remote/RemoteClient.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <libssh2.h>
#include <libssh2_sftp.h>

#include <cstdlib>
#include <cstring>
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

} // namespace blink::remote::detail

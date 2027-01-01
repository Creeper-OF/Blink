#include "Blink/Remote/RemoteClient.h"
#include "RemoteInternal.h"
#include "Blink/Core/Logger.h"

#include <wincred.h>
#include <winnetwk.h>
#include <shlobj.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace blink::remote {

namespace {

std::mutex g_hostkey_cb_mu;
SshHostKeyPromptCallback g_hostkey_prompt_cb;

} // namespace

void SetSshHostKeyPromptCallback(SshHostKeyPromptCallback cb) {
    std::lock_guard<std::mutex> lock(g_hostkey_cb_mu);
    g_hostkey_prompt_cb = std::move(cb);
}

namespace detail {

SshHostKeyPromptCallback GetSshHostKeyPromptCallback() {
    std::lock_guard<std::mutex> lock(g_hostkey_cb_mu);
    return g_hostkey_prompt_cb;
}

} // namespace detail

namespace {

using detail::AuthenticateSshSession;
using detail::ConnectTcpWithTimeout;
using detail::EnsureNetStackInit;
using detail::Utf8ToWide;
using detail::WideToUtf8;

std::wstring FormatUnixMtime(unsigned long mtime) {
    if (mtime == 0) return {};
    const time_t t = static_cast<time_t>(mtime);
    struct tm lt{};
    if (localtime_s(&lt, &t) != 0) return {};
    wchar_t buf[32]{};
    swprintf_s(buf, L"%04d-%02d-%02d %02d:%02d",
               lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday, lt.tm_hour, lt.tm_min);
    return buf;
}

struct NativeSftpSession {
    std::wstring key;
    SOCKET sock = INVALID_SOCKET;
    LIBSSH2_SESSION* session = nullptr;
    LIBSSH2_SFTP* sftp = nullptr;

    void Close() {
        if (sftp) {
            libssh2_sftp_shutdown(sftp);
            sftp = nullptr;
        }
        if (session) {
            libssh2_session_disconnect(session, "Blink v2 closing");
            libssh2_session_free(session);
            session = nullptr;
        }
        if (sock != INVALID_SOCKET) {
            closesocket(sock);
            sock = INVALID_SOCKET;
        }
        key.clear();
    }

    bool Connected() const {
        return sock != INVALID_SOCKET && session != nullptr && sftp != nullptr;
    }

    ~NativeSftpSession() { Close(); }
};

// Primary interactive control session (dedicated to fast SftpList / MakeDir / Rename / Delete / Upload)
std::mutex g_sftp_mu;
NativeSftpSession g_sftp;

// Adaptive 4-Lane (LAN) / 2-Lane (WAN) Parallel Read-Only SFTP Pool
constexpr size_t kSftpReadPoolSize = 4;
constexpr size_t kSftpWanReadPoolSize = 2;
struct PooledSftpReadSlot {
    std::mutex mu;
    std::atomic<uint64_t> active_key_hash{0};
    NativeSftpSession sess;
};
std::array<PooledSftpReadSlot, kSftpReadPoolSize> g_sftp_read_pool;
std::atomic<size_t> g_sftp_pool_rr{0};
std::array<std::mutex, 16> g_wan_handshake_stripes;

std::wstring SessionKey(const RemoteProfile& prof) {
    const uint16_t port = prof.port == 0 ? 22 : prof.port;
    const size_t pw_tag = std::hash<std::wstring>{}(prof.password);
    return prof.endpoint + L":" + std::to_wstring(port) + L"|" + prof.username + L"|" +
           prof.key_path + L"|" + std::to_wstring(pw_tag);
}

uint64_t HashSessionKey64(const std::wstring& skey) noexcept {
    uint64_t h = 14695981039346656037ULL;
    for (wchar_t ch : skey) {
        h ^= static_cast<uint64_t>(ch);
        h *= 1099511628211ULL;
    }
    return h == 0 ? 1ULL : h;
}

bool OpenNamedSftpSessionLocked(NativeSftpSession& target_sess,
                                std::unique_lock<std::mutex>& slot_lock,
                                std::atomic<uint64_t>* opt_key_hash,
                                const RemoteProfile& prof,
                                std::wstring& err_out,
                                bool& out_disconnected,
                                bool& out_auth_failed) {
    out_disconnected = false;
    out_auth_failed = false;
    if (!IsSafeSshToken(prof.endpoint) || (!prof.username.empty() && !IsSafeSshToken(prof.username))) {
        err_out = L"SFTP 主机名或用户名包含不安全字符";
        return false;
    }
    if (!EnsureNetStackInit()) {
        err_out = L"Winsock / libssh2 初始化失败";
        out_disconnected = true;
        return false;
    }

    const std::wstring skey = SessionKey(prof);
    const uint64_t khash = HashSessionKey64(skey);
    if (target_sess.key == skey && target_sess.Connected()) {
        if (opt_key_hash) opt_key_hash->store(khash, std::memory_order_relaxed);
        return true;
    }
    target_sess.Close();
    if (opt_key_hash) opt_key_hash->store(0, std::memory_order_relaxed);

    const bool is_lan = detail::IsPrivateLanOrLoopbackHost(prof.endpoint);
    // Serialize cold-start TCP + SSH KEX + Auth + sftp_init per WAN SessionKey stripe
    // (strict lock hierarchy: slot_lock -> hs_lock; zero lock contention once Connected()!).
    std::unique_lock<std::mutex> hs_lock(
        g_wan_handshake_stripes[khash % g_wan_handshake_stripes.size()],
        std::defer_lock);
    if (!is_lan) {
        hs_lock.lock();
    }

    const std::string host_utf8 = WideToUtf8(prof.endpoint);
    const uint16_t port = prof.port == 0 ? 22 : prof.port;
    const ULONGLONG t_conn = GetTickCount64();
    core::SetLastRemoteOp(L"SFTP TCP connect " + prof.endpoint + L":" + std::to_wstring(port));
    core::LogLine(L"SFTP", L"-> ConnectTcp " + prof.endpoint + L":" + std::to_wstring(port));
    SOCKET sock = ConnectTcpWithTimeout(host_utf8, port, is_lan ? 4000 : 10000);
    core::LogLine(L"SFTP", L"<- ConnectTcp " + std::wstring(sock != INVALID_SOCKET ? L"OK" : L"FAIL") +
                           L" (" + std::to_wstring(GetTickCount64() - t_conn) + L"ms)");
    if (sock == INVALID_SOCKET) {
        err_out = L"无法连接到 SFTP 服务器 (" + prof.endpoint + L":" + std::to_wstring(port) + L")";
        out_disconnected = true;
        return false;
    }

    LIBSSH2_SESSION* sess = libssh2_session_init();
    if (!sess) {
        closesocket(sock);
        err_out = L"创建 SSH 会话失败";
        out_disconnected = true;
        return false;
    }
    libssh2_session_set_blocking(sess, 1);
    libssh2_session_set_timeout(sess, is_lan ? 15000 : 30000);

    const ULONGLONG t_hs = GetTickCount64();
    core::SetLastRemoteOp(L"SFTP SSH handshake " + prof.endpoint);
    const int hs_rc = libssh2_session_handshake(sess, static_cast<libssh2_socket_t>(sock));
    core::LogLine(L"SFTP", L"<- SSH handshake rc=" + std::to_wstring(hs_rc) +
                           L" (" + std::to_wstring(GetTickCount64() - t_hs) + L"ms)");
    if (hs_rc != 0) {
        char* msg = nullptr;
        libssh2_session_last_error(sess, &msg, nullptr, 0);
        err_out = msg ? (L"SSH 握手失败：" + Utf8ToWide(msg)) : L"SSH 握手失败";
        libssh2_session_free(sess);
        closesocket(sock);
        out_disconnected = true;
        return false;
    }

    if (hs_lock.owns_lock()) hs_lock.unlock();
    slot_lock.unlock();
    const bool hk_ok = detail::VerifySshHostKey(sess, prof, err_out);
    slot_lock.lock();
    if (!is_lan) hs_lock.lock();

    if (!hk_ok) {
        libssh2_session_disconnect(sess, "Host key rejected");
        libssh2_session_free(sess);
        closesocket(sock);
        out_disconnected = false;
        return false;
    }

    if (target_sess.key == skey && target_sess.Connected()) {
        libssh2_session_disconnect(sess, "Duplicate session");
        libssh2_session_free(sess);
        closesocket(sock);
        if (opt_key_hash) opt_key_hash->store(khash, std::memory_order_relaxed);
        return true;
    }
    target_sess.Close();

    if (!AuthenticateSshSession(sess, prof)) {
        err_out = L"SFTP 身份认证失败（请检查用户名、密码或 SSH 私钥）";
        out_auth_failed = true;
        libssh2_session_disconnect(sess, "Auth failed");
        libssh2_session_free(sess);
        closesocket(sock);
        return false;
    }

    const ULONGLONG t_si = GetTickCount64();
    core::SetLastRemoteOp(L"SFTP init " + prof.endpoint);
    LIBSSH2_SFTP* sftp = libssh2_sftp_init(sess);
    core::LogLine(L"SFTP", L"<- SFTP init " + std::wstring(sftp ? L"OK" : L"FAIL") +
                           L" (" + std::to_wstring(GetTickCount64() - t_si) + L"ms)");
    if (!sftp) {
        err_out = L"初始化 SFTP 子系统失败";
        libssh2_session_disconnect(sess, "SFTP init failed");
        libssh2_session_free(sess);
        closesocket(sock);
        out_disconnected = true;
        return false;
    }

    target_sess.key = skey;
    target_sess.sock = sock;
    target_sess.session = sess;
    target_sess.sftp = sftp;
    if (opt_key_hash) opt_key_hash->store(khash, std::memory_order_relaxed);
    return true;
}

bool EnsureSftpSessionLocked(std::unique_lock<std::mutex>& sftp_lock,
                             const RemoteProfile& prof,
                             std::wstring& err_out,
                             bool& out_disconnected,
                             bool& out_auth_failed) {
    return OpenNamedSftpSessionLocked(g_sftp, sftp_lock, nullptr, prof, err_out, out_disconnected, out_auth_failed);
}

PooledSftpReadSlot& AcquirePooledReadSlot(const RemoteProfile& prof, std::unique_lock<std::mutex>& out_lock) {
    const uint64_t want_hash = HashSessionKey64(SessionKey(prof));
    const size_t lane_limit = detail::IsPrivateLanOrLoopbackHost(prof.endpoint)
        ? kSftpReadPoolSize
        : kSftpWanReadPoolSize;

    // 1. Prefer an idle slot within [0, lane_limit) already warm-connected to this exact SFTP profile
    for (size_t i = 0; i < lane_limit; ++i) {
        auto& slot = g_sftp_read_pool[i];
        if (slot.active_key_hash.load(std::memory_order_relaxed) == want_hash) {
            std::unique_lock<std::mutex> try_lk(slot.mu, std::try_to_lock);
            if (try_lk.owns_lock()) {
                out_lock = std::move(try_lk);
                return slot;
            }
        }
    }

    // 2. Otherwise claim any idle slot within [0, lane_limit) immediately without waiting
    for (size_t i = 0; i < lane_limit; ++i) {
        auto& slot = g_sftp_read_pool[i];
        std::unique_lock<std::mutex> try_lk(slot.mu, std::try_to_lock);
        if (try_lk.owns_lock()) {
            out_lock = std::move(try_lk);
            return slot;
        }
    }

    // 3. All permitted read lanes active: round-robin evenly across [0, lane_limit)
    const size_t idx = g_sftp_pool_rr.fetch_add(1, std::memory_order_relaxed) % lane_limit;
    auto& chosen = g_sftp_read_pool[idx];
    out_lock = std::unique_lock<std::mutex>(chosen.mu);
    return chosen;
}

// Dedicated transient SFTP connection used for cross-server bridge streaming without holding g_sftp_mu
struct TransientSftpConn {
    SOCKET sock = INVALID_SOCKET;
    LIBSSH2_SESSION* session = nullptr;
    LIBSSH2_SFTP* sftp = nullptr;

    ~TransientSftpConn() {
        if (sftp) libssh2_sftp_shutdown(sftp);
        if (session) {
            libssh2_session_disconnect(session, "Blink bridge done");
            libssh2_session_free(session);
        }
        if (sock != INVALID_SOCKET) closesocket(sock);
    }

    bool Open(const RemoteProfile& prof, std::wstring& err_out, bool& out_disc, bool& out_auth) {
        out_disc = false;
        out_auth = false;
        if (!IsSafeSshToken(prof.endpoint) || (!prof.username.empty() && !IsSafeSshToken(prof.username))) {
            err_out = L"SFTP 主机名或用户名包含不安全字符";
            return false;
        }
        if (!EnsureNetStackInit()) {
            err_out = L"Winsock / libssh2 初始化失败";
            out_disc = true;
            return false;
        }
        const uint16_t port = prof.port == 0 ? 22 : prof.port;
        sock = ConnectTcpWithTimeout(WideToUtf8(prof.endpoint), port, 5000);
        if (sock == INVALID_SOCKET) {
            err_out = L"无法连接到 SFTP 服务器";
            out_disc = true;
            return false;
        }
        session = libssh2_session_init();
        if (!session) {
            err_out = L"创建 SSH 会话失败";
            out_disc = true;
            return false;
        }
        libssh2_session_set_blocking(session, 1);
        libssh2_session_set_timeout(session, 15000);
        if (libssh2_session_handshake(session, static_cast<libssh2_socket_t>(sock)) != 0) {
            err_out = L"SSH 握手失败";
            out_disc = true;
            return false;
        }
        if (!detail::VerifySshHostKey(session, prof, err_out)) {
            return false;
        }
        if (!AuthenticateSshSession(session, prof)) {
            err_out = L"SFTP 身份认证失败";
            out_auth = true;
            return false;
        }
        sftp = libssh2_sftp_init(session);
        if (!sftp) {
            err_out = L"初始化 SFTP 子系统失败";
            out_disc = true;
            return false;
        }
        return true;
    }
};

std::wstring RemotesFilePath() {
    PWSTR local = nullptr;
    std::wstring dir = L".";
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local)) && local) {
        dir = local;
        CoTaskMemFree(local);
    }
    dir += L"\\BlinkV2";
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir + L"\\remotes.ini";
}

} // namespace

bool IsSafeSshToken(const std::wstring& token) {
    if (token.empty() || token.front() == L'-') return false;
    for (wchar_t c : token) {
        if (c <= 0x20 || c == L';' || c == L'&' || c == L'|' || c == L'`' || c == L'"' || c == L'\'') {
            return false;
        }
    }
    return true;
}

size_t EffectiveSftpReadPoolLaneLimit(const std::wstring& endpoint) {
    return detail::IsPrivateLanOrLoopbackHost(endpoint) ? kSftpReadPoolSize : kSftpWanReadPoolSize;
}

void ShutdownRemoteSessions() {
    ShutdownRemoteEditSync(true);
    ShutdownWinFspMount();
    ShutdownRemoteStreamProxy();
    detail::ShutdownWinHttpPool();
    for (auto& slot : g_sftp_read_pool) {
        std::lock_guard<std::mutex> slk(slot.mu);
        slot.active_key_hash.store(0, std::memory_order_relaxed);
        slot.sess.Close();
    }
    std::lock_guard<std::mutex> lock(g_sftp_mu);
    g_sftp.Close();
}

namespace detail {

SftpRangeStreamStatus SftpStreamRangeFromPool(
    const RemoteProfile& prof,
    const std::wstring& remote_path,
    uint64_t known_total_size,
    const std::function<bool(uint64_t resolved_total, uint64_t& out_offset, uint64_t& out_length, bool& out_head_only)>& prepare_fn,
    const std::function<bool(const char* chunk, size_t len, uint64_t chunk_file_offset)>& chunk_sink) {
    const std::string rpath_utf8 = WideToUtf8(NormalizeRemotePath(remote_path));
    std::unique_lock<std::mutex> lock;
    auto& slot = AcquirePooledReadSlot(prof, lock);

    for (int attempt = 0; attempt < 2; ++attempt) {
        std::wstring err;
        bool disc = false, auth_fail = false;
        if (!OpenNamedSftpSessionLocked(slot.sess, lock, &slot.active_key_hash, prof, err, disc, auth_fail)) {
            return SftpRangeStreamStatus::GatewayError;
        }

        LIBSSH2_SFTP_HANDLE* fh = libssh2_sftp_open(slot.sess.sftp, rpath_utf8.c_str(), LIBSSH2_FXF_READ, 0);
        if (!fh) {
            const int ssh_err = libssh2_session_last_errno(slot.sess.session);
            const unsigned long sftp_err = libssh2_sftp_last_error(slot.sess.sftp);
            if (ssh_err == LIBSSH2_ERROR_SFTP_PROTOCOL &&
                (sftp_err == LIBSSH2_FX_NO_SUCH_FILE || sftp_err == LIBSSH2_FX_PERMISSION_DENIED)) {
                return SftpRangeStreamStatus::NotFound;
            }
            slot.active_key_hash.store(0, std::memory_order_relaxed);
            slot.sess.Close();
            if (attempt == 0) continue;
            return SftpRangeStreamStatus::GatewayError;
        }

        uint64_t total = known_total_size;
        if (total == 0) {
            LIBSSH2_SFTP_ATTRIBUTES st{};
            if (libssh2_sftp_fstat(fh, &st) == 0 && (st.flags & LIBSSH2_SFTP_ATTR_SIZE)) {
                total = st.filesize;
            }
        }

        uint64_t start_off = 0;
        uint64_t read_len = 0;
        bool head_only = false;
        if (!prepare_fn(total, start_off, read_len, head_only) || head_only || read_len == 0) {
            libssh2_sftp_close(fh);
            return SftpRangeStreamStatus::Ok;
        }

        if (start_off > 0) {
            libssh2_sftp_seek64(fh, start_off);
        }

        std::vector<char> buf(131072);
        uint64_t cur_off = start_off;
        uint64_t remaining = read_len;
        while (remaining > 0) {
            const size_t want = static_cast<size_t>(std::min<uint64_t>(buf.size(), remaining));
            const ssize_t n = libssh2_sftp_read(fh, buf.data(), want);
            if (n > 0) {
                if (!chunk_sink(buf.data(), static_cast<size_t>(n), cur_off)) {
                    break; // Client closed socket (e.g. Media Foundation finished keyframe probe)
                }
                cur_off += static_cast<uint64_t>(n);
                remaining -= static_cast<uint64_t>(n);
            } else if (n == 0) {
                break;
            } else {
                slot.active_key_hash.store(0, std::memory_order_relaxed);
                libssh2_sftp_close(fh);
                slot.sess.Close();
                return SftpRangeStreamStatus::Ok;
            }
        }
        libssh2_sftp_close(fh);
        return SftpRangeStreamStatus::Ok;
    }
    return SftpRangeStreamStatus::GatewayError;
}

} // namespace detail

namespace {
RemoteOpResult SftpListImpl(const RemoteProfile& prof, const std::wstring& remote_dir, bool persist_cache);
} // namespace

RemoteOpResult SftpList(const RemoteProfile& prof, const std::wstring& remote_dir, bool /*force_refresh*/) {
    return SftpListImpl(prof, remote_dir, true);
}

namespace {
RemoteOpResult SftpListImpl(const RemoteProfile& prof, const std::wstring& remote_dir, bool persist_cache) {
    RemoteOpResult out;
    const auto t0 = std::chrono::steady_clock::now();
    const std::wstring target = NormalizeRemotePath(remote_dir);
    const ULONGLONG t_list = GetTickCount64();
    core::SetLastRemoteOp(L"SftpList " + prof.name + L":" + target);
    core::LogLine(L"SFTP", L"-> SftpList(" + prof.name + L", " + target + L")");
    const std::string target_utf8 = WideToUtf8(target);

    std::unique_lock<std::mutex> lock(g_sftp_mu);
    for (int attempt = 0; attempt < 2; ++attempt) {
        std::wstring err;
        bool disc = false;
        bool auth_fail = false;
        if (!EnsureSftpSessionLocked(lock, prof, err, disc, auth_fail)) {
            out.message = err;
            out.disconnected = disc;
            out.auth_failed = auth_fail;
            return out;
        }

        LIBSSH2_SFTP_HANDLE* dh = libssh2_sftp_opendir(g_sftp.sftp, target_utf8.c_str());
        if (!dh) {
            const int ssh_err = libssh2_session_last_errno(g_sftp.session);
            const unsigned long sftp_err = libssh2_sftp_last_error(g_sftp.sftp);
            if (ssh_err == LIBSSH2_ERROR_SFTP_PROTOCOL &&
                (sftp_err == LIBSSH2_FX_NO_SUCH_FILE || sftp_err == LIBSSH2_FX_NOT_A_DIRECTORY)) {
                out.not_found = true;
                out.status_code = static_cast<uint32_t>(sftp_err);
                out.message = L"远端目录不存在：" + target;
                RemoveCachedRemoteDir(prof, target);
                return out;
            }
            if (ssh_err == LIBSSH2_ERROR_SFTP_PROTOCOL && sftp_err == LIBSSH2_FX_PERMISSION_DENIED) {
                out.status_code = static_cast<uint32_t>(sftp_err);
                out.message = L"无权限访问远端目录：" + target;
                return out;
            }
            g_sftp.Close();
            if (attempt == 0) continue;
            out.disconnected = true;
            out.message = L"SFTP 连接已断开，无法读取目录";
            return out;
        }

        char fname[1024];
        LIBSSH2_SFTP_ATTRIBUTES attrs{};
        for (;;) {
            const int rc = libssh2_sftp_readdir_ex(dh, fname, sizeof(fname), nullptr, 0, &attrs);
            if (rc <= 0) break;
            const std::string name_utf8(fname, static_cast<size_t>(rc));
            if (name_utf8 == "." || name_utf8 == "..") continue;

            RemoteEntry e;
            e.name = Utf8ToWide(name_utf8);
            e.remote_path = (target == L"/") ? (L"/" + e.name) : (target + L"/" + e.name);
            if (attrs.flags & LIBSSH2_SFTP_ATTR_SIZE) {
                e.size_bytes = attrs.filesize;
            }
            if (attrs.flags & LIBSSH2_SFTP_ATTR_ACMODTIME) {
                e.modified_text = FormatUnixMtime(attrs.mtime);
                e.modified_ft = UnixSecondsToFileTime(attrs.mtime);
            }
            if (attrs.flags & LIBSSH2_SFTP_ATTR_PERMISSIONS) {
                e.is_directory = LIBSSH2_SFTP_S_ISDIR(attrs.permissions) != 0;
                if (LIBSSH2_SFTP_S_ISLNK(attrs.permissions)) {
                    LIBSSH2_SFTP_ATTRIBUTES st{};
                    const std::string full_utf8 = WideToUtf8(e.remote_path);
                    if (libssh2_sftp_stat(g_sftp.sftp, full_utf8.c_str(), &st) == 0 &&
                        (st.flags & LIBSSH2_SFTP_ATTR_PERMISSIONS)) {
                        e.is_directory = LIBSSH2_SFTP_S_ISDIR(st.permissions) != 0;
                        if (st.flags & LIBSSH2_SFTP_ATTR_SIZE) e.size_bytes = st.filesize;
                        if (st.flags & LIBSSH2_SFTP_ATTR_ACMODTIME) {
                            e.modified_text = FormatUnixMtime(st.mtime);
                            e.modified_ft = UnixSecondsToFileTime(st.mtime);
                        }
                    }
                }
            }
            out.entries.push_back(std::move(e));
        }
        libssh2_sftp_closedir(dh);

        out.ok = true;
        out.elapsed_ms = std::chrono::duration<double, std::milli>(
                             std::chrono::steady_clock::now() - t0).count();
        if (persist_cache) {
            SaveCachedRemoteDir(prof, target, out.entries);
        }
        core::LogLine(L"SFTP", L"<- SftpList(" + target + L") OK entries=" + std::to_wstring(out.entries.size()) +
                               L" (" + std::to_wstring(GetTickCount64() - t_list) + L"ms)");
        return out;
    }
    return out;
}
} // namespace

RemoteOpResult SftpDownload(const RemoteProfile& prof, const std::wstring& remote_path,
                            const std::wstring& local_file, RemoteProgressCallback progress,
                            bool allow_overwrite) {
    RemoteOpResult out;
    if (!allow_overwrite && GetFileAttributesW(local_file.c_str()) != INVALID_FILE_ATTRIBUTES) {
        out.message = L"本地已存在同名文件";
        return out;
    }
    const auto t0 = std::chrono::steady_clock::now();
    const std::string rpath_utf8 = WideToUtf8(NormalizeRemotePath(remote_path));

    std::unique_lock<std::mutex> lock;
    auto& slot = AcquirePooledReadSlot(prof, lock);
    std::wstring err;
    bool disc = false;
    bool auth_fail = false;
    if (!OpenNamedSftpSessionLocked(slot.sess, lock, &slot.active_key_hash, prof, err, disc, auth_fail)) {
        out.message = err;
        out.disconnected = disc;
        out.auth_failed = auth_fail;
        return out;
    }

    LIBSSH2_SFTP_HANDLE* fh = libssh2_sftp_open(slot.sess.sftp, rpath_utf8.c_str(), LIBSSH2_FXF_READ, 0);
    if (!fh) {
        const unsigned long sftp_err = libssh2_sftp_last_error(slot.sess.sftp);
        out.not_found = (sftp_err == LIBSSH2_FX_NO_SUCH_FILE);
        out.status_code = static_cast<uint32_t>(sftp_err);
        out.message = out.not_found ? L"远端文件不存在" : L"无法打开远端文件进行下载";
        return out;
    }

    LIBSSH2_SFTP_ATTRIBUTES st{};
    uint64_t total_bytes = 0;
    if (libssh2_sftp_fstat(fh, &st) == 0 && (st.flags & LIBSSH2_SFTP_ATTR_SIZE)) {
        total_bytes = st.filesize;
    }

    std::ofstream fout(local_file, std::ios::binary | std::ios::trunc);
    if (!fout) {
        libssh2_sftp_close(fh);
        out.message = L"无法创建本地缓存文件";
        return out;
    }

    std::vector<char> buf(131072);
    uint64_t done = 0;
    bool cancelled = false;
    for (;;) {
        const ssize_t n = libssh2_sftp_read(fh, buf.data(), buf.size());
        if (n > 0) {
            fout.write(buf.data(), n);
            if (!fout.good()) {
                out.message = L"写入本地文件失败";
                break;
            }
            done += static_cast<uint64_t>(n);
            if (progress && !progress(done, total_bytes)) {
                cancelled = true;
                out.message = L"下载已取消";
                break;
            }
        } else if (n == 0) {
            out.ok = true;
            out.message = L"SFTP 下载完成";
            break;
        } else {
            out.disconnected = true;
            out.message = L"SFTP 下载中断";
            slot.active_key_hash.store(0, std::memory_order_relaxed);
            libssh2_sftp_close(fh);
            fh = nullptr;
            slot.sess.Close();
            break;
        }
    }
    if (fh) libssh2_sftp_close(fh);
    fout.close();
    if (!out.ok || cancelled) {
        DeleteFileW(local_file.c_str());
    }
    out.elapsed_ms = std::chrono::duration<double, std::milli>(
                         std::chrono::steady_clock::now() - t0).count();
    return out;
}

RemoteOpResult SftpUpload(const RemoteProfile& prof, const std::wstring& local_file,
                          const std::wstring& remote_path, RemoteProgressCallback progress,
                          bool allow_overwrite) {
    RemoteOpResult out;
    const auto t0 = std::chrono::steady_clock::now();
    HANDLE hFile = CreateFileW(local_file.c_str(), GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING,
                               FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        out.message = L"无法打开待上传的本地文件";
        return out;
    }
    LARGE_INTEGER fsz_li{};
    if (!GetFileSizeEx(hFile, &fsz_li) || fsz_li.QuadPart < 0) {
        CloseHandle(hFile);
        out.message = L"无法获取待上传的本地文件大小";
        return out;
    }
    const uint64_t total_bytes = static_cast<uint64_t>(fsz_li.QuadPart);

    const std::string rpath_utf8 = WideToUtf8(NormalizeRemotePath(remote_path));
    std::unique_lock<std::mutex> lock(g_sftp_mu);
    std::wstring err;
    bool disc = false;
    bool auth_fail = false;
    if (!EnsureSftpSessionLocked(lock, prof, err, disc, auth_fail)) {
        CloseHandle(hFile);
        out.message = err;
        out.disconnected = disc;
        out.auth_failed = auth_fail;
        return out;
    }

    const unsigned long sftp_wflags = LIBSSH2_FXF_WRITE | LIBSSH2_FXF_CREAT |
                                      (allow_overwrite ? LIBSSH2_FXF_TRUNC : LIBSSH2_FXF_EXCL);
    LIBSSH2_SFTP_HANDLE* fh = libssh2_sftp_open(
        g_sftp.sftp, rpath_utf8.c_str(),
        sftp_wflags,
        LIBSSH2_SFTP_S_IRUSR | LIBSSH2_SFTP_S_IWUSR | LIBSSH2_SFTP_S_IRGRP | LIBSSH2_SFTP_S_IROTH);
    if (!fh) {
        CloseHandle(hFile);
        out.status_code = static_cast<uint32_t>(libssh2_sftp_last_error(g_sftp.sftp));
        out.message = (!allow_overwrite && out.status_code == LIBSSH2_FX_FILE_ALREADY_EXISTS)
            ? L"远端已存在同名文件"
            : L"无法在远端创建目标文件";
        return out;
    }

    std::vector<char> buf(65536);
    uint64_t done = 0;
    bool write_ok = true;
    for (;;) {
        DWORD got = 0;
        if (!ReadFile(hFile, buf.data(), static_cast<DWORD>(buf.size()), &got, nullptr)) {
            write_ok = false;
            out.message = L"读取待上传本地文件失败";
            break;
        }
        if (got == 0) break;
        const char* p = buf.data();
        size_t rem = static_cast<size_t>(got);
        while (rem > 0) {
            const ssize_t w = libssh2_sftp_write(fh, p, rem);
            if (w <= 0) {
                write_ok = false;
                out.disconnected = true;
                out.message = L"SFTP 上传中断";
                libssh2_sftp_close(fh);
                fh = nullptr;
                g_sftp.Close();
                break;
            }
            p += w;
            rem -= static_cast<size_t>(w);
            done += static_cast<uint64_t>(w);
        }
        if (!write_ok) break;
        if (progress && !progress(done, total_bytes)) {
            write_ok = false;
            out.message = L"上传已取消";
            break;
        }
    }
    CloseHandle(hFile);
    if (fh) libssh2_sftp_close(fh);
    out.ok = write_ok;
    if (out.ok) out.message = L"SFTP 上传完成";
    out.elapsed_ms = std::chrono::duration<double, std::milli>(
                         std::chrono::steady_clock::now() - t0).count();
    return out;
}

RemoteOpResult SftpMakeDir(const RemoteProfile& prof, const std::wstring& remote_dir) {
    RemoteOpResult out;
    const std::string rpath_utf8 = WideToUtf8(NormalizeRemotePath(remote_dir));
    std::unique_lock<std::mutex> lock(g_sftp_mu);
    std::wstring err;
    bool disc = false;
    bool auth_fail = false;
    if (!EnsureSftpSessionLocked(lock, prof, err, disc, auth_fail)) {
        out.message = err;
        out.disconnected = disc;
        out.auth_failed = auth_fail;
        return out;
    }
    const int rc = libssh2_sftp_mkdir(g_sftp.sftp, rpath_utf8.c_str(),
                                      LIBSSH2_SFTP_S_IRWXU | LIBSSH2_SFTP_S_IRGRP | LIBSSH2_SFTP_S_IXGRP |
                                      LIBSSH2_SFTP_S_IROTH | LIBSSH2_SFTP_S_IXOTH);
    out.ok = (rc == 0);
    out.status_code = out.ok ? 0u : static_cast<uint32_t>(libssh2_sftp_last_error(g_sftp.sftp));
    out.message = out.ok ? L"SFTP 目录已创建" : L"创建远端目录失败";
    return out;
}

RemoteOpResult SftpDelete(const RemoteProfile& prof, const std::wstring& remote_path, bool is_dir) {
    RemoteOpResult out;
    const std::string rpath_utf8 = WideToUtf8(NormalizeRemotePath(remote_path));
    std::unique_lock<std::mutex> lock(g_sftp_mu);
    std::wstring err;
    bool disc = false;
    bool auth_fail = false;
    if (!EnsureSftpSessionLocked(lock, prof, err, disc, auth_fail)) {
        out.message = err;
        out.disconnected = disc;
        out.auth_failed = auth_fail;
        return out;
    }
    const int rc = is_dir ? libssh2_sftp_rmdir(g_sftp.sftp, rpath_utf8.c_str())
                          : libssh2_sftp_unlink(g_sftp.sftp, rpath_utf8.c_str());
    out.ok = (rc == 0);
    out.status_code = out.ok ? 0u : static_cast<uint32_t>(libssh2_sftp_last_error(g_sftp.sftp));
    out.message = out.ok ? L"SFTP 已删除" : L"删除远端项失败";
    return out;
}

RemoteOpResult SftpRename(const RemoteProfile& prof, const std::wstring& src_remote_path,
                          const std::wstring& dst_remote_path, bool allow_overwrite) {
    RemoteOpResult out;
    const std::string src_utf8 = WideToUtf8(NormalizeRemotePath(src_remote_path));
    const std::string dst_utf8 = WideToUtf8(NormalizeRemotePath(dst_remote_path));
    std::unique_lock<std::mutex> lock(g_sftp_mu);
    std::wstring err;
    bool disc = false;
    bool auth_fail = false;
    if (!EnsureSftpSessionLocked(lock, prof, err, disc, auth_fail)) {
        out.message = err;
        out.disconnected = disc;
        out.auth_failed = auth_fail;
        return out;
    }
    const long flags = allow_overwrite
        ? (LIBSSH2_SFTP_RENAME_OVERWRITE | LIBSSH2_SFTP_RENAME_ATOMIC | LIBSSH2_SFTP_RENAME_NATIVE)
        : 0L;
    int rc = libssh2_sftp_rename_ex(g_sftp.sftp,
                                    src_utf8.c_str(), static_cast<unsigned int>(src_utf8.size()),
                                    dst_utf8.c_str(), static_cast<unsigned int>(dst_utf8.size()),
                                    flags);
    if (rc != 0 && allow_overwrite && src_utf8 != dst_utf8) {
        LIBSSH2_SFTP_ATTRIBUTES src_st{}, dst_st{};
        if (libssh2_sftp_lstat(g_sftp.sftp, src_utf8.c_str(), &src_st) == 0 &&
            libssh2_sftp_lstat(g_sftp.sftp, dst_utf8.c_str(), &dst_st) == 0 &&
            !((dst_st.flags & LIBSSH2_SFTP_ATTR_PERMISSIONS) && LIBSSH2_SFTP_S_ISDIR(dst_st.permissions))) {
            const std::string bak_utf8 = dst_utf8 + ".~blink_bak_" + std::to_string(GetTickCount64());
            if (libssh2_sftp_rename_ex(g_sftp.sftp,
                                       dst_utf8.c_str(), static_cast<unsigned int>(dst_utf8.size()),
                                       bak_utf8.c_str(), static_cast<unsigned int>(bak_utf8.size()),
                                       0L) == 0) {
                rc = libssh2_sftp_rename_ex(g_sftp.sftp,
                                            src_utf8.c_str(), static_cast<unsigned int>(src_utf8.size()),
                                            dst_utf8.c_str(), static_cast<unsigned int>(dst_utf8.size()),
                                            0L);
                if (rc == 0) {
                    libssh2_sftp_unlink(g_sftp.sftp, bak_utf8.c_str());
                } else {
                    libssh2_sftp_rename_ex(g_sftp.sftp,
                                           bak_utf8.c_str(), static_cast<unsigned int>(bak_utf8.size()),
                                           dst_utf8.c_str(), static_cast<unsigned int>(dst_utf8.size()),
                                           0L);
                }
            }
        }
    }
    out.ok = (rc == 0);
    out.status_code = out.ok ? 0u : static_cast<uint32_t>(libssh2_sftp_last_error(g_sftp.sftp));
    out.message = out.ok ? L"SFTP 重命名/移动完成" : L"远端重命名/移动失败（目标可能已存在或无权限）";
    return out;
}

namespace {

size_t ComputeAntiOvershootSftpChunk(size_t rem_to_cap, bool cap_is_file_eof) noexcept {
    if (rem_to_cap == 0) return 0;
    if (cap_is_file_eof) {
        if (rem_to_cap >= 524288) return 131072;
        return std::min<size_t>(131072, std::max<size_t>(1, (rem_to_cap + 3) / 4));
    }
    // Strict prefix probe (file continues past cap): keep libssh2's 4x read-ahead + 1 chunk <= rem_to_cap
    if (rem_to_cap >= 25) return std::min<size_t>(26214, rem_to_cap / 5);
    return 1;
}

} // namespace

RemotePartialReadResult RemoteReadHeaderBytes(const RemoteProfile& prof,
                                              const std::wstring& remote_path,
                                              size_t max_bytes,
                                              uint64_t known_file_size) {
    if (prof.protocol == RemoteProtocol::WebDav) {
        return detail::WebDavReadHeaderBytes(prof, remote_path, max_bytes, known_file_size);
    }

    RemotePartialReadResult out;
    const size_t cap = std::clamp<size_t>(max_bytes, 1, 16ULL * 1024ULL * 1024ULL);
    const std::string rpath_utf8 = WideToUtf8(NormalizeRemotePath(remote_path));

    std::unique_lock<std::mutex> lock;
    auto& slot = AcquirePooledReadSlot(prof, lock);

    for (int attempt = 0; attempt < 2; ++attempt) {
        std::wstring err;
        bool disc = false, auth_fail = false;
        if (!OpenNamedSftpSessionLocked(slot.sess, lock, &slot.active_key_hash, prof, err, disc, auth_fail)) {
            out.disconnected = disc;
            out.auth_failed = auth_fail;
            return out;
        }

        LIBSSH2_SFTP_HANDLE* fh = libssh2_sftp_open(slot.sess.sftp, rpath_utf8.c_str(), LIBSSH2_FXF_READ, 0);
        if (!fh) {
            const int ssh_err = libssh2_session_last_errno(slot.sess.session);
            const unsigned long sftp_err = libssh2_sftp_last_error(slot.sess.sftp);
            if (ssh_err == LIBSSH2_ERROR_SFTP_PROTOCOL &&
                (sftp_err == LIBSSH2_FX_NO_SUCH_FILE || sftp_err == LIBSSH2_FX_PERMISSION_DENIED)) {
                out.not_found = (sftp_err == LIBSSH2_FX_NO_SUCH_FILE);
                out.status_code = static_cast<uint32_t>(sftp_err);
                return out;
            }
            slot.active_key_hash.store(0, std::memory_order_relaxed);
            slot.sess.Close();
            if (attempt == 0) continue;
            out.disconnected = true;
            return out;
        }

        LIBSSH2_SFTP_ATTRIBUTES st{};
        bool has_size = false;
        if (libssh2_sftp_fstat(fh, &st) == 0 && (st.flags & LIBSSH2_SFTP_ATTR_SIZE)) {
            out.total_file_size = st.filesize;
            has_size = true;
        } else if (known_file_size > 0) {
            out.total_file_size = known_file_size;
        }

        const bool have_exact_eof = has_size || (known_file_size > 0);
        const size_t eff_cap = have_exact_eof
            ? static_cast<size_t>(std::min<uint64_t>(out.total_file_size, cap))
            : cap;
        const bool cap_reaches_eof = have_exact_eof && (eff_cap >= out.total_file_size);

        out.bytes.clear();
        out.bytes.reserve(std::min<size_t>(eff_cap, 131072));

        std::vector<char> buf(std::max<size_t>(1, std::min<size_t>(eff_cap, 131072)));
        bool eof_reached = (has_size && out.total_file_size == 0);
        bool read_err = false;
        while (out.bytes.size() < eff_cap) {
            const size_t rem = eff_cap - out.bytes.size();
            const size_t want = std::min<size_t>(buf.size(), ComputeAntiOvershootSftpChunk(rem, cap_reaches_eof));
            const ssize_t n = libssh2_sftp_read(fh, buf.data(), want);
            if (n > 0) {
                out.bytes.append(buf.data(), static_cast<size_t>(n));
            } else if (n == 0) {
                eof_reached = true;
                break;
            } else {
                read_err = true;
                break;
            }
        }

        if (read_err) {
            slot.active_key_hash.store(0, std::memory_order_relaxed);
            libssh2_sftp_close(fh);
            slot.sess.Close();
            if (attempt == 0) continue;
            out.bytes.clear();
            out.disconnected = true;
            return out;
        }

        libssh2_sftp_close(fh);
        out.ok = true;
        if (has_size) {
            out.is_complete_file = (out.bytes.size() >= out.total_file_size);
        } else {
            out.is_complete_file = (eof_reached && out.bytes.size() < cap);
            if (out.is_complete_file) out.total_file_size = out.bytes.size();
        }
        return out;
    }
    return out;
}

RemoteHeaderOrFullResult RemoteReadHeaderOrResumeFull(
    const RemoteProfile& prof,
    const std::wstring& remote_path,
    size_t header_bytes,
    uint64_t max_full_bytes,
    uint64_t known_file_size,
    const RemoteHeaderInspectCallback& should_resume_full,
    RemoteProgressCallback progress) {
    if (prof.protocol == RemoteProtocol::WebDav) {
        return detail::WebDavReadHeaderOrResumeFull(
            prof, remote_path, header_bytes, max_full_bytes, known_file_size, should_resume_full, std::move(progress));
    }

    RemoteHeaderOrFullResult res;
    if (progress && !progress(0, known_file_size)) {
        res.cancelled = true;
        return res;
    }
    const size_t cap = std::clamp<size_t>(header_bytes, 1, 16ULL * 1024ULL * 1024ULL);
    const std::string rpath_utf8 = WideToUtf8(NormalizeRemotePath(remote_path));

    std::unique_lock<std::mutex> lock;
    auto& slot = AcquirePooledReadSlot(prof, lock);

    for (int attempt = 0; attempt < 2; ++attempt) {
        res.bytes.clear();
        std::wstring err;
        bool disc = false, auth_fail = false;
        if (!OpenNamedSftpSessionLocked(slot.sess, lock, &slot.active_key_hash, prof, err, disc, auth_fail)) {
            res.disconnected = disc;
            res.auth_failed = auth_fail;
            return res;
        }

        LIBSSH2_SFTP_HANDLE* fh = libssh2_sftp_open(slot.sess.sftp, rpath_utf8.c_str(), LIBSSH2_FXF_READ, 0);
        if (!fh) {
            const int ssh_err = libssh2_session_last_errno(slot.sess.session);
            const unsigned long sftp_err = libssh2_sftp_last_error(slot.sess.sftp);
            if (ssh_err == LIBSSH2_ERROR_SFTP_PROTOCOL &&
                (sftp_err == LIBSSH2_FX_NO_SUCH_FILE || sftp_err == LIBSSH2_FX_PERMISSION_DENIED)) {
                res.not_found = (sftp_err == LIBSSH2_FX_NO_SUCH_FILE);
                res.status_code = static_cast<uint32_t>(sftp_err);
                return res;
            }
            slot.active_key_hash.store(0, std::memory_order_relaxed);
            slot.sess.Close();
            if (attempt == 0) continue;
            res.disconnected = true;
            return res;
        }

        LIBSSH2_SFTP_ATTRIBUTES st{};
        bool has_size = false;
        if (libssh2_sftp_fstat(fh, &st) == 0 && (st.flags & LIBSSH2_SFTP_ATTR_SIZE)) {
            res.total_file_size = st.filesize;
            has_size = true;
        } else if (known_file_size > 0) {
            res.total_file_size = known_file_size;
        }

        const bool have_exact_eof = has_size || (known_file_size > 0);
        const size_t eff_cap = have_exact_eof
            ? static_cast<size_t>(std::min<uint64_t>(res.total_file_size, cap))
            : cap;
        const bool cap_reaches_eof = have_exact_eof && (eff_cap >= res.total_file_size);

        res.bytes.reserve(std::min<size_t>(eff_cap, 131072));
        std::vector<char> buf(131072);
        bool eof_reached = (has_size && res.total_file_size == 0);
        bool read_err = false;

        while (res.bytes.size() < eff_cap) {
            const size_t rem = eff_cap - res.bytes.size();
            const size_t want = std::min<size_t>(buf.size(), ComputeAntiOvershootSftpChunk(rem, cap_reaches_eof));
            const ssize_t n = libssh2_sftp_read(fh, buf.data(), want);
            if (n > 0) {
                res.bytes.append(buf.data(), static_cast<size_t>(n));
                res.wire_bytes_transferred += static_cast<uint64_t>(n);
            } else if (n == 0) {
                eof_reached = true;
                break;
            } else {
                read_err = true;
                break;
            }
        }

        if (read_err) {
            slot.active_key_hash.store(0, std::memory_order_relaxed);
            libssh2_sftp_close(fh);
            slot.sess.Close();
            if (attempt == 0) continue;
            res.bytes.clear();
            res.disconnected = true;
            return res;
        }

        const bool head_complete = has_size
            ? (res.bytes.size() >= res.total_file_size)
            : (eof_reached && res.bytes.size() < cap);
        if (head_complete) {
            libssh2_sftp_close(fh);
            if (!has_size) res.total_file_size = res.bytes.size();
            res.is_complete_file = true;
            res.stopped_after_header = true;
            res.ok = true;
            return res;
        }

        if (progress && !progress(res.bytes.size(), res.total_file_size)) {
            libssh2_sftp_close(fh);
            res.bytes.clear();
            res.cancelled = true;
            return res;
        }

        const bool want_tail = should_resume_full && should_resume_full(res.bytes, false, res.total_file_size);
        if (!want_tail) {
            libssh2_sftp_close(fh);
            res.is_complete_file = false;
            res.stopped_after_header = true;
            res.ok = true;
            return res;
        }

        if ((have_exact_eof && res.total_file_size > max_full_bytes) || res.bytes.size() > max_full_bytes) {
            libssh2_sftp_close(fh);
            return res;
        }
        if (have_exact_eof) {
            res.bytes.reserve(static_cast<size_t>(res.total_file_size));
        }

        // Seamlessly continue reading [res.bytes.size() .. EOF) on the SAME open fh!
        bool exceeded_max = false;
        bool aborted_mid_tail = false;
        for (;;) {
            if (has_size && res.bytes.size() >= res.total_file_size) {
                eof_reached = true;
                break;
            }
            if (progress && !progress(res.bytes.size(), res.total_file_size)) {
                aborted_mid_tail = true;
                break;
            }
            const size_t want = (have_exact_eof && res.total_file_size > res.bytes.size())
                ? std::min<size_t>(buf.size(), ComputeAntiOvershootSftpChunk(
                    static_cast<size_t>(res.total_file_size - res.bytes.size()), true))
                : buf.size();
            const ssize_t n = libssh2_sftp_read(fh, buf.data(), want);
            if (n > 0) {
                res.wire_bytes_transferred += static_cast<uint64_t>(n);
                if (res.bytes.size() + static_cast<size_t>(n) > max_full_bytes) {
                    exceeded_max = true;
                    break;
                }
                res.bytes.append(buf.data(), static_cast<size_t>(n));
            } else if (n == 0) {
                eof_reached = true;
                break;
            } else {
                read_err = true;
                break;
            }
        }

        libssh2_sftp_close(fh);
        if (aborted_mid_tail) {
            res.bytes.clear();
            res.cancelled = true;
            return res;
        }
        if (read_err) {
            slot.active_key_hash.store(0, std::memory_order_relaxed);
            slot.sess.Close();
            if (attempt == 0) continue;
            res.bytes.clear();
            res.disconnected = true;
            return res;
        }
        if (exceeded_max) {
            res.bytes.clear();
            return res;
        }
        res.total_file_size = res.bytes.size();
        res.is_complete_file = true;
        res.stopped_after_header = false;
        res.ok = true;
        return res;
    }
    return res;
}

RemoteOpResult RemoteDownloadToMemory(const RemoteProfile& prof, const std::wstring& remote_path,
                                      std::string& out_bytes, uint64_t max_bytes,
                                      RemoteProgressCallback progress) {
    out_bytes.clear();
    if (prof.protocol == RemoteProtocol::WebDav) {
        return detail::WebDavDownloadStream(
            prof, remote_path,
            [&](const void* data, size_t len, uint64_t total_hint) -> bool {
                if (total_hint > max_bytes || out_bytes.size() + len > max_bytes) return false;
                if (out_bytes.empty() && total_hint > 0) {
                    out_bytes.reserve(static_cast<size_t>(std::min<uint64_t>(total_hint, max_bytes)));
                }
                out_bytes.append(static_cast<const char*>(data), len);
                if (progress && !progress(out_bytes.size(), total_hint)) return false;
                return true;
            });
    }

    RemoteOpResult out;
    const std::string rpath_utf8 = WideToUtf8(NormalizeRemotePath(remote_path));
    std::unique_lock<std::mutex> lock;
    auto& slot = AcquirePooledReadSlot(prof, lock);

    for (int attempt = 0; attempt < 2; ++attempt) {
        out_bytes.clear();
        std::wstring err;
        bool disc = false, auth_fail = false;
        if (!OpenNamedSftpSessionLocked(slot.sess, lock, &slot.active_key_hash, prof, err, disc, auth_fail)) {
            out.message = err;
            out.disconnected = disc;
            out.auth_failed = auth_fail;
            return out;
        }

        LIBSSH2_SFTP_HANDLE* fh = libssh2_sftp_open(slot.sess.sftp, rpath_utf8.c_str(), LIBSSH2_FXF_READ, 0);
        if (!fh) {
            const int ssh_err = libssh2_session_last_errno(slot.sess.session);
            const unsigned long sftp_err = libssh2_sftp_last_error(slot.sess.sftp);
            if (ssh_err == LIBSSH2_ERROR_SFTP_PROTOCOL &&
                (sftp_err == LIBSSH2_FX_NO_SUCH_FILE || sftp_err == LIBSSH2_FX_PERMISSION_DENIED)) {
                out.not_found = (sftp_err == LIBSSH2_FX_NO_SUCH_FILE);
                out.status_code = static_cast<uint32_t>(sftp_err);
                out.message = out.not_found ? L"远端文件不存在" : L"无法打开远端文件";
                return out;
            }
            slot.active_key_hash.store(0, std::memory_order_relaxed);
            slot.sess.Close();
            if (attempt == 0) continue;
            out.disconnected = true;
            out.message = L"SFTP 连接已断开";
            return out;
        }

        LIBSSH2_SFTP_ATTRIBUTES st{};
        uint64_t total_bytes = 0;
        bool has_fstat_size = false;
        if (libssh2_sftp_fstat(fh, &st) == 0 && (st.flags & LIBSSH2_SFTP_ATTR_SIZE)) {
            has_fstat_size = true;
            total_bytes = st.filesize;
            if (total_bytes > max_bytes) {
                libssh2_sftp_close(fh);
                out.message = L"文件体积超出内存快读上限";
                return out;
            }
            out_bytes.reserve(static_cast<size_t>(total_bytes));
        }

        std::vector<char> buf(131072);
        bool retry_conn = false;
        for (;;) {
            if (has_fstat_size && out_bytes.size() >= total_bytes) {
                out.ok = true;
                out.message = L"读取完成";
                break;
            }
            const size_t want = has_fstat_size
                ? std::min<size_t>(buf.size(), ComputeAntiOvershootSftpChunk(static_cast<size_t>(total_bytes - out_bytes.size()), true))
                : buf.size();
            const ssize_t n = libssh2_sftp_read(fh, buf.data(), want);
            if (n > 0) {
                if (out_bytes.size() + static_cast<size_t>(n) > max_bytes) {
                    out.message = L"文件体积超出内存快读上限";
                    break;
                }
                out_bytes.append(buf.data(), static_cast<size_t>(n));
                if (progress && !progress(out_bytes.size(), total_bytes)) {
                    out.message = L"读取已取消";
                    break;
                }
            } else if (n == 0) {
                out.ok = true;
                out.message = L"读取完成";
                break;
            } else {
                slot.active_key_hash.store(0, std::memory_order_relaxed);
                libssh2_sftp_close(fh);
                fh = nullptr;
                slot.sess.Close();
                if (attempt == 0) {
                    retry_conn = true;
                } else {
                    out.disconnected = true;
                    out.message = L"SFTP 读取中断";
                }
                break;
            }
        }
        if (fh) libssh2_sftp_close(fh);
        if (retry_conn) continue;
        if (!out.ok) out_bytes.clear();
        return out;
    }
    return out;
}

RemoteOpResult RemoteUploadBytes(const RemoteProfile& prof, const void* data, size_t len,
                                 const std::wstring& remote_path, bool allow_overwrite) {
    if (prof.protocol == RemoteProtocol::WebDav) {
        size_t offset = 0;
        const auto* bytes = static_cast<const uint8_t*>(data);
        return detail::WebDavUploadStream(
            prof, remote_path, len, true, allow_overwrite,
            [&](void* buf, size_t max_len, size_t& out_read) -> bool {
                if (offset >= len) {
                    out_read = 0;
                    return true;
                }
                const size_t take = std::min<size_t>(max_len, len - offset);
                if (take > 0 && bytes) std::memcpy(buf, bytes + offset, take);
                offset += take;
                out_read = take;
                return true;
            });
    }

    RemoteOpResult out;
    const std::string rpath_utf8 = WideToUtf8(NormalizeRemotePath(remote_path));
    std::unique_lock<std::mutex> lock(g_sftp_mu);
    std::wstring err;
    bool disc = false, auth_fail = false;
    if (!EnsureSftpSessionLocked(lock, prof, err, disc, auth_fail)) {
        out.message = err;
        out.disconnected = disc;
        out.auth_failed = auth_fail;
        return out;
    }

    unsigned long open_flags = LIBSSH2_FXF_WRITE | LIBSSH2_FXF_CREAT |
                               (allow_overwrite ? LIBSSH2_FXF_TRUNC : LIBSSH2_FXF_EXCL);
    LIBSSH2_SFTP_HANDLE* fh = libssh2_sftp_open(
        g_sftp.sftp, rpath_utf8.c_str(), open_flags,
        LIBSSH2_SFTP_S_IRUSR | LIBSSH2_SFTP_S_IWUSR | LIBSSH2_SFTP_S_IRGRP | LIBSSH2_SFTP_S_IROTH);
    if (!fh) {
        const unsigned long sftp_err = libssh2_sftp_last_error(g_sftp.sftp);
        out.status_code = static_cast<uint32_t>(sftp_err);
        out.message = (sftp_err == LIBSSH2_FX_FILE_ALREADY_EXISTS)
            ? L"远端已存在同名文件"
            : L"无法在远端创建文件";
        return out;
    }

    const char* p = static_cast<const char*>(data);
    size_t rem = len;
    bool write_ok = true;
    while (rem > 0 && p) {
        const ssize_t w = libssh2_sftp_write(fh, p, std::min<size_t>(rem, 65536));
        if (w <= 0) {
            write_ok = false;
            out.disconnected = true;
            out.message = L"SFTP 写入中断";
            libssh2_sftp_close(fh);
            fh = nullptr;
            g_sftp.Close();
            break;
        }
        p += w;
        rem -= static_cast<size_t>(w);
    }
    if (fh) libssh2_sftp_close(fh);
    out.ok = write_ok;
    if (out.ok) out.message = L"远端文件已创建";
    return out;
}

RemoteOpResult RemoteBridgeStreamCopy(const RemoteProfile& src_prof, const std::wstring& src_remote_path,
                                      const RemoteProfile& dst_prof, const std::wstring& dst_remote_path,
                                      bool allow_overwrite, RemoteProgressCallback progress) {
    const std::wstring src_norm = NormalizeRemotePath(src_remote_path);
    const std::wstring dst_norm = NormalizeRemotePath(dst_remote_path);

    // Case 1: SFTP -> SFTP (64 KB RAM pipeline; zero %TEMP% files!)
    if (src_prof.protocol == RemoteProtocol::Sftp && dst_prof.protocol == RemoteProtocol::Sftp) {
        RemoteOpResult out;
        const bool same_sftp = (SessionKey(src_prof) == SessionKey(dst_prof));
        const std::string src_u = WideToUtf8(src_norm);
        const std::string dst_u = WideToUtf8(dst_norm);

        if (same_sftp) {
            std::unique_lock<std::mutex> lock(g_sftp_mu);
            std::wstring err;
            bool disc = false, auth_fail = false;
            if (!EnsureSftpSessionLocked(lock, src_prof, err, disc, auth_fail)) {
                out.message = err;
                out.disconnected = disc;
                out.auth_failed = auth_fail;
                return out;
            }
            LIBSSH2_SFTP_ATTRIBUTES st{};
            uint64_t total_bytes = 0;
            if (libssh2_sftp_stat(g_sftp.sftp, src_u.c_str(), &st) == 0 &&
                (st.flags & LIBSSH2_SFTP_ATTR_SIZE)) {
                total_bytes = st.filesize;
            }
            LIBSSH2_SFTP_HANDLE* fh_in = libssh2_sftp_open(g_sftp.sftp, src_u.c_str(), LIBSSH2_FXF_READ, 0);
            if (!fh_in) {
                out.status_code = static_cast<uint32_t>(libssh2_sftp_last_error(g_sftp.sftp));
                out.not_found = (out.status_code == LIBSSH2_FX_NO_SUCH_FILE);
                out.message = L"无法打开源远端文件";
                return out;
            }
            const unsigned long wflags = LIBSSH2_FXF_WRITE | LIBSSH2_FXF_CREAT |
                                         (allow_overwrite ? LIBSSH2_FXF_TRUNC : LIBSSH2_FXF_EXCL);
            LIBSSH2_SFTP_HANDLE* fh_out = libssh2_sftp_open(
                g_sftp.sftp, dst_u.c_str(), wflags,
                LIBSSH2_SFTP_S_IRUSR | LIBSSH2_SFTP_S_IWUSR | LIBSSH2_SFTP_S_IRGRP | LIBSSH2_SFTP_S_IROTH);
            if (!fh_out) {
                out.status_code = static_cast<uint32_t>(libssh2_sftp_last_error(g_sftp.sftp));
                libssh2_sftp_close(fh_in);
                out.message = L"无法在远端创建目标文件";
                return out;
            }
            std::vector<char> buf(65536);
            uint64_t done = 0;
            bool ok = true;
            for (;;) {
                const ssize_t rn = libssh2_sftp_read(fh_in, buf.data(), buf.size());
                if (rn > 0) {
                    const char* p = buf.data();
                    ssize_t rem = rn;
                    while (rem > 0) {
                        const ssize_t wn = libssh2_sftp_write(fh_out, p, static_cast<size_t>(rem));
                        if (wn <= 0) {
                            ok = false;
                            out.disconnected = true;
                            out.message = L"SFTP 流式复制写入中断";
                            break;
                        }
                        p += wn;
                        rem -= wn;
                        done += static_cast<uint64_t>(wn);
                    }
                    if (!ok) break;
                    if (progress && !progress(done, total_bytes)) {
                        ok = false;
                        out.message = L"复制已取消";
                        break;
                    }
                } else if (rn == 0) {
                    break;
                } else {
                    ok = false;
                    out.disconnected = true;
                    out.message = L"SFTP 流式复制读取中断";
                    break;
                }
            }
            libssh2_sftp_close(fh_out);
            libssh2_sftp_close(fh_in);
            if (!ok && out.disconnected) g_sftp.Close();
            out.ok = ok;
            if (out.ok) out.message = L"SFTP 流式复制完成";
            return out;
        }

        // Cross-server SFTP -> SFTP via two transient SFTP sessions
        TransientSftpConn src_c, dst_c;
        if (!src_c.Open(src_prof, out.message, out.disconnected, out.auth_failed)) return out;
        if (!dst_c.Open(dst_prof, out.message, out.disconnected, out.auth_failed)) return out;

        LIBSSH2_SFTP_ATTRIBUTES st{};
        uint64_t total_bytes = 0;
        if (libssh2_sftp_stat(src_c.sftp, src_u.c_str(), &st) == 0 && (st.flags & LIBSSH2_SFTP_ATTR_SIZE)) {
            total_bytes = st.filesize;
        }
        LIBSSH2_SFTP_HANDLE* fh_in = libssh2_sftp_open(src_c.sftp, src_u.c_str(), LIBSSH2_FXF_READ, 0);
        if (!fh_in) { out.message = L"无法打开源 SFTP 文件"; return out; }
        const unsigned long wflags = LIBSSH2_FXF_WRITE | LIBSSH2_FXF_CREAT |
                                     (allow_overwrite ? LIBSSH2_FXF_TRUNC : LIBSSH2_FXF_EXCL);
        LIBSSH2_SFTP_HANDLE* fh_out = libssh2_sftp_open(
            dst_c.sftp, dst_u.c_str(), wflags,
            LIBSSH2_SFTP_S_IRUSR | LIBSSH2_SFTP_S_IWUSR | LIBSSH2_SFTP_S_IRGRP | LIBSSH2_SFTP_S_IROTH);
        if (!fh_out) {
            libssh2_sftp_close(fh_in);
            out.message = L"无法创建目标 SFTP 文件";
            return out;
        }
        std::vector<char> buf(65536);
        uint64_t done = 0;
        bool ok = true;
        for (;;) {
            const ssize_t rn = libssh2_sftp_read(fh_in, buf.data(), buf.size());
            if (rn > 0) {
                const char* p = buf.data();
                ssize_t rem = rn;
                while (rem > 0) {
                    const ssize_t wn = libssh2_sftp_write(fh_out, p, static_cast<size_t>(rem));
                    if (wn <= 0) { ok = false; out.message = L"写入目标 SFTP 中断"; break; }
                    p += wn;
                    rem -= wn;
                    done += static_cast<uint64_t>(wn);
                }
                if (!ok) break;
                if (progress && !progress(done, total_bytes)) { ok = false; out.message = L"传输已取消"; break; }
            } else if (rn == 0) {
                break;
            } else {
                ok = false;
                out.message = L"读取源 SFTP 中断";
                break;
            }
        }
        libssh2_sftp_close(fh_out);
        libssh2_sftp_close(fh_in);
        out.ok = ok;
        if (out.ok) out.message = L"跨服务器 SFTP 流式复制完成";
        return out;
    }

    // Case 2: SFTP -> WebDAV (pull 64 KB chunks from transient SFTP directly into WebDavUploadStream)
    if (src_prof.protocol == RemoteProtocol::Sftp && dst_prof.protocol == RemoteProtocol::WebDav) {
        RemoteOpResult out;
        TransientSftpConn src_c;
        if (!src_c.Open(src_prof, out.message, out.disconnected, out.auth_failed)) return out;
        const std::string src_u = WideToUtf8(src_norm);
        LIBSSH2_SFTP_ATTRIBUTES st{};
        uint64_t total_bytes = 0;
        bool has_total = false;
        if (libssh2_sftp_stat(src_c.sftp, src_u.c_str(), &st) == 0 && (st.flags & LIBSSH2_SFTP_ATTR_SIZE)) {
            total_bytes = st.filesize;
            has_total = true;
        }
        LIBSSH2_SFTP_HANDLE* fh_in = libssh2_sftp_open(src_c.sftp, src_u.c_str(), LIBSSH2_FXF_READ, 0);
        if (!fh_in) { out.message = L"无法打开源 SFTP 文件"; return out; }

        uint64_t done = 0;
        auto up_res = detail::WebDavUploadStream(
            dst_prof, dst_norm, total_bytes, has_total, allow_overwrite,
            [&](void* buf, size_t max_len, size_t& out_read) -> bool {
                const ssize_t rn = libssh2_sftp_read(fh_in, static_cast<char*>(buf), max_len);
                if (rn < 0) return false;
                out_read = static_cast<size_t>(rn);
                done += out_read;
                if (rn > 0 && progress && !progress(done, total_bytes)) return false;
                return true;
            });
        libssh2_sftp_close(fh_in);
        return up_res;
    }

    // Case 3: WebDAV -> SFTP (lazily open destination SFTP handle only after source WebDAV GET succeeds!)
    if (src_prof.protocol == RemoteProtocol::WebDav && dst_prof.protocol == RemoteProtocol::Sftp) {
        RemoteOpResult out;
        TransientSftpConn dst_c;
        if (!dst_c.Open(dst_prof, out.message, out.disconnected, out.auth_failed)) return out;
        const std::string dst_u = WideToUtf8(dst_norm);
        if (!allow_overwrite) {
            LIBSSH2_SFTP_ATTRIBUTES dst_st{};
            if (libssh2_sftp_lstat(dst_c.sftp, dst_u.c_str(), &dst_st) == 0) {
                out.status_code = LIBSSH2_FX_FILE_ALREADY_EXISTS;
                out.message = L"远端已存在同名文件";
                return out;
            }
        }
        const unsigned long wflags = LIBSSH2_FXF_WRITE | LIBSSH2_FXF_CREAT |
                                     (allow_overwrite ? LIBSSH2_FXF_TRUNC : LIBSSH2_FXF_EXCL);
        LIBSSH2_SFTP_HANDLE* fh_out = nullptr;
        std::wstring open_err;
        auto ensure_sftp_out = [&]() -> bool {
            if (fh_out) return true;
            fh_out = libssh2_sftp_open(
                dst_c.sftp, dst_u.c_str(), wflags,
                LIBSSH2_SFTP_S_IRUSR | LIBSSH2_SFTP_S_IWUSR | LIBSSH2_SFTP_S_IRGRP | LIBSSH2_SFTP_S_IROTH);
            if (!fh_out) {
                const unsigned long serr = libssh2_sftp_last_error(dst_c.sftp);
                open_err = (!allow_overwrite && serr == LIBSSH2_FX_FILE_ALREADY_EXISTS)
                    ? L"远端已存在同名文件"
                    : L"无法创建目标 SFTP 文件";
                return false;
            }
            return true;
        };

        uint64_t done = 0;
        auto dl_res = detail::WebDavDownloadStream(
            src_prof, src_norm,
            [&](const void* data, size_t len, uint64_t total_hint) -> bool {
                if (!ensure_sftp_out()) return false;
                const char* p = static_cast<const char*>(data);
                size_t rem = len;
                while (rem > 0) {
                    const ssize_t wn = libssh2_sftp_write(fh_out, p, rem);
                    if (wn <= 0) return false;
                    p += wn;
                    rem -= static_cast<size_t>(wn);
                    done += static_cast<uint64_t>(wn);
                }
                if (progress && !progress(done, total_hint)) return false;
                return true;
            });
        if (dl_res.ok && !fh_out) {
            if (!ensure_sftp_out()) {
                dl_res.ok = false;
                dl_res.message = open_err;
            }
        }
        if (fh_out) libssh2_sftp_close(fh_out);
        if (!dl_res.ok && !open_err.empty()) dl_res.message = open_err;
        return dl_res;
    }

    // Case 4: Cross-server WebDAV -> WebDAV (pull 64 KB chunks from pooled source GET into destination PUT)
    RemoteOpResult out;
    const auto src_base = ResolveWebDavEndpoint(src_prof);
    if (!src_base.ok) { out.message = L"源 WebDAV 地址无效"; return out; }
    if (!src_base.is_https && !src_prof.allow_http) { out.message = L"源 WebDAV 未开启允许 HTTP"; return out; }

    HINTERNET hConn = detail::AcquirePooledWinHttpConnect(src_base.host, src_base.port, src_base.is_https);
    if (!hConn) { out.disconnected = true; out.message = L"无法连接源 WebDAV 服务器"; return out; }

    std::wstring src_path = src_base.base_path;
    while (src_path.size() > 1 && src_path.back() == L'/') src_path.pop_back();
    src_path = (src_path == L"/") ? src_norm : (src_path + src_norm);

    HINTERNET hReq = WinHttpOpenRequest(hConn, L"GET", detail::UrlEncodePath(src_path).c_str(), nullptr,
                                        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                        src_base.is_https ? WINHTTP_FLAG_SECURE : 0);
    if (!hReq) { out.message = L"创建源 WebDAV 请求失败"; return out; }
    WinHttpSetTimeouts(hReq, 8000, 10000, 120000, 120000);
    if (src_base.is_https && src_prof.allow_self_signed) {
        DWORD sec = SECURITY_FLAG_IGNORE_UNKNOWN_CA | SECURITY_FLAG_IGNORE_CERT_CN_INVALID |
                    SECURITY_FLAG_IGNORE_CERT_DATE_INVALID;
        WinHttpSetOption(hReq, WINHTTP_OPTION_SECURITY_FLAGS, &sec, sizeof(sec));
    }
    if (!src_prof.username.empty()) {
        const std::string creds = WideToUtf8(src_prof.username) + ":" + WideToUtf8(src_prof.password);
        const std::wstring auth = L"Authorization: Basic " + Utf8ToWide(detail::Base64Encode(creds)) + L"\r\n";
        WinHttpAddRequestHeaders(hReq, auth.c_str(), static_cast<DWORD>(-1),
                                 WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
    }
    if (!WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0, nullptr, 0, 0, 0) ||
        !WinHttpReceiveResponse(hReq, nullptr)) {
        WinHttpCloseHandle(hReq);
        out.disconnected = true;
        out.message = L"读取源 WebDAV 响应失败";
        return out;
    }
    DWORD status = 0, st_sz = sizeof(status);
    WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX, &status, &st_sz, WINHTTP_NO_HEADER_INDEX);
    if (status < 200 || status >= 300) {
        WinHttpCloseHandle(hReq);
        out.status_code = status;
        out.auth_failed = (status == 401);
        out.not_found = (status == 404);
        out.message = L"源 WebDAV 返回 HTTP " + std::to_wstring(status);
        return out;
    }
    wchar_t cl_buf[64]{};
    DWORD cl_sz = sizeof(cl_buf);
    uint64_t total_bytes = 0;
    const bool has_cl = WinHttpQueryHeaders(hReq, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX,
                                            cl_buf, &cl_sz, WINHTTP_NO_HEADER_INDEX) != FALSE;
    if (has_cl) total_bytes = _wcstoui64(cl_buf, nullptr, 10);

    uint64_t done = 0;
    auto up_res = detail::WebDavUploadStream(
        dst_prof, dst_norm, total_bytes, has_cl, allow_overwrite,
        [&](void* buf, size_t max_len, size_t& out_read) -> bool {
            DWORD got = 0;
            if (!WinHttpReadData(hReq, buf, static_cast<DWORD>(max_len), &got)) return false;
            out_read = got;
            done += got;
            if (got > 0 && progress && !progress(done, total_bytes)) return false;
            return true;
        });
    WinHttpCloseHandle(hReq);
    return up_res;
}

bool SmbConnectShare(const RemoteProfile& prof, std::wstring& out_unc, std::wstring* out_err) {
    std::wstring host = prof.endpoint;
    while (!host.empty() && (host.front() == L'\\' || host.front() == L'/')) host.erase(host.begin());
    while (!host.empty() && (host.back() == L'\\' || host.back() == L'/')) host.pop_back();
    if (host.empty()) {
        if (out_err) *out_err = L"SMB 主机名或 IP 不能为空";
        return false;
    }

    std::wstring share = prof.remote_root;
    for (auto& ch : share) if (ch == L'/') ch = L'\\';
    while (!share.empty() && share.front() == L'\\') share.erase(share.begin());
    while (!share.empty() && share.back() == L'\\') share.pop_back();

    out_unc = share.empty() ? (L"\\\\" + host) : (L"\\\\" + host + L"\\" + share);

    if (!prof.username.empty() || !prof.password.empty()) {
        NETRESOURCEW nr{};
        nr.dwType = RESOURCETYPE_DISK;
        nr.lpRemoteName = const_cast<LPWSTR>(out_unc.c_str());
        const DWORD rc = WNetAddConnection2W(
            &nr,
            prof.password.empty() ? nullptr : prof.password.c_str(),
            prof.username.empty() ? nullptr : prof.username.c_str(),
            0);
        if (rc != NO_ERROR && rc != ERROR_SESSION_CREDENTIAL_CONFLICT && rc != ERROR_ALREADY_ASSIGNED) {
            if (out_err) *out_err = L"SMB 认证失败 (错误码 " + std::to_wstring(rc) + L")";
            return false;
        }
    }
    return true;
}

RemoteOpResult RemoteList(const RemoteProfile& prof, const std::wstring& remote_dir, bool force_refresh) {
    if (prof.protocol == RemoteProtocol::WebDav) {
        auto res = WebDavList(prof, remote_dir);
        if (res.ok) SaveCachedRemoteDir(prof, remote_dir, res.entries);
        else if (res.not_found) RemoveCachedRemoteDir(prof, remote_dir);
        return res;
    }
    return SftpList(prof, remote_dir, force_refresh);
}
RemoteOpResult RemoteDownload(const RemoteProfile& prof, const std::wstring& remote_path,
                              const std::wstring& local_file, RemoteProgressCallback progress,
                              bool allow_overwrite) {
    return (prof.protocol == RemoteProtocol::WebDav)
        ? WebDavDownload(prof, remote_path, local_file, allow_overwrite)
        : SftpDownload(prof, remote_path, local_file, std::move(progress), allow_overwrite);
}
RemoteOpResult RemoteUpload(const RemoteProfile& prof, const std::wstring& local_file,
                            const std::wstring& remote_path, RemoteProgressCallback progress,
                            bool allow_overwrite) {
    return (prof.protocol == RemoteProtocol::WebDav)
        ? WebDavUpload(prof, local_file, remote_path, allow_overwrite)
        : SftpUpload(prof, local_file, remote_path, std::move(progress), allow_overwrite);
}
RemoteOpResult RemoteMakeDir(const RemoteProfile& prof, const std::wstring& remote_dir) {
    return (prof.protocol == RemoteProtocol::WebDav)
        ? WebDavMakeDir(prof, remote_dir) : SftpMakeDir(prof, remote_dir);
}
RemoteOpResult RemoteDelete(const RemoteProfile& prof, const std::wstring& remote_path, bool is_dir) {
    auto res = (prof.protocol == RemoteProtocol::WebDav)
        ? WebDavDelete(prof, remote_path) : SftpDelete(prof, remote_path, is_dir);
    if (res.ok) {
        const std::wstring norm = NormalizeRemotePath(remote_path);
        if (is_dir) RemoveCachedRemoteDir(prof, norm);
        const size_t sl = norm.find_last_of(L'/');
        RemoveCachedRemoteDir(prof, (sl == std::wstring::npos || sl == 0) ? L"/" : norm.substr(0, sl));
        RemoveSavedRemoteFile(prof, norm);
    }
    return res;
}

RemoteOpResult RemoteDeleteRecursive(const RemoteProfile& prof, const std::wstring& remote_path, bool is_dir) {
    if (!is_dir || prof.protocol == RemoteProtocol::WebDav) {
        return RemoteDelete(prof, remote_path, is_dir);
    }
    const std::wstring norm = NormalizeRemotePath(remote_path);
    const auto listed = SftpListImpl(prof, norm, false);
    if (!listed.ok) return listed;
    for (const auto& entry : listed.entries) {
        const std::wstring child = (norm == L"/") ? (L"/" + entry.name) : (norm + L"/" + entry.name);
        const auto cr = RemoteDeleteRecursive(prof, child, entry.is_directory);
        if (!cr.ok) return cr;
    }
    return RemoteDelete(prof, norm, true);
}

RemoteOpResult RemoteMove(const RemoteProfile& prof, const std::wstring& src_remote_path,
                          const std::wstring& dst_remote_path, bool allow_overwrite) {
    return (prof.protocol == RemoteProtocol::WebDav)
        ? WebDavMove(prof, src_remote_path, dst_remote_path, allow_overwrite)
        : SftpRename(prof, src_remote_path, dst_remote_path, allow_overwrite);
}

RemoteOpResult RemoteCopy(const RemoteProfile& prof, const std::wstring& src_remote_path,
                          const std::wstring& dst_remote_path, bool is_dir,
                          bool allow_overwrite, RemoteProgressCallback progress) {
    if (prof.protocol == RemoteProtocol::WebDav) {
        return WebDavCopy(prof, src_remote_path, dst_remote_path, allow_overwrite);
    }
    const std::wstring src_norm = NormalizeRemotePath(src_remote_path);
    const std::wstring dst_norm = NormalizeRemotePath(dst_remote_path);
    if (is_dir) {
        auto mk = SftpMakeDir(prof, dst_norm);
        if (!mk.ok && mk.status_code != LIBSSH2_FX_FILE_ALREADY_EXISTS) {
            return mk;
        }
        const auto listed = SftpList(prof, src_norm, true);
        if (!listed.ok) return listed;
        for (const auto& entry : listed.entries) {
            const std::wstring csrc = (src_norm == L"/") ? (L"/" + entry.name) : (src_norm + L"/" + entry.name);
            const std::wstring cdst = (dst_norm == L"/") ? (L"/" + entry.name) : (dst_norm + L"/" + entry.name);
            const auto cr = RemoteCopy(prof, csrc, cdst, entry.is_directory, allow_overwrite, progress);
            if (!cr.ok) return cr;
        }
        RemoteOpResult ok_res;
        ok_res.ok = true;
        ok_res.message = L"SFTP 目录复制完成";
        return ok_res;
    }

    // Pure 64 KB RAM streaming pipeline on the active SFTP session (zero %TEMP% staging!)
    return RemoteBridgeStreamCopy(prof, src_norm, prof, dst_norm, allow_overwrite, std::move(progress));
}

std::wstring CredentialKeyForProfile(const RemoteProfile& p) {
    return L"BlinkV2:Remote:" + p.endpoint + L"|" + p.username;
}

bool SaveRemoteCredential(const std::wstring& target_key, const std::wstring& username, const std::wstring& password) {
    if (target_key.empty()) return false;
    if (password.empty()) {
        return DeleteRemoteCredential(target_key);
    }
    CREDENTIALW cred{};
    cred.Type = CRED_TYPE_GENERIC;
    cred.TargetName = const_cast<LPWSTR>(target_key.c_str());
    cred.UserName = const_cast<LPWSTR>(username.c_str());
    cred.CredentialBlobSize = static_cast<DWORD>(password.size() * sizeof(wchar_t));
    cred.CredentialBlob = reinterpret_cast<LPBYTE>(const_cast<wchar_t*>(password.data()));
    cred.Persist = CRED_PERSIST_LOCAL_MACHINE;
    return CredWriteW(&cred, 0) != FALSE;
}

std::wstring LoadRemoteCredential(const std::wstring& target_key) {
    if (target_key.empty()) return {};
    PCREDENTIALW cred = nullptr;
    if (!CredReadW(target_key.c_str(), CRED_TYPE_GENERIC, 0, &cred) || !cred) {
        return {};
    }
    std::wstring pw;
    if (cred->CredentialBlob && cred->CredentialBlobSize >= sizeof(wchar_t)) {
        pw.assign(reinterpret_cast<const wchar_t*>(cred->CredentialBlob),
                  cred->CredentialBlobSize / sizeof(wchar_t));
    }
    CredFree(cred);
    return pw;
}

bool DeleteRemoteCredential(const std::wstring& target_key) {
    if (target_key.empty()) return false;
    if (CredDeleteW(target_key.c_str(), CRED_TYPE_GENERIC, 0)) return true;
    return GetLastError() == ERROR_NOT_FOUND;
}

std::vector<RemoteProfile> LoadRemoteProfiles() {
    std::vector<RemoteProfile> list;
    std::ifstream in(RemotesFilePath(), std::ios::binary);
    if (!in) return list;

    RemoteProfile cur;
    bool in_sec = false;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        if (line.front() == '[' && line.back() == ']') {
            if (in_sec && !cur.endpoint.empty()) {
                cur.password = LoadRemoteCredential(CredentialKeyForProfile(cur));
                list.push_back(cur);
            }
            cur = RemoteProfile{};
            cur.name = Utf8ToWide(line.substr(1, line.size() - 2));
            in_sec = true;
            continue;
        }
        const size_t eq = line.find('=');
        if (!in_sec || eq == std::string::npos) continue;
        const std::string k = line.substr(0, eq);
        const std::string v = line.substr(eq + 1);
        if (k == "protocol") {
            if (v == "sftp") cur.protocol = RemoteProtocol::Sftp;
            else if (v == "smb") cur.protocol = RemoteProtocol::Smb;
            else cur.protocol = RemoteProtocol::WebDav;
        }
        else if (k == "endpoint") cur.endpoint = Utf8ToWide(v);
        else if (k == "port") { try { cur.port = static_cast<uint16_t>(std::stoi(v)); } catch (...) {} }
        else if (k == "username") cur.username = Utf8ToWide(v);
        else if (k == "key_path") cur.key_path = Utf8ToWide(v);
        else if (k == "remote_root") cur.remote_root = Utf8ToWide(v);
        else if (k == "allow_http") cur.allow_http = (v != "0");
        else if (k == "allow_self_signed") cur.allow_self_signed = (v == "1");
        else if (k == "device_id") cur.device_id = Utf8ToWide(v);
    }
    if (in_sec && !cur.endpoint.empty()) {
        cur.password = LoadRemoteCredential(CredentialKeyForProfile(cur));
        list.push_back(cur);
    }
    return list;
}

bool SaveRemoteProfiles(const std::vector<RemoteProfile>& profiles) {
    std::ofstream out(RemotesFilePath(), std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out << "# Blink v2 Remote Storage Connections (passwords stored securely in Windows Credential Manager)\n";
    for (const auto& p : profiles) {
        out << "[" << WideToUtf8(p.name.empty() ? p.endpoint : p.name) << "]\n";
        out << "protocol=" << (p.protocol == RemoteProtocol::Sftp ? "sftp"
                              : (p.protocol == RemoteProtocol::Smb ? "smb" : "webdav")) << "\n";
        out << "endpoint=" << WideToUtf8(p.endpoint) << "\n";
        out << "port=" << p.port << "\n";
        out << "username=" << WideToUtf8(p.username) << "\n";
        out << "key_path=" << WideToUtf8(p.key_path) << "\n";
        out << "remote_root=" << WideToUtf8(p.remote_root) << "\n";
        out << "allow_http=" << (p.allow_http ? 1 : 0) << "\n";
        out << "allow_self_signed=" << (p.allow_self_signed ? 1 : 0) << "\n";
        if (!p.device_id.empty()) {
            out << "device_id=" << WideToUtf8(p.device_id) << "\n";
        }
        out << "\n";
        SaveRemoteCredential(CredentialKeyForProfile(p), p.username, p.password);
    }
    return out.good();
}

} // namespace blink::remote

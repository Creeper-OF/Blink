#include "Blink/Remote/ClipboardSync.h"
#include "RemoteInternal.h"

#include <bcrypt.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace blink::remote {

namespace {
constexpr size_t kClipMaxPayloadBytes = 256 * 1024;   // 256 KB max UTF-8 / TCP frame limit
constexpr size_t kClipUdpDirectThreshold = 1400;      // <= 1400 B goes via fast UDP broadcast + unicast
constexpr size_t kClipUdpFallbackMaxBytes = 56 * 1024; // Fallback to UDP only when TCP fails & <= 56 KB
constexpr int kClipTcpConnectTimeoutMs = 2000;        // ~2s TCP connect timeout to online peers
} // namespace

std::string ComputeSha256Hex(const std::string& data) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    uint8_t digest[32]{};
    bool ok = false;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0) {
        if (BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) == 0) {
            if (BCryptHashData(hash, reinterpret_cast<PUCHAR>(const_cast<char*>(data.data())),
                               static_cast<ULONG>(data.size()), 0) == 0 &&
                BCryptFinishHash(hash, digest, sizeof(digest), 0) == 0) {
                ok = true;
            }
            BCryptDestroyHash(hash);
        }
        BCryptCloseAlgorithmProvider(alg, 0);
    }
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out(64, '0');
    if (ok) {
        for (size_t i = 0; i < 32; ++i) {
            out[i * 2] = kHex[(digest[i] >> 4) & 0xF];
            out[i * 2 + 1] = kHex[digest[i] & 0xF];
        }
    }
    return out;
}

ClipboardStormGuard::ClipboardStormGuard(std::string local_device_id)
    : local_id_(std::move(local_device_id)) {}

bool ClipboardStormGuard::ShouldBroadcastLocal(const std::string& utf8_text, uint64_t now_ms,
                                               uint64_t& out_seq, std::string& out_hash) {
    if (utf8_text.empty() || utf8_text.size() > kClipMaxPayloadBytes) return false;
    const std::string h = ComputeSha256Hex(utf8_text);
    // Layer 3: Suppress echo if this text was just applied from a remote peer or within suppression window
    if (h == last_applied_remote_hash_ || now_ms < suppress_until_ms_) {
        return false;
    }
    // Layer 3b: Deduplicate identical repeated clipboard writes
    if (h == last_sent_hash_) {
        return false;
    }
    // Layer 4: Outbound minimum cooldown (250 ms) to stop bursty clipboard managers
    if (last_broadcast_ms_ > 0 && now_ms < last_broadcast_ms_ + 250) {
        return false;
    }
    ++local_seq_;
    last_sent_hash_ = h;
    last_broadcast_ms_ = now_ms;
    out_seq = local_seq_;
    out_hash = h;
    return true;
}

bool ClipboardStormGuard::ShouldAcceptRemote(const std::string& origin_id, uint64_t seq,
                                             const std::string& content_hash, uint64_t now_ms) {
    // Layer 1: Ignore packets originating from ourselves
    if (origin_id.empty() || origin_id == local_id_) return false;
    // Layer 2: Per-origin monotonic sequence number check
    auto it = peer_last_seq_.find(origin_id);
    if (it != peer_last_seq_.end() && seq <= it->second) {
        return false;
    }
    peer_last_seq_[origin_id] = seq;
    // Layer 3: Ignore if content matches what we already have/sent
    if (content_hash.empty() || content_hash == last_sent_hash_ || content_hash == last_applied_remote_hash_) {
        return false;
    }
    last_applied_remote_hash_ = content_hash;
    last_sent_hash_ = content_hash;
    suppress_until_ms_ = now_ms + 1500; // 1.5s echo-suppression window
    return true;
}

namespace {

constexpr const char* kClipPrefix = "BLINK_CLIP_V1|";
constexpr const char* kClipHelloPrefix = "BLINK_CLIP_HELLO|";
constexpr const char* kClipHelloAckPrefix = "BLINK_CLIP_HELLO_ACK|";
constexpr uint64_t kPeerTtlMs = 20000; // Consider peer offline after 20s without heartbeat

std::mutex g_clip_mu;
std::atomic<bool> g_clip_running{false};
std::atomic<int> g_clip_active_workers{0};
std::thread g_clip_thread;
std::thread g_clip_tcp_thread;
SOCKET g_clip_sock = INVALID_SOCKET;
SOCKET g_clip_tcp_sock = INVALID_SOCKET;
ShareConfig g_clip_cfg;
uint16_t g_clip_port = 0;
RemoteClipboardCallback g_clip_cb;
std::wstring g_clip_last_err;
ClipboardStormGuard g_guard(detail::WideToUtf8(GenerateShareToken()).substr(0, 16));
std::unordered_map<std::string, ClipboardPeerInfo> g_clip_peers;

struct WorkerCounterGuard {
    WorkerCounterGuard() { g_clip_active_workers.fetch_add(1, std::memory_order_relaxed); }
    ~WorkerCounterGuard() { g_clip_active_workers.fetch_sub(1, std::memory_order_relaxed); }
};

std::string RoomHash(const ShareConfig& cfg) {
    if (cfg.clipboard_room_key.empty()) return "public";
    return ComputeSha256Hex("blink-room:" + detail::WideToUtf8(cfg.clipboard_room_key)).substr(0, 16);
}

std::string SanitizedDeviceName(const ShareConfig& cfg) {
    std::string dev = detail::WideToUtf8(cfg.device_name.empty() ? L"Blink-PC" : cfg.device_name);
    for (char& ch : dev) {
        if (ch == '|' || ch == '\r' || ch == '\n') ch = '_';
    }
    return dev;
}

uint32_t PrefixMaskHost(uint8_t plen) {
    const uint8_t p = (plen >= 1 && plen <= 32) ? plen : 24;
    return (p >= 32) ? 0xFFFFFFFFu : (0xFFFFFFFFu << (32 - p));
}

bool ParseIpv4ToHost(const std::wstring& ip, uint32_t& out_h) {
    in_addr a{};
    if (InetPtonW(AF_INET, ip.c_str(), &a) != 1) return false;
    out_h = ntohl(a.s_addr);
    return true;
}

std::wstring PickLocalIpForPeer(const ShareConfig& cfg, const sockaddr_in* peer_addr) {
    if (!cfg.bind_ip.empty()) return PickPrimaryLanIp(cfg.bind_ip);
    if (peer_addr != nullptr) {
        const uint32_t peer_h = ntohl(peer_addr->sin_addr.s_addr);
        if ((peer_h >> 24) != 127) {
            for (const auto& ad : EnumerateLanAdapters()) {
                uint32_t ad_h = 0;
                if (!ParseIpv4ToHost(ad.ip, ad_h)) continue;
                const uint32_t m = PrefixMaskHost(ad.prefix_len);
                if ((ad_h & m) == (peer_h & m)) return ad.ip;
            }
        }
    }
    return PickPrimaryLanIp(cfg.bind_ip);
}

std::string BuildHelloPacket(const ShareConfig& cfg, bool is_ack, const sockaddr_in* to_peer = nullptr) {
    const std::string pref_ip = detail::WideToUtf8(PickLocalIpForPeer(cfg, to_peer));
    return std::string(is_ack ? kClipHelloAckPrefix : kClipHelloPrefix) +
           g_guard.LocalDeviceId() + "|" +
           RoomHash(cfg) + "|" +
           SanitizedDeviceName(cfg) + "|" +
           pref_ip + "|" +
           std::to_string(cfg.clipboard_port);
}

void SendUdpPacketToPeer(const std::string& pkt, const std::wstring& target_ip, uint16_t port,
                         const std::wstring& bind_ip) {
    if (target_ip.empty() || port == 0 || pkt.size() > 65000) return;
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return;
    if (!bind_ip.empty()) {
        sockaddr_in loc{};
        loc.sin_family = AF_INET;
        loc.sin_port = 0;
        if (InetPtonW(AF_INET, bind_ip.c_str(), &loc.sin_addr) == 1) {
            bind(s, reinterpret_cast<const sockaddr*>(&loc), sizeof(loc));
        }
    }
    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(port);
    if (InetPtonW(AF_INET, target_ip.c_str(), &dst.sin_addr) == 1) {
        sendto(s, pkt.data(), static_cast<int>(pkt.size()), 0,
               reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
    }
    closesocket(s);
}

void BroadcastUdpPacket(const std::string& pkt, uint16_t port, const std::wstring& preferred_bind_ip,
                        const std::vector<ClipboardPeerInfo>& known_peers) {
    if (pkt.size() > 65000) return;
    const auto adapters = EnumerateLanAdapters();

    auto send_on = [&](const std::wstring& bind_ip, const std::wstring& bcast_ip) {
        SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (s == INVALID_SOCKET) return;
        BOOL bcast = TRUE;
        setsockopt(s, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&bcast), sizeof(bcast));
        if (!bind_ip.empty()) {
            sockaddr_in loc{};
            loc.sin_family = AF_INET;
            loc.sin_port = 0;
            if (InetPtonW(AF_INET, bind_ip.c_str(), &loc.sin_addr) == 1) {
                bind(s, reinterpret_cast<const sockaddr*>(&loc), sizeof(loc));
            }
        }
        // 1. Global LAN broadcast 255.255.255.255
        sockaddr_in dst{};
        dst.sin_family = AF_INET;
        dst.sin_port = htons(port);
        dst.sin_addr.s_addr = INADDR_BROADCAST;
        sendto(s, pkt.data(), static_cast<int>(pkt.size()), 0, reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));

        // 2. Real CIDR subnet directed broadcast
        std::wstring eff_bcast = bcast_ip;
        if (eff_bcast.empty() && !bind_ip.empty()) {
            for (const auto& ad : adapters) {
                if (ad.ip == bind_ip && !ad.broadcast_ip.empty()) {
                    eff_bcast = ad.broadcast_ip;
                    break;
                }
            }
            if (eff_bcast.empty()) {
                eff_bcast = ComputeDirectedBroadcastIp(bind_ip, 24);
            }
        }
        if (!eff_bcast.empty() && eff_bcast != L"255.255.255.255") {
            in_addr sub_bin{};
            if (InetPtonW(AF_INET, eff_bcast.c_str(), &sub_bin) == 1) {
                sockaddr_in sub{};
                sub.sin_family = AF_INET;
                sub.sin_port = htons(port);
                sub.sin_addr = sub_bin;
                sendto(s, pkt.data(), static_cast<int>(pkt.size()), 0, reinterpret_cast<const sockaddr*>(&sub), sizeof(sub));
            }
        }
        closesocket(s);
    };

    if (!preferred_bind_ip.empty()) {
        send_on(preferred_bind_ip, L"");
    } else {
        bool sent_phys = false;
        for (const auto& a : adapters) {
            if (!a.is_virtual) {
                send_on(a.ip, a.broadcast_ip);
                sent_phys = true;
            }
        }
        if (!sent_phys) send_on(L"", L"");
    }

    // 3. Direct unicast delivery to every known online peer
    for (const auto& peer : known_peers) {
        SendUdpPacketToPeer(pkt, peer.ip, peer.port, preferred_bind_ip);
    }
}

bool SendAllTcp(SOCKET s, const char* data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        const int n = send(s, data + sent, static_cast<int>(std::min<size_t>(len - sent, 65536)), 0);
        if (n <= 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

bool RecvExactTcp(SOCKET s, char* dst, size_t len) {
    size_t got = 0;
    while (got < len) {
        const int n = recv(s, dst + got, static_cast<int>(std::min<size_t>(len - got, 65536)), 0);
        if (n <= 0) return false;
        got += static_cast<size_t>(n);
    }
    return true;
}

bool SendTcpFrameToPeer(const std::string& pkt, const std::wstring& target_ip, uint16_t port,
                        const std::wstring& bind_ip) {
    if (target_ip.empty() || port == 0 || pkt.empty() || pkt.size() > kClipMaxPayloadBytes) {
        return false;
    }
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return false;

    if (!bind_ip.empty() && !target_ip.starts_with(L"127.")) {
        sockaddr_in loc{};
        loc.sin_family = AF_INET;
        loc.sin_port = 0;
        if (InetPtonW(AF_INET, bind_ip.c_str(), &loc.sin_addr) == 1) {
            bind(s, reinterpret_cast<const sockaddr*>(&loc), sizeof(loc));
        }
    }

    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(port);
    if (InetPtonW(AF_INET, target_ip.c_str(), &dst.sin_addr) != 1) {
        closesocket(s);
        return false;
    }

    u_long nonblock = 1;
    ioctlsocket(s, FIONBIO, &nonblock);
    const int rc = connect(s, reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
    bool connected = (rc == 0);
    if (!connected && WSAGetLastError() == WSAEWOULDBLOCK) {
        fd_set wfds{};
        FD_ZERO(&wfds);
        FD_SET(s, &wfds);
        timeval tv{};
        tv.tv_sec = kClipTcpConnectTimeoutMs / 1000;
        tv.tv_usec = (kClipTcpConnectTimeoutMs % 1000) * 1000;
        if (select(0, nullptr, &wfds, nullptr, &tv) > 0) {
            int so_err = 0;
            int opt_len = sizeof(so_err);
            if (getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&so_err), &opt_len) == 0 && so_err == 0) {
                connected = true;
            }
        }
    }
    if (!connected) {
        closesocket(s);
        return false;
    }

    nonblock = 0;
    ioctlsocket(s, FIONBIO, &nonblock);
    DWORD snd_to = 6000;
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&snd_to), sizeof(snd_to));
    BOOL nodelay = TRUE;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));

    const uint32_t flen = static_cast<uint32_t>(pkt.size());
    const uint8_t hdr[4] = {
        static_cast<uint8_t>((flen >> 24) & 0xFFu),
        static_cast<uint8_t>((flen >> 16) & 0xFFu),
        static_cast<uint8_t>((flen >> 8) & 0xFFu),
        static_cast<uint8_t>(flen & 0xFFu)
    };
    const bool ok = SendAllTcp(s, reinterpret_cast<const char*>(hdr), 4) &&
                    SendAllTcp(s, pkt.data(), pkt.size());
    shutdown(s, SD_SEND);
    closesocket(s);
    return ok;
}

void PruneExpiredPeersLocked(uint64_t now_ms) {
    for (auto it = g_clip_peers.begin(); it != g_clip_peers.end(); ) {
        if (now_ms > it->second.last_seen_ms && (now_ms - it->second.last_seen_ms) > kPeerTtlMs) {
            it = g_clip_peers.erase(it);
        } else {
            ++it;
        }
    }
}

void ProcessClipDataPayload(const std::string& pkt, const std::wstring& src_ip) {
    if (!g_clip_running.load()) return;
    if (!pkt.starts_with(kClipPrefix)) return;

    // Format: BLINK_CLIP_V1|<origin_id>|<seq>|<sha256>|<room_hash>|<sender_name>|<utf8_text>
    std::vector<std::string> fields;
    size_t pos = std::strlen(kClipPrefix);
    for (int i = 0; i < 5; ++i) {
        const size_t bar = pkt.find('|', pos);
        if (bar == std::string::npos) { fields.clear(); break; }
        fields.push_back(pkt.substr(pos, bar - pos));
        pos = bar + 1;
    }
    if (fields.size() != 5 || pos >= pkt.size()) return;
    const std::string text_utf8 = pkt.substr(pos);
    if (text_utf8.empty() || text_utf8.size() > kClipMaxPayloadBytes) return;

    const std::string& origin_id = fields[0];
    const uint64_t seq = _strtoui64(fields[1].c_str(), nullptr, 10);
    const std::string& sha = fields[2];
    const std::string& room = fields[3];
    const std::string& sender = fields[4];

    if (ComputeSha256Hex(text_utf8) != sha) return;

    RemoteClipboardCallback cb;
    bool accept = false;
    {
        std::lock_guard<std::mutex> lock(g_clip_mu);
        if (!g_clip_cfg.clipboard_sync_enabled) return;
        if (room != RoomHash(g_clip_cfg)) return;

        // Record/refresh sender in peer table even if hello packet was missed
        if (!origin_id.empty() && origin_id != g_guard.LocalDeviceId() && !src_ip.empty()) {
            auto it = g_clip_peers.find(origin_id);
            if (it == g_clip_peers.end()) {
                ClipboardPeerInfo info;
                info.device_id = detail::Utf8ToWide(origin_id);
                info.device_name = detail::Utf8ToWide(sender.empty() ? "Blink-PC" : sender);
                info.ip = src_ip;
                info.port = g_clip_cfg.clipboard_port;
                info.last_seen_ms = GetTickCount64();
                g_clip_peers[origin_id] = std::move(info);
            } else {
                it->second.last_seen_ms = GetTickCount64();
            }
        }

        accept = g_guard.ShouldAcceptRemote(origin_id, seq, sha, GetTickCount64());
        if (accept) cb = g_clip_cb;
    }
    if (accept && cb) {
        cb(detail::Utf8ToWide(sender), detail::Utf8ToWide(text_utf8));
    }
}

void HandleIncomingClipTcpClient(SOCKET cli, sockaddr_in from) {
    WorkerCounterGuard guard;
    DWORD rcv_to = 4000;
    setsockopt(cli, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&rcv_to), sizeof(rcv_to));

    uint8_t hdr[4]{};
    if (!RecvExactTcp(cli, reinterpret_cast<char*>(hdr), 4)) {
        closesocket(cli);
        return;
    }
    const uint32_t frame_len = (static_cast<uint32_t>(hdr[0]) << 24) |
                               (static_cast<uint32_t>(hdr[1]) << 16) |
                               (static_cast<uint32_t>(hdr[2]) << 8) |
                               static_cast<uint32_t>(hdr[3]);
    if (frame_len == 0 || frame_len > kClipMaxPayloadBytes) {
        closesocket(cli);
        return;
    }

    std::string payload(frame_len, '\0');
    const bool got_all = RecvExactTcp(cli, payload.data(), frame_len);
    closesocket(cli);
    if (!got_all || !g_clip_running.load()) return;

    wchar_t src_ip_buf[64]{};
    std::wstring src_ip;
    if (InetNtopW(AF_INET, &from.sin_addr, src_ip_buf, 64)) {
        src_ip = src_ip_buf;
    }
    ProcessClipDataPayload(payload, src_ip);
}

void ClipTcpAcceptProc() {
    while (g_clip_running.load()) {
        SOCKET ls = INVALID_SOCKET;
        {
            std::lock_guard<std::mutex> lock(g_clip_mu);
            ls = g_clip_tcp_sock;
        }
        if (ls == INVALID_SOCKET) break;

        fd_set rfds{};
        FD_ZERO(&rfds);
        FD_SET(ls, &rfds);
        timeval tv{0, 250000};
        if (select(0, &rfds, nullptr, nullptr, &tv) <= 0) continue;

        sockaddr_in from{};
        int fromlen = sizeof(from);
        SOCKET cli = accept(ls, reinterpret_cast<sockaddr*>(&from), &fromlen);
        if (cli == INVALID_SOCKET) continue;

        if (g_clip_active_workers.load(std::memory_order_relaxed) >= 16) {
            closesocket(cli);
            continue;
        }
        std::thread(HandleIncomingClipTcpClient, cli, from).detach();
    }
}

void ClipListenerProc() {
    std::vector<char> buf(64 * 1024);
    uint64_t last_hello_ms = 0;

    while (g_clip_running.load()) {
        const uint64_t now = GetTickCount64();
        if (last_hello_ms == 0 || now - last_hello_ms >= 4000) {
            last_hello_ms = now;
            ProbeClipboardPeers();
        }

        SOCKET s = INVALID_SOCKET;
        {
            std::lock_guard<std::mutex> lock(g_clip_mu);
            s = g_clip_sock;
            PruneExpiredPeersLocked(now);
        }
        if (s == INVALID_SOCKET) break;

        fd_set rfds{};
        FD_ZERO(&rfds);
        FD_SET(s, &rfds);
        timeval tv{0, 250000};
        if (select(0, &rfds, nullptr, nullptr, &tv) <= 0) continue;

        sockaddr_in from{};
        int fromlen = sizeof(from);
        const int n = recvfrom(s, buf.data(), static_cast<int>(buf.size() - 1), 0,
                               reinterpret_cast<sockaddr*>(&from), &fromlen);
        if (n <= 0) continue;
        std::string pkt(buf.data(), static_cast<size_t>(n));

        wchar_t src_ip_buf[64]{};
        std::wstring src_ip;
        if (InetNtopW(AF_INET, &from.sin_addr, src_ip_buf, 64)) {
            src_ip = src_ip_buf;
        }

        const bool is_hello = pkt.starts_with(kClipHelloPrefix);
        const bool is_ack = pkt.starts_with(kClipHelloAckPrefix);
        if (is_hello || is_ack) {
            const size_t pref_len = std::strlen(is_hello ? kClipHelloPrefix : kClipHelloAckPrefix);
            std::vector<std::string> fields;
            size_t pos = pref_len;
            while (pos <= pkt.size()) {
                const size_t bar = pkt.find('|', pos);
                if (bar == std::string::npos) {
                    fields.push_back(pkt.substr(pos));
                    break;
                }
                fields.push_back(pkt.substr(pos, bar - pos));
                pos = bar + 1;
            }
            if (fields.size() >= 5) {
                const std::string& origin_id = fields[0];
                const std::string& room = fields[1];
                const std::string& dev_name = fields[2];
                const std::string& adv_ip = fields[3];
                const uint16_t peer_port = static_cast<uint16_t>(std::atoi(fields[4].c_str()));

                if (!origin_id.empty() && origin_id != g_guard.LocalDeviceId()) {
                    std::wstring ack_ip = src_ip;
                    if (!adv_ip.empty() && adv_ip != "127.0.0.1" &&
                        (ack_ip.empty() || ack_ip == L"127.0.0.1")) {
                        ack_ip = detail::Utf8ToWide(adv_ip);
                    }
                    std::string ack_pkt;
                    std::wstring bind_ip_copy;
                    uint16_t reply_port = peer_port ? peer_port : 52442;
                    {
                        std::lock_guard<std::mutex> lock(g_clip_mu);
                        if (g_clip_cfg.clipboard_sync_enabled && room == RoomHash(g_clip_cfg)) {
                            ClipboardPeerInfo info;
                            info.device_id = detail::Utf8ToWide(origin_id);
                            info.device_name = detail::Utf8ToWide(dev_name.empty() ? "Blink-PC" : dev_name);
                            info.ip = ack_ip;
                            info.port = reply_port;
                            info.last_seen_ms = GetTickCount64();
                            g_clip_peers[origin_id] = std::move(info);
                            if (is_hello) {
                                ack_pkt = BuildHelloPacket(g_clip_cfg, true, &from);
                                bind_ip_copy = g_clip_cfg.bind_ip;
                            }
                        }
                    }
                    if (!ack_pkt.empty() && !ack_ip.empty()) {
                        SendUdpPacketToPeer(ack_pkt, ack_ip, reply_port, bind_ip_copy);
                    }
                }
            }
            continue;
        }

        ProcessClipDataPayload(pkt, src_ip);
    }
}

} // namespace

void StopClipboardSync() {
    g_clip_running.store(false);
    {
        std::lock_guard<std::mutex> lock(g_clip_mu);
        if (g_clip_sock != INVALID_SOCKET) {
            closesocket(g_clip_sock);
            g_clip_sock = INVALID_SOCKET;
        }
        if (g_clip_tcp_sock != INVALID_SOCKET) {
            closesocket(g_clip_tcp_sock);
            g_clip_tcp_sock = INVALID_SOCKET;
        }
        g_clip_port = 0;
        g_clip_peers.clear();
    }
    if (g_clip_thread.joinable()) g_clip_thread.join();
    if (g_clip_tcp_thread.joinable()) g_clip_tcp_thread.join();
    for (int wait_i = 0; wait_i < 25 && g_clip_active_workers.load(std::memory_order_relaxed) > 0; ++wait_i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
}

bool StartOrUpdateClipboardSync(const ShareConfig& cfg, RemoteClipboardCallback on_remote_text,
                                std::wstring* out_err) {
    if (!cfg.clipboard_sync_enabled) {
        StopClipboardSync();
        {
            std::lock_guard<std::mutex> lock(g_clip_mu);
            g_clip_last_err.clear();
        }
        return true;
    }
    if (!detail::EnsureNetStackInit()) {
        std::wstring err = L"Winsock 初始化失败";
        {
            std::lock_guard<std::mutex> lock(g_clip_mu);
            g_clip_last_err = err;
        }
        if (out_err) *out_err = err;
        return false;
    }

    bool need_rebind = false;
    bool room_changed = false;
    {
        std::lock_guard<std::mutex> lock(g_clip_mu);
        g_clip_cb = std::move(on_remote_text);
        need_rebind = (!g_clip_running.load() || g_clip_port != cfg.clipboard_port);
        room_changed = (RoomHash(g_clip_cfg) != RoomHash(cfg));
        if (!need_rebind) {
            g_clip_cfg = cfg;
            if (room_changed) g_clip_peers.clear();
            g_clip_last_err.clear();
        }
    }
    if (!need_rebind) {
        ProbeClipboardPeers();
        return true;
    }

    StopClipboardSync();

    SOCKET s_udp = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s_udp == INVALID_SOCKET) {
        std::wstring err = L"创建 UDP 套接字失败";
        {
            std::lock_guard<std::mutex> lock(g_clip_mu);
            g_clip_last_err = err;
        }
        if (out_err) *out_err = err;
        return false;
    }
    BOOL reuse = TRUE;
    BOOL bcast = TRUE;
    setsockopt(s_udp, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));
    setsockopt(s_udp, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&bcast), sizeof(bcast));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(cfg.clipboard_port);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(s_udp, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
        const int wsa_err = WSAGetLastError();
        closesocket(s_udp);
        std::wstring err = L"UDP 端口 " + std::to_wstring(cfg.clipboard_port) +
                           L" 绑定失败 (WSA " + std::to_wstring(wsa_err) + L")";
        {
            std::lock_guard<std::mutex> lock(g_clip_mu);
            g_clip_last_err = err;
        }
        if (out_err) *out_err = err;
        return false;
    }

    SOCKET s_tcp = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s_tcp == INVALID_SOCKET) {
        closesocket(s_udp);
        std::wstring err = L"创建剪贴板 TCP 套接字失败";
        {
            std::lock_guard<std::mutex> lock(g_clip_mu);
            g_clip_last_err = err;
        }
        if (out_err) *out_err = err;
        return false;
    }
    setsockopt(s_tcp, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));
    if (bind(s_tcp, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0 ||
        listen(s_tcp, SOMAXCONN) != 0) {
        const int wsa_err = WSAGetLastError();
        closesocket(s_tcp);
        closesocket(s_udp);
        std::wstring err = L"剪贴板 TCP 端口 " + std::to_wstring(cfg.clipboard_port) +
                           L" 绑定失败 (WSA " + std::to_wstring(wsa_err) + L")";
        {
            std::lock_guard<std::mutex> lock(g_clip_mu);
            g_clip_last_err = err;
        }
        if (out_err) *out_err = err;
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(g_clip_mu);
        g_clip_cfg = cfg;
        g_clip_sock = s_udp;
        g_clip_tcp_sock = s_tcp;
        g_clip_port = cfg.clipboard_port;
        g_clip_last_err.clear();
        g_clip_running.store(true);
    }
    g_clip_thread = std::thread(ClipListenerProc);
    g_clip_tcp_thread = std::thread(ClipTcpAcceptProc);
    ProbeClipboardPeers();
    return true;
}

bool IsClipboardSyncRunning() { return g_clip_running.load(); }

std::wstring GetClipboardSyncLastError() {
    std::lock_guard<std::mutex> lock(g_clip_mu);
    return g_clip_last_err;
}

void ProbeClipboardPeers() {
    if (!g_clip_running.load()) return;
    std::string pkt;
    uint16_t port = 52442;
    std::wstring bind_ip;
    std::vector<ClipboardPeerInfo> peers;
    {
        std::lock_guard<std::mutex> lock(g_clip_mu);
        if (!g_clip_cfg.clipboard_sync_enabled) return;
        pkt = BuildHelloPacket(g_clip_cfg, false);
        port = g_clip_cfg.clipboard_port;
        bind_ip = g_clip_cfg.bind_ip;
        for (const auto& kv : g_clip_peers) peers.push_back(kv.second);
    }
    BroadcastUdpPacket(pkt, port, bind_ip, peers);
}

std::vector<ClipboardPeerInfo> GetOnlineClipboardPeers() {
    std::lock_guard<std::mutex> lock(g_clip_mu);
    PruneExpiredPeersLocked(GetTickCount64());
    std::vector<ClipboardPeerInfo> out;
    out.reserve(g_clip_peers.size());
    for (const auto& kv : g_clip_peers) out.push_back(kv.second);
    std::sort(out.begin(), out.end(), [](const ClipboardPeerInfo& a, const ClipboardPeerInfo& b) {
        return a.device_name < b.device_name;
    });
    return out;
}

void NotifyLocalClipboardText(const std::wstring& text) {
    if (!g_clip_running.load() || text.empty()) return;
    const std::string utf8 = detail::WideToUtf8(text);
    if (utf8.empty() || utf8.size() > kClipMaxPayloadBytes) return;

    std::string pkt;
    uint16_t port = 52442;
    std::wstring bind_ip;
    std::vector<ClipboardPeerInfo> peers;
    {
        std::lock_guard<std::mutex> lock(g_clip_mu);
        if (!g_clip_cfg.clipboard_sync_enabled) return;
        const std::string room = RoomHash(g_clip_cfg);
        const std::string sender = SanitizedDeviceName(g_clip_cfg);
        // Pre-verify framed BLINK_CLIP_V1 size fits within the 256 KB TCP wire frame bound
        const size_t est_hdr = std::strlen(kClipPrefix) + g_guard.LocalDeviceId().size() +
                               20 + 64 + room.size() + sender.size() + 6;
        if (est_hdr + utf8.size() > kClipMaxPayloadBytes) return;

        uint64_t seq = 0;
        std::string sha;
        if (!g_guard.ShouldBroadcastLocal(utf8, GetTickCount64(), seq, sha)) return;
        pkt = std::string(kClipPrefix) + g_guard.LocalDeviceId() + "|" + std::to_string(seq) + "|" +
              sha + "|" + room + "|" + sender + "|" + utf8;
        if (pkt.size() > kClipMaxPayloadBytes) return;
        port = g_clip_cfg.clipboard_port;
        bind_ip = g_clip_cfg.bind_ip;
        PruneExpiredPeersLocked(GetTickCount64());
        for (const auto& kv : g_clip_peers) peers.push_back(kv.second);
    }

    // Short payloads (<= 1400 B) go directly via zero-handshake UDP broadcast + unicast
    if (utf8.size() <= kClipUdpDirectThreshold) {
        BroadcastUdpPacket(pkt, port, bind_ip, peers);
        return;
    }

    // Payloads > 1400 B (up to 256 KB) deliver asynchronously over reliable TCP to all online peers
    // (~2s connect timeout), falling back to UDP only on TCP failure when payload <= 56 KB.
    const size_t utf8_len = utf8.size();
    std::thread([pkt = std::move(pkt), port, bind_ip = std::move(bind_ip),
                 peers = std::move(peers), utf8_len]() {
        WorkerCounterGuard guard;
        if (!g_clip_running.load()) return;
        const bool can_udp_fallback = (utf8_len <= kClipUdpFallbackMaxBytes && pkt.size() <= 64000);
        if (peers.empty()) {
            if (can_udp_fallback) {
                BroadcastUdpPacket(pkt, port, bind_ip, {});
            }
            return;
        }
        for (const auto& peer : peers) {
            if (!g_clip_running.load()) break;
            if (!SendTcpFrameToPeer(pkt, peer.ip, peer.port, bind_ip) && can_udp_fallback) {
                SendUdpPacketToPeer(pkt, peer.ip, peer.port, bind_ip);
            }
        }
    }).detach();
}

} // namespace blink::remote

#include "Blink/Remote/ClipboardSync.h"
#include "RemoteInternal.h"

#include <bcrypt.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace blink::remote {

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
    if (utf8_text.empty() || utf8_text.size() > 56 * 1024) return false;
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
std::thread g_clip_thread;
SOCKET g_clip_sock = INVALID_SOCKET;
ShareConfig g_clip_cfg;
uint16_t g_clip_port = 0;
RemoteClipboardCallback g_clip_cb;
std::wstring g_clip_last_err;
ClipboardStormGuard g_guard(detail::WideToUtf8(GenerateShareToken()).substr(0, 16));
std::unordered_map<std::string, ClipboardPeerInfo> g_clip_peers;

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

std::string BuildHelloPacket(const ShareConfig& cfg, bool is_ack) {
    const std::string pref_ip = detail::WideToUtf8(PickPrimaryLanIp(cfg.bind_ip));
    return std::string(is_ack ? kClipHelloAckPrefix : kClipHelloPrefix) +
           g_guard.LocalDeviceId() + "|" +
           RoomHash(cfg) + "|" +
           SanitizedDeviceName(cfg) + "|" +
           pref_ip + "|" +
           std::to_string(cfg.clipboard_port);
}

void SendUdpPacketToPeer(const std::string& pkt, const std::wstring& target_ip, uint16_t port,
                         const std::wstring& bind_ip) {
    if (target_ip.empty() || port == 0) return;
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
    auto send_on = [&](const std::wstring& bind_ip) {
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
        // 1. Global LAN broadcast
        sockaddr_in dst{};
        dst.sin_family = AF_INET;
        dst.sin_port = htons(port);
        dst.sin_addr.s_addr = INADDR_BROADCAST;
        sendto(s, pkt.data(), static_cast<int>(pkt.size()), 0, reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
        // 2. Subnet directed broadcast (a.b.c.255)
        if (!bind_ip.empty()) {
            in_addr bin{};
            if (InetPtonW(AF_INET, bind_ip.c_str(), &bin) == 1) {
                sockaddr_in sub{};
                sub.sin_family = AF_INET;
                sub.sin_port = htons(port);
                sub.sin_addr.s_addr = (bin.s_addr & htonl(0xFFFFFF00u)) | htonl(0x000000FFu);
                sendto(s, pkt.data(), static_cast<int>(pkt.size()), 0, reinterpret_cast<const sockaddr*>(&sub), sizeof(sub));
            }
        }
        closesocket(s);
    };

    if (!preferred_bind_ip.empty()) {
        send_on(preferred_bind_ip);
    } else {
        bool sent_phys = false;
        for (const auto& a : EnumerateLanAdapters()) {
            if (!a.is_virtual) {
                send_on(a.ip);
                sent_phys = true;
            }
        }
        if (!sent_phys) send_on(L"");
    }

    // 3. Direct unicast delivery to every known online peer (works even when router drops UDP broadcasts!)
    for (const auto& peer : known_peers) {
        SendUdpPacketToPeer(pkt, peer.ip, peer.port, preferred_bind_ip);
    }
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
                                ack_pkt = BuildHelloPacket(g_clip_cfg, true);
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

        if (!pkt.starts_with(kClipPrefix)) continue;

        // Format: BLINK_CLIP_V1|<origin_id>|<seq>|<sha256>|<room_hash>|<sender_name>|<utf8_text>
        std::vector<std::string> fields;
        size_t pos = std::strlen(kClipPrefix);
        for (int i = 0; i < 5; ++i) {
            const size_t bar = pkt.find('|', pos);
            if (bar == std::string::npos) { fields.clear(); break; }
            fields.push_back(pkt.substr(pos, bar - pos));
            pos = bar + 1;
        }
        if (fields.size() != 5 || pos >= pkt.size()) continue;
        const std::string text_utf8 = pkt.substr(pos);
        const std::string& origin_id = fields[0];
        const uint64_t seq = _strtoui64(fields[1].c_str(), nullptr, 10);
        const std::string& sha = fields[2];
        const std::string& room = fields[3];
        const std::string& sender = fields[4];

        if (ComputeSha256Hex(text_utf8) != sha) continue;

        RemoteClipboardCallback cb;
        bool accept = false;
        {
            std::lock_guard<std::mutex> lock(g_clip_mu);
            if (!g_clip_cfg.clipboard_sync_enabled) continue;
            if (room != RoomHash(g_clip_cfg)) continue;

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
        g_clip_port = 0;
        g_clip_peers.clear();
    }
    if (g_clip_thread.joinable()) g_clip_thread.join();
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

    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) {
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
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));
    setsockopt(s, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&bcast), sizeof(bcast));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(cfg.clipboard_port);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
        const int wsa_err = WSAGetLastError();
        closesocket(s);
        std::wstring err = L"UDP 端口 " + std::to_wstring(cfg.clipboard_port) +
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
        g_clip_sock = s;
        g_clip_port = cfg.clipboard_port;
        g_clip_last_err.clear();
        g_clip_running.store(true);
    }
    g_clip_thread = std::thread(ClipListenerProc);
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
    std::string pkt;
    uint16_t port = 52442;
    std::wstring bind_ip;
    std::vector<ClipboardPeerInfo> peers;
    {
        std::lock_guard<std::mutex> lock(g_clip_mu);
        if (!g_clip_cfg.clipboard_sync_enabled) return;
        uint64_t seq = 0;
        std::string sha;
        if (!g_guard.ShouldBroadcastLocal(utf8, GetTickCount64(), seq, sha)) return;
        pkt = std::string(kClipPrefix) + g_guard.LocalDeviceId() + "|" + std::to_string(seq) + "|" +
              sha + "|" + RoomHash(g_clip_cfg) + "|" + SanitizedDeviceName(g_clip_cfg) + "|" + utf8;
        port = g_clip_cfg.clipboard_port;
        bind_ip = g_clip_cfg.bind_ip;
        PruneExpiredPeersLocked(GetTickCount64());
        for (const auto& kv : g_clip_peers) peers.push_back(kv.second);
    }
    BroadcastUdpPacket(pkt, port, bind_ip, peers);
}

} // namespace blink::remote

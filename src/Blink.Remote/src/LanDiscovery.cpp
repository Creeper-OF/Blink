#include "Blink/Remote/ShareServer.h"
#include "RemoteInternal.h"

#include <atomic>
#include <chrono>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace blink::remote {

namespace {

constexpr uint16_t kDiscoveryPorts[] = {52441, 52451, 52461};
constexpr const char* kProbeMsg = "BLINK_DISCOVER_V1";
constexpr const char* kReplyPrefix = "BLINK_PEER_V1|";

std::mutex g_beacon_mu;
std::atomic<bool> g_beacon_running{false};
std::atomic<uint16_t> g_beacon_port{0};
std::thread g_beacon_thread;
SOCKET g_beacon_sock = INVALID_SOCKET;
ShareConfig g_beacon_cfg;

std::string BuildAnnouncePayload(const ShareConfig& cfg) {
    int active_shares = 0;
    for (const auto& s : cfg.shares) {
        if (s.enabled) ++active_shares;
    }
    std::string dev = detail::WideToUtf8(cfg.device_name.empty() ? L"Blink-PC" : cfg.device_name);
    for (char& c : dev) if (c == '|' || c == '\r' || c == '\n') c = '_';
    const std::string pref_ip = detail::WideToUtf8(PickPrimaryLanIp(cfg.bind_ip));
    return std::string(kReplyPrefix) +
           std::to_string(cfg.port) + "|" +
           (cfg.require_auth ? "1" : "0") + "|" +
           (cfg.enable_webdav ? "1" : "0") + "|" +
           std::to_string(active_shares) + "|" +
           dev + "|" +
           pref_ip + "|" +
           (cfg.enable_sftp ? "1" : "0") + "|" +
           std::to_string(cfg.sftp_port == 0 ? 2222 : cfg.sftp_port);
}

void BeaconThreadProc() {
    while (g_beacon_running.load()) {
        SOCKET s = INVALID_SOCKET;
        {
            std::lock_guard<std::mutex> lock(g_beacon_mu);
            s = g_beacon_sock;
        }
        if (s == INVALID_SOCKET) break;

        fd_set rfds{};
        FD_ZERO(&rfds);
        FD_SET(s, &rfds);
        timeval tv{};
        tv.tv_sec = 0;
        tv.tv_usec = 250000;
        const int ready = select(0, &rfds, nullptr, nullptr, &tv);
        if (ready <= 0) continue;

        char buf[512]{};
        sockaddr_in from{};
        int fromlen = sizeof(from);
        const int n = recvfrom(s, buf, static_cast<int>(sizeof(buf) - 1), 0,
                               reinterpret_cast<sockaddr*>(&from), &fromlen);
        if (n <= 0) continue;
        buf[n] = '\0';
        if (std::strncmp(buf, kProbeMsg, std::strlen(kProbeMsg)) != 0) continue;

        std::string reply;
        {
            std::lock_guard<std::mutex> lock(g_beacon_mu);
            if (!g_beacon_cfg.enabled) continue;
            reply = BuildAnnouncePayload(g_beacon_cfg);
        }
        sendto(s, reply.data(), static_cast<int>(reply.size()), 0,
               reinterpret_cast<const sockaddr*>(&from), fromlen);
    }
}

} // namespace

namespace detail {

void StartOrUpdateLanBeacon(const ShareConfig& cfg) {
    if (!EnsureNetStackInit()) return;
    std::lock_guard<std::mutex> lock(g_beacon_mu);
    g_beacon_cfg = cfg;
    if (!cfg.enabled) return;
    if (g_beacon_running.load()) return;

    SOCKET bound_sock = INVALID_SOCKET;
    uint16_t bound_port = 0;
    for (uint16_t port : kDiscoveryPorts) {
        SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (s == INVALID_SOCKET) continue;
        BOOL reuse = TRUE;
        setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
        if (bind(s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0) {
            bound_sock = s;
            bound_port = port;
            break;
        }
        closesocket(s);
    }
    if (bound_sock == INVALID_SOCKET) return;
    g_beacon_sock = bound_sock;
    g_beacon_port.store(bound_port);
    g_beacon_running.store(true);
    g_beacon_thread = std::thread(BeaconThreadProc);
}

void StopLanBeacon() {
    g_beacon_running.store(false);
    g_beacon_port.store(0);
    {
        std::lock_guard<std::mutex> lock(g_beacon_mu);
        if (g_beacon_sock != INVALID_SOCKET) {
            closesocket(g_beacon_sock);
            g_beacon_sock = INVALID_SOCKET;
        }
    }
    if (g_beacon_thread.joinable()) g_beacon_thread.join();
}

} // namespace detail

std::vector<uint16_t> LanDiscoveryCandidatePorts() {
    return {52441, 52451, 52461};
}

uint16_t ActiveLanBeaconPort() {
    return g_beacon_running.load() ? g_beacon_port.load() : 0;
}

std::vector<LanPeerInfo> DiscoverLanPeers(int timeout_ms, bool include_self) {
    std::vector<LanPeerInfo> peers;
    if (!detail::EnsureNetStackInit()) return peers;

    const auto adapters = EnumerateLanAdapters();
    std::set<std::wstring> self_ips;
    self_ips.insert(L"127.0.0.1");
    for (const auto& a : adapters) self_ips.insert(a.ip);

    // Bind one UDP probe socket per physical adapter so Windows multi-NIC routing NEVER traps
    // broadcasts inside WSL (172.x) or VMware (192.168.65.x) virtual adapters!
    std::vector<SOCKET> socks;
    auto send_probe_on = [&](const std::wstring& bind_ip, bool send_loopback) {
        SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (s == INVALID_SOCKET) return;
        BOOL bcast = TRUE;
        setsockopt(s, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&bcast), sizeof(bcast));
        if (!bind_ip.empty()) {
            sockaddr_in local{};
            local.sin_family = AF_INET;
            local.sin_port = 0;
            if (InetPtonW(AF_INET, bind_ip.c_str(), &local.sin_addr) == 1) {
                bind(s, reinterpret_cast<const sockaddr*>(&local), sizeof(local));
            }
        }
        const int plen = static_cast<int>(std::strlen(kProbeMsg));
        in_addr addr_bin{};
        const bool has_sub = !bind_ip.empty() && (InetPtonW(AF_INET, bind_ip.c_str(), &addr_bin) == 1);
        for (uint16_t port : kDiscoveryPorts) {
            // 1. Global LAN broadcast 255.255.255.255
            sockaddr_in dst{};
            dst.sin_family = AF_INET;
            dst.sin_port = htons(port);
            dst.sin_addr.s_addr = INADDR_BROADCAST;
            sendto(s, kProbeMsg, plen, 0, reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
            // 2. Subnet directed broadcast (a.b.c.255) for routers/switches that prefer directed broadcast
            if (has_sub) {
                sockaddr_in sub{};
                sub.sin_family = AF_INET;
                sub.sin_port = htons(port);
                sub.sin_addr.s_addr = (addr_bin.s_addr & htonl(0xFFFFFF00u)) | htonl(0x000000FFu);
                sendto(s, kProbeMsg, plen, 0, reinterpret_cast<const sockaddr*>(&sub), sizeof(sub));
            }
            if (send_loopback) {
                sockaddr_in lo{};
                lo.sin_family = AF_INET;
                lo.sin_port = htons(port);
                InetPtonA(AF_INET, "127.0.0.1", &lo.sin_addr);
                sendto(s, kProbeMsg, plen, 0, reinterpret_cast<const sockaddr*>(&lo), sizeof(lo));
            }
        }
        socks.push_back(s);
    };

    bool probed_physical = false;
    for (const auto& a : adapters) {
        if (!a.is_virtual) {
            send_probe_on(a.ip, false);
            probed_physical = true;
        }
    }
    if (!probed_physical) send_probe_on(L"", include_self);
    else if (include_self) send_probe_on(L"", true);

    std::set<std::wstring> seen;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(150, timeout_ms));
    while (!socks.empty() && std::chrono::steady_clock::now() < deadline) {
        const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now()).count();
        if (rem <= 0) break;
        fd_set rfds{};
        FD_ZERO(&rfds);
        for (SOCKET s : socks) FD_SET(s, &rfds);
        timeval tv{};
        tv.tv_sec = static_cast<long>(rem / 1000);
        tv.tv_usec = static_cast<long>((rem % 1000) * 1000);
        if (select(0, &rfds, nullptr, nullptr, &tv) <= 0) break;

        for (SOCKET s : socks) {
            if (!FD_ISSET(s, &rfds)) continue;
            char buf[512]{};
            sockaddr_in from{};
            int fromlen = sizeof(from);
            const int n = recvfrom(s, buf, static_cast<int>(sizeof(buf) - 1), 0,
                                   reinterpret_cast<sockaddr*>(&from), &fromlen);
            if (n <= 0) continue;
            buf[n] = '\0';
            std::string msg(buf, static_cast<size_t>(n));
            if (!msg.starts_with(kReplyPrefix)) continue;

            wchar_t ipbuf[64]{};
            if (!InetNtopW(AF_INET, &from.sin_addr, ipbuf, 64)) continue;
            std::wstring ip(ipbuf);

            std::vector<std::string> parts;
            std::stringstream ss(msg.substr(std::strlen(kReplyPrefix)));
            std::string tok;
            while (std::getline(ss, tok, '|')) parts.push_back(tok);
            if (parts.size() < 5) continue;

            // Prefer the peer's advertised physical LAN IP if present and non-loopback
            if (parts.size() >= 6 && !parts[5].empty() && parts[5] != "127.0.0.1") {
                ip = detail::Utf8ToWide(parts[5]);
            }
            if (!include_self && (self_ips.count(ip) > 0 || ip.starts_with(L"127."))) {
                continue;
            }

            LanPeerInfo p;
            p.ip = ip;
            p.port = static_cast<uint16_t>(std::atoi(parts[0].c_str()));
            p.require_auth = (parts[1] != "0");
            p.webdav_enabled = (parts[2] != "0");
            p.share_count = std::atoi(parts[3].c_str());
            p.device_name = detail::Utf8ToWide(parts[4]);
            if (parts.size() >= 8) {
                p.sftp_enabled = (parts[6] != "0");
                const int sp = std::atoi(parts[7].c_str());
                if (sp >= 1 && sp <= 65535) p.sftp_port = static_cast<uint16_t>(sp);
            }

            const std::wstring dedup = p.ip + L":" + std::to_wstring(p.port);
            if (seen.insert(dedup).second) {
                peers.push_back(std::move(p));
            }
        }
    }
    for (SOCKET s : socks) closesocket(s);
    return peers;
}

} // namespace blink::remote

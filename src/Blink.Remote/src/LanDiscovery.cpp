#include "Blink/Remote/ShareServer.h"
#include "RemoteInternal.h"

#include <algorithm>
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

std::wstring FallbackPersistentDeviceId() {
    static std::once_flag once;
    static std::wstring cached;
    std::call_once(once, []() {
        cached = LoadShareConfig().device_id;
        if (cached.empty()) {
            cached = GenerateShareToken().substr(0, 16);
        }
    });
    return cached;
}

std::string CleanDeviceIdUtf8(const std::wstring& raw_w) {
    const std::wstring src = raw_w.empty() ? FallbackPersistentDeviceId() : raw_w;
    std::string s = detail::WideToUtf8(src);
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if (c == '|' || c == '\r' || c == '\n' || c == ' ' || c == '\t') continue;
        if (c >= 'A' && c <= 'Z') out.push_back(static_cast<char>(c - 'A' + 'a'));
        else out.push_back(c);
    }
    return out;
}

uint32_t PrefixToMaskHost(uint8_t plen) {
    const uint8_t p = (plen >= 1 && plen <= 32) ? plen : 24;
    return (p >= 32) ? 0xFFFFFFFFu : (0xFFFFFFFFu << (32 - p));
}

bool ParseIpv4Host(const std::wstring& ip, uint32_t& out_host) {
    in_addr a{};
    if (InetPtonW(AF_INET, ip.c_str(), &a) != 1) return false;
    out_host = ntohl(a.s_addr);
    return true;
}

std::wstring PickSubnetMatchedLocalIp(const ShareConfig& cfg, const sockaddr_in* from) {
    if (!cfg.bind_ip.empty()) {
        return PickPrimaryLanIp(cfg.bind_ip);
    }
    if (from != nullptr) {
        const uint32_t from_h = ntohl(from->sin_addr.s_addr);
        if ((from_h >> 24) != 127) {
            const auto adapters = EnumerateLanAdapters();
            for (const auto& ad : adapters) {
                if (ad.is_virtual) continue;
                uint32_t ad_h = 0;
                if (!ParseIpv4Host(ad.ip, ad_h)) continue;
                const uint32_t mask_h = PrefixToMaskHost(ad.prefix_len);
                if ((ad_h & mask_h) == (from_h & mask_h)) {
                    return ad.ip;
                }
            }
            for (const auto& ad : adapters) {
                uint32_t ad_h = 0;
                if (!ParseIpv4Host(ad.ip, ad_h)) continue;
                const uint32_t mask_h = PrefixToMaskHost(ad.prefix_len);
                if ((ad_h & mask_h) == (from_h & mask_h)) {
                    return ad.ip;
                }
            }
        }
    }
    return PickPrimaryLanIp(cfg.bind_ip);
}

std::string BuildAnnouncePayload(const ShareConfig& cfg, const sockaddr_in* from) {
    int active_shares = 0;
    for (const auto& s : cfg.shares) {
        if (s.enabled) ++active_shares;
    }
    std::string dev = detail::WideToUtf8(cfg.device_name.empty() ? L"Blink-PC" : cfg.device_name);
    for (char& c : dev) {
        if (c == '|' || c == '\r' || c == '\n') c = '_';
    }
    const std::string pref_ip = detail::WideToUtf8(PickSubnetMatchedLocalIp(cfg, from));
    const std::string dev_id = CleanDeviceIdUtf8(cfg.device_id);
    return std::string(kReplyPrefix) +
           std::to_string(cfg.port) + "|" +
           (cfg.require_auth ? "1" : "0") + "|" +
           (cfg.enable_webdav ? "1" : "0") + "|" +
           std::to_string(active_shares) + "|" +
           dev + "|" +
           pref_ip + "|" +
           (cfg.enable_sftp ? "1" : "0") + "|" +
           std::to_string(cfg.sftp_port == 0 ? 2222 : cfg.sftp_port) + "|" +
           dev_id;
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

        ShareConfig cfg_snapshot;
        {
            std::lock_guard<std::mutex> lock(g_beacon_mu);
            if (!g_beacon_cfg.enabled) continue;
            cfg_snapshot = g_beacon_cfg;
        }
        const std::string reply = BuildAnnouncePayload(cfg_snapshot, &from);
        sendto(s, reply.data(), static_cast<int>(reply.size()), 0,
               reinterpret_cast<const sockaddr*>(&from), fromlen);
    }
}

std::string TrimAsciiToken(std::string s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) {
        s.erase(s.begin());
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) {
        s.pop_back();
    }
    return s;
}

} // namespace

namespace detail {

void StartOrUpdateLanBeacon(const ShareConfig& cfg) {
    if (!EnsureNetStackInit()) return;
    std::lock_guard<std::mutex> lock(g_beacon_mu);
    g_beacon_cfg = cfg;
    if (g_beacon_cfg.device_id.empty()) {
        g_beacon_cfg.device_id = FallbackPersistentDeviceId();
    }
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

std::wstring SelectReachablePeerIp(const std::wstring& source_ip,
                                   const std::wstring& advertised_ip,
                                   const std::vector<LanAdapterInfo>& adapters) {
    detail::EnsureNetStackInit();
    uint32_t adv_h = 0;
    const bool adv_valid = !advertised_ip.empty() &&
                           ParseIpv4Host(advertised_ip, adv_h) &&
                           ((adv_h >> 24) != 127) &&
                           adv_h != 0;
    if (!adv_valid) return source_ip;
    if (source_ip.empty() || source_ip.starts_with(L"127.")) return advertised_ip;
    if (advertised_ip == source_ip) return advertised_ip;

    uint32_t src_h = 0;
    if (!ParseIpv4Host(source_ip, src_h)) return advertised_ip;

    struct ActiveSubnet {
        uint32_t net = 0;
        uint32_t mask = 0xFFFFFF00u;
    };
    std::vector<ActiveSubnet> active_subnets;
    for (const auto& a : adapters) {
        if (a.is_virtual) continue;
        uint32_t ip_h = 0;
        if (ParseIpv4Host(a.ip, ip_h)) {
            const uint32_t m = PrefixToMaskHost(a.prefix_len);
            active_subnets.push_back({ip_h & m, m});
        }
    }
    if (active_subnets.empty()) {
        for (const auto& a : adapters) {
            uint32_t ip_h = 0;
            if (ParseIpv4Host(a.ip, ip_h)) {
                const uint32_t m = PrefixToMaskHost(a.prefix_len);
                active_subnets.push_back({ip_h & m, m});
            }
        }
    }

    bool src_in_active = false;
    bool adv_in_active = false;
    for (const auto& sn : active_subnets) {
        const bool s_hit = ((src_h & sn.mask) == sn.net);
        const bool a_hit = ((adv_h & sn.mask) == sn.net);
        if (s_hit && a_hit) {
            return advertised_ip;
        }
        if (s_hit) src_in_active = true;
        if (a_hit) adv_in_active = true;
    }

    // Peer advertised an unreachable VPN/Tun/secondary-NIC IP while UDP sourceIp is directly on our active LAN subnet
    if (src_in_active && !adv_in_active) {
        return source_ip;
    }
    // UDP sourceIp was NAT'd outside our subnet while peer's advertised IP is directly on our active LAN subnet
    if (adv_in_active && !src_in_active) {
        return advertised_ip;
    }
    return source_ip;
}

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

    std::wstring self_dev_id;
    {
        std::lock_guard<std::mutex> lock(g_beacon_mu);
        if (!g_beacon_cfg.device_id.empty()) {
            self_dev_id = detail::Utf8ToWide(CleanDeviceIdUtf8(g_beacon_cfg.device_id));
        }
    }
    if (self_dev_id.empty()) {
        self_dev_id = detail::Utf8ToWide(CleanDeviceIdUtf8(FallbackPersistentDeviceId()));
    }

    struct ProbeSocket {
        SOCKET sock = INVALID_SOCKET;
        std::wstring broadcast_ip;
        bool send_loopback = false;
    };
    std::vector<ProbeSocket> probes;

    auto create_probe_sock = [&](const std::wstring& bind_ip, const std::wstring& bcast_ip, bool send_loopback) {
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
        std::wstring eff_bcast = bcast_ip;
        if (eff_bcast.empty() && !bind_ip.empty()) {
            eff_bcast = ComputeDirectedBroadcastIp(bind_ip, 24);
        }
        probes.push_back({s, std::move(eff_bcast), send_loopback});
    };

    auto fire_all_probes = [&]() {
        const int plen = static_cast<int>(std::strlen(kProbeMsg));
        for (const auto& pr : probes) {
            in_addr sub_addr{};
            const bool has_sub = !pr.broadcast_ip.empty() &&
                                 pr.broadcast_ip != L"255.255.255.255" &&
                                 (InetPtonW(AF_INET, pr.broadcast_ip.c_str(), &sub_addr) == 1);
            for (uint16_t port : kDiscoveryPorts) {
                sockaddr_in dst{};
                dst.sin_family = AF_INET;
                dst.sin_port = htons(port);
                dst.sin_addr.s_addr = INADDR_BROADCAST;
                sendto(pr.sock, kProbeMsg, plen, 0, reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));

                if (has_sub) {
                    sockaddr_in sub{};
                    sub.sin_family = AF_INET;
                    sub.sin_port = htons(port);
                    sub.sin_addr = sub_addr;
                    sendto(pr.sock, kProbeMsg, plen, 0, reinterpret_cast<const sockaddr*>(&sub), sizeof(sub));
                }

                if (pr.send_loopback) {
                    sockaddr_in lo{};
                    lo.sin_family = AF_INET;
                    lo.sin_port = htons(port);
                    InetPtonA(AF_INET, "127.0.0.1", &lo.sin_addr);
                    sendto(pr.sock, kProbeMsg, plen, 0, reinterpret_cast<const sockaddr*>(&lo), sizeof(lo));
                }
            }
        }
    };

    bool probed_physical = false;
    for (const auto& a : adapters) {
        if (!a.is_virtual) {
            create_probe_sock(a.ip, a.broadcast_ip, false);
            probed_physical = true;
        }
    }
    if (!probed_physical) create_probe_sock(L"", L"", include_self);
    else if (include_self) create_probe_sock(L"", L"", true);

    fire_all_probes();

    std::set<std::wstring> seen;
    const int total_ms = std::max(150, timeout_ms);
    const auto t0 = std::chrono::steady_clock::now();
    const auto deadline = t0 + std::chrono::milliseconds(total_ms);
    const auto retry_at = t0 + std::chrono::milliseconds(350);
    bool retried = (total_ms <= 350);

    while (!probes.empty()) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) break;
        if (!retried && now >= retry_at) {
            fire_all_probes();
            retried = true;
        }

        auto wait_until = deadline;
        if (!retried && retry_at < wait_until) {
            wait_until = retry_at;
        }
        const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(wait_until - now).count();
        const long wait_ms = static_cast<long>(std::max<long long>(1, rem));

        fd_set rfds{};
        FD_ZERO(&rfds);
        for (const auto& pr : probes) FD_SET(pr.sock, &rfds);
        timeval tv{};
        tv.tv_sec = wait_ms / 1000;
        tv.tv_usec = (wait_ms % 1000) * 1000;
        const int sel = select(0, &rfds, nullptr, nullptr, &tv);
        if (sel < 0) break;
        if (sel == 0) continue;

        for (const auto& pr : probes) {
            if (!FD_ISSET(pr.sock, &rfds)) continue;
            char buf[768]{};
            sockaddr_in from{};
            int fromlen = sizeof(from);
            const int n = recvfrom(pr.sock, buf, static_cast<int>(sizeof(buf) - 1), 0,
                                   reinterpret_cast<sockaddr*>(&from), &fromlen);
            if (n <= 0) continue;
            buf[n] = '\0';
            std::string msg(buf, static_cast<size_t>(n));
            if (!msg.starts_with(kReplyPrefix)) continue;

            wchar_t ipbuf[64]{};
            if (!InetNtopW(AF_INET, &from.sin_addr, ipbuf, 64)) continue;
            const std::wstring source_ip(ipbuf);

            std::vector<std::string> parts;
            std::stringstream ss(msg.substr(std::strlen(kReplyPrefix)));
            std::string tok;
            while (std::getline(ss, tok, '|')) {
                parts.push_back(TrimAsciiToken(std::move(tok)));
            }
            if (parts.size() < 5) continue;

            const std::wstring adv_ip = (parts.size() >= 6 && !parts[5].empty() && parts[5] != "127.0.0.1")
                ? detail::Utf8ToWide(parts[5])
                : std::wstring{};
            const std::wstring ip = SelectReachablePeerIp(source_ip, adv_ip, adapters);

            std::wstring peer_dev_id;
            if (parts.size() >= 9 && !parts[8].empty()) {
                std::string raw_id = parts[8];
                std::string clean_id;
                clean_id.reserve(raw_id.size());
                for (char ch : raw_id) {
                    if (ch == '|' || ch == '\r' || ch == '\n' || ch == ' ' || ch == '\t') continue;
                    if (ch >= 'A' && ch <= 'Z') clean_id.push_back(static_cast<char>(ch - 'A' + 'a'));
                    else clean_id.push_back(ch);
                }
                peer_dev_id = detail::Utf8ToWide(clean_id);
            }

            if (!include_self) {
                if (self_ips.count(ip) > 0 || self_ips.count(source_ip) > 0 || ip.starts_with(L"127.")) {
                    continue;
                }
                if (!peer_dev_id.empty() && !self_dev_id.empty() && peer_dev_id == self_dev_id) {
                    continue;
                }
            }

            LanPeerInfo p;
            p.ip = ip;
            p.port = static_cast<uint16_t>(std::clamp(std::atoi(parts[0].c_str()), 0, 65535));
            p.require_auth = (parts[1] != "0");
            p.webdav_enabled = (parts[2] != "0");
            p.share_count = std::atoi(parts[3].c_str());
            p.device_name = detail::Utf8ToWide(parts[4]);
            if (parts.size() >= 8) {
                p.sftp_enabled = (parts[6] != "0");
                const int sp = std::atoi(parts[7].c_str());
                if (sp >= 1 && sp <= 65535) p.sftp_port = static_cast<uint16_t>(sp);
            }
            p.device_id = std::move(peer_dev_id);

            const uint16_t effective_port = (!p.webdav_enabled && p.sftp_enabled) ? p.sftp_port : p.port;
            const std::wstring dedup_ep = p.ip + L":" + std::to_wstring(effective_port);
            if (!seen.insert(dedup_ep).second) continue;
            if (!p.device_id.empty()) {
                const std::wstring dedup_id = L"id:" + p.device_id + L":" + std::to_wstring(effective_port);
                if (!seen.insert(dedup_id).second) continue;
            }
            peers.push_back(std::move(p));
        }
    }
    for (const auto& pr : probes) closesocket(pr.sock);
    return peers;
}

} // namespace blink::remote

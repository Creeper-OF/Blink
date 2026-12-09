#include "Blink/Remote/ShareServer.h"
#include "Blink/Remote/RemoteClient.h"
#include "RemoteInternal.h"

#include <iphlpapi.h>
#include <bcrypt.h>
#include <shlobj.h>

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <sstream>

namespace blink::remote {

namespace {

std::wstring ShareConfigPath() {
    wchar_t buf[MAX_PATH]{};
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, buf))) {
        std::wstring dir = std::wstring(buf) + L"\\BlinkV2";
        CreateDirectoryW(dir.c_str(), nullptr);
        return dir + L"\\shares.ini";
    }
    return L"shares.ini";
}

std::wstring DefaultDeviceName() {
    wchar_t name[MAX_COMPUTERNAME_LENGTH + 1]{};
    DWORD sz = MAX_COMPUTERNAME_LENGTH + 1;
    if (GetComputerNameW(name, &sz) && sz > 0) return name;
    return L"Blink-PC";
}

std::wstring ShareAccountCredKey() {
    return L"BlinkV2:ShareServer:Account";
}

std::wstring TrimWs(const std::wstring& s) {
    size_t a = 0;
    while (a < s.size() && (s[a] == L' ' || s[a] == L'\t' || s[a] == L'\r' || s[a] == L'\n')) ++a;
    size_t b = s.size();
    while (b > a && (s[b - 1] == L' ' || s[b - 1] == L'\t' || s[b - 1] == L'\r' || s[b - 1] == L'\n')) --b;
    return s.substr(a, b - a);
}

std::wstring StripTrailingSlash(std::wstring s) {
    while (!s.empty() && s.back() == L'/') s.pop_back();
    return s;
}

std::wstring SanitizeDeviceIdValue(const std::wstring& raw) {
    std::wstring out;
    out.reserve(raw.size());
    for (wchar_t ch : raw) {
        if (ch == L'|' || ch == L'\r' || ch == L'\n' || ch == L' ' || ch == L'\t') continue;
        out.push_back(static_cast<wchar_t>(towlower(ch)));
    }
    return out;
}

} // namespace

std::wstring GenerateShareToken() {
    uint8_t bytes[12]{};
    if (BCryptGenRandom(nullptr, bytes, sizeof(bytes), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
        const uint64_t t = static_cast<uint64_t>(GetTickCount64()) ^ (static_cast<uint64_t>(GetCurrentProcessId()) << 32);
        std::memcpy(bytes, &t, std::min(sizeof(bytes), sizeof(t)));
    }
    static constexpr wchar_t kHex[] = L"0123456789abcdef";
    std::wstring out;
    out.reserve(24);
    for (uint8_t b : bytes) {
        out.push_back(kHex[(b >> 4) & 0xF]);
        out.push_back(kHex[b & 0xF]);
    }
    return out;
}

std::wstring SanitizeShareAlias(const std::wstring& raw_name) {
    std::wstring s = TrimWs(raw_name);
    if (s.size() >= 2 && s[1] == L':' && (s.size() == 2 || (s.size() == 3 && (s[2] == L'\\' || s[2] == L'/')))) {
        return std::wstring(1, static_cast<wchar_t>(towupper(s[0]))) + L"_Drive";
    }
    while (!s.empty() && (s.back() == L'\\' || s.back() == L'/')) s.pop_back();
    const size_t sep = s.find_last_of(L"\\/");
    if (sep != std::wstring::npos && sep + 1 < s.size()) s = s.substr(sep + 1);
    std::wstring out;
    for (wchar_t ch : s) {
        if (ch == L'/' || ch == L'\\' || ch == L':' || ch == L'?' || ch == L'#' || ch == L'%' || ch == L'|') {
            out.push_back(L'_');
        } else {
            out.push_back(ch);
        }
    }
    if (out.empty()) out = L"Share";
    return out;
}

ShareConfig LoadShareConfig() {
    ShareConfig cfg;
    cfg.device_name = DefaultDeviceName();
    cfg.password = LoadRemoteCredential(ShareAccountCredKey());

    std::ifstream in(ShareConfigPath(), std::ios::binary);
    if (in) {
        std::string line_utf8;
        while (std::getline(in, line_utf8)) {
            const std::wstring line = TrimWs(detail::Utf8ToWide(line_utf8));
            if (line.empty() || line[0] == L'#' || line[0] == L';') continue;
            const size_t eq = line.find(L'=');
            if (eq == std::wstring::npos) continue;
            const std::wstring k = TrimWs(line.substr(0, eq));
            const std::wstring v = TrimWs(line.substr(eq + 1));

            if (k == L"enabled") cfg.enabled = (v == L"1" || v == L"true");
            else if (k == L"port") {
                const int p = _wtoi(v.c_str());
                if (p >= 1 && p <= 65535) cfg.port = static_cast<uint16_t>(p);
            } else if (k == L"enable_webdav") cfg.enable_webdav = (v != L"0" && v != L"false");
            else if (k == L"webdav_http_enabled") cfg.webdav_http_enabled = (v != L"0" && v != L"false");
            else if (k == L"webdav_https_enabled") cfg.webdav_https_enabled = (v != L"0" && v != L"false");
            else if (k == L"webdav_https_port") { const int p = _wtoi(v.c_str()); if (p >= 1 && p <= 65535) cfg.webdav_https_port = static_cast<uint16_t>(p); }
            else if (k == L"webdav_cert_source") cfg.webdav_cert_source = v;
            else if (k == L"enable_smb") cfg.enable_smb = (v == L"1" || v == L"true");
            else if (k == L"smb_port") { const int p = _wtoi(v.c_str()); if (p >= 1 && p <= 65535) cfg.smb_port = static_cast<uint16_t>(p); }
            else if (k == L"enable_ftp") cfg.enable_ftp = (v == L"1" || v == L"true");
            else if (k == L"ftp_port") { const int p = _wtoi(v.c_str()); if (p >= 1 && p <= 65535) cfg.ftp_port = static_cast<uint16_t>(p); }
            else if (k == L"ftp_pasv_min") { const int p = _wtoi(v.c_str()); if (p >= 1024 && p <= 65535) cfg.ftp_pasv_min = static_cast<uint16_t>(p); }
            else if (k == L"ftp_pasv_max") { const int p = _wtoi(v.c_str()); if (p >= 1024 && p <= 65535) cfg.ftp_pasv_max = static_cast<uint16_t>(p); }
            else if (k == L"ftp_idle_sec") { const int s = _wtoi(v.c_str()); if (s >= 30 && s <= 86400) cfg.ftp_idle_sec = static_cast<uint32_t>(s); }
            else if (k == L"enable_sftp") cfg.enable_sftp = (v == L"1" || v == L"true");
            else if (k == L"sftp_port") { const int p = _wtoi(v.c_str()); if (p >= 1 && p <= 65535) cfg.sftp_port = static_cast<uint16_t>(p); }
            else if (k == L"enable_nfs") cfg.enable_nfs = (v == L"1" || v == L"true");
            else if (k == L"nfs_port") { const int p = _wtoi(v.c_str()); if (p >= 1 && p <= 65535) cfg.nfs_port = static_cast<uint16_t>(p); }
            else if (k == L"enable_dlna") cfg.enable_dlna = (v == L"1" || v == L"true");
            else if (k == L"dlna_port") { const int p = _wtoi(v.c_str()); if (p >= 1 && p <= 65535) cfg.dlna_port = static_cast<uint16_t>(p); }
            else if (k == L"require_auth") cfg.require_auth = (v != L"0" && v != L"false");
            else if (k == L"username" && !v.empty()) cfg.username = v;
            else if (k == L"public_domain") cfg.public_domain = v;
            else if (k == L"device_name" && !v.empty()) cfg.device_name = v;
            else if (k == L"device_id" && !v.empty()) cfg.device_id = SanitizeDeviceIdValue(v);
            else if (k == L"bind_ip") cfg.bind_ip = v;
            else if (k == L"clipboard_sync_enabled") cfg.clipboard_sync_enabled = (v == L"1" || v == L"true");
            else if (k == L"clipboard_port") { const int p = _wtoi(v.c_str()); if (p >= 1024 && p <= 65535) cfg.clipboard_port = static_cast<uint16_t>(p); }
            else if (k == L"clipboard_room_key") cfg.clipboard_room_key = v;
            else if (k == L"clipboard_relay_url") cfg.clipboard_relay_url = v;
            else if (k == L"share") {
                // format: alias|ro|enabled|local_path
                std::vector<std::wstring> parts;
                size_t start = 0;
                for (int i = 0; i < 3; ++i) {
                    const size_t p = v.find(L'|', start);
                    if (p == std::wstring::npos) break;
                    parts.push_back(v.substr(start, p - start));
                    start = p + 1;
                }
                parts.push_back(v.substr(start));
                if (parts.size() == 4 && !parts[0].empty() && !parts[3].empty()) {
                    ShareItem it;
                    it.alias = parts[0];
                    it.read_only = (parts[1] != L"0");
                    it.enabled = (parts[2] != L"0");
                    it.local_path = parts[3];
                    cfg.shares.push_back(std::move(it));
                }
            } else if (k == L"temp_link") {
                // format: token|epoch|file_name|local_path
                std::vector<std::wstring> parts;
                size_t start = 0;
                for (int i = 0; i < 3; ++i) {
                    const size_t p = v.find(L'|', start);
                    if (p == std::wstring::npos) break;
                    parts.push_back(v.substr(start, p - start));
                    start = p + 1;
                }
                parts.push_back(v.substr(start));
                if (parts.size() == 4 && !parts[0].empty() && !parts[3].empty()) {
                    TempFileLink tl;
                    tl.token = parts[0];
                    tl.created_epoch = _wtoi64(parts[1].c_str());
                    tl.file_name = parts[2];
                    tl.local_path = parts[3];
                    cfg.temp_links.push_back(std::move(tl));
                }
            }
        }
        in.close();
    }

    if (cfg.device_id.empty()) {
        cfg.device_id = GenerateShareToken().substr(0, 16);
        SaveShareConfig(cfg);
    }
    return cfg;
}

bool SaveShareConfig(const ShareConfig& cfg) {
    if (!cfg.password.empty()) {
        SaveRemoteCredential(ShareAccountCredKey(), cfg.username, cfg.password);
    } else {
        DeleteRemoteCredential(ShareAccountCredKey());
    }

    std::wstring dev_id = SanitizeDeviceIdValue(cfg.device_id);
    if (dev_id.empty()) {
        dev_id = GenerateShareToken().substr(0, 16);
    }

    std::ofstream out(ShareConfigPath(), std::ios::binary | std::ios::trunc);
    if (!out) return false;

    auto wl = [&](const std::wstring& line) {
        const std::string u = detail::WideToUtf8(line);
        out.write(u.data(), static_cast<std::streamsize>(u.size()));
        out.write("\n", 1);
    };

    wl(L"# Blink v2 File Share Configuration");
    wl(L"enabled=" + std::wstring(cfg.enabled ? L"1" : L"0"));
    wl(L"port=" + std::to_wstring(cfg.port));
    wl(L"enable_webdav=" + std::wstring(cfg.enable_webdav ? L"1" : L"0"));
    wl(L"webdav_http_enabled=" + std::wstring(cfg.webdav_http_enabled ? L"1" : L"0"));
    wl(L"webdav_https_enabled=" + std::wstring(cfg.webdav_https_enabled ? L"1" : L"0"));
    wl(L"webdav_https_port=" + std::to_wstring(cfg.webdav_https_port));
    wl(L"webdav_cert_source=" + cfg.webdav_cert_source);
    wl(L"enable_smb=" + std::wstring(cfg.enable_smb ? L"1" : L"0"));
    wl(L"smb_port=" + std::to_wstring(cfg.smb_port));
    wl(L"enable_ftp=" + std::wstring(cfg.enable_ftp ? L"1" : L"0"));
    wl(L"ftp_port=" + std::to_wstring(cfg.ftp_port));
    wl(L"ftp_pasv_min=" + std::to_wstring(cfg.ftp_pasv_min));
    wl(L"ftp_pasv_max=" + std::to_wstring(cfg.ftp_pasv_max));
    wl(L"ftp_idle_sec=" + std::to_wstring(cfg.ftp_idle_sec));
    wl(L"enable_sftp=" + std::wstring(cfg.enable_sftp ? L"1" : L"0"));
    wl(L"sftp_port=" + std::to_wstring(cfg.sftp_port));
    wl(L"enable_nfs=" + std::wstring(cfg.enable_nfs ? L"1" : L"0"));
    wl(L"nfs_port=" + std::to_wstring(cfg.nfs_port));
    wl(L"enable_dlna=" + std::wstring(cfg.enable_dlna ? L"1" : L"0"));
    wl(L"dlna_port=" + std::to_wstring(cfg.dlna_port));
    wl(L"require_auth=" + std::wstring(cfg.require_auth ? L"1" : L"0"));
    wl(L"username=" + (cfg.username.empty() ? L"blink" : cfg.username));
    wl(L"public_domain=" + cfg.public_domain);
    wl(L"device_name=" + (cfg.device_name.empty() ? DefaultDeviceName() : cfg.device_name));
    wl(L"device_id=" + dev_id);
    wl(L"bind_ip=" + cfg.bind_ip);
    wl(L"clipboard_sync_enabled=" + std::wstring(cfg.clipboard_sync_enabled ? L"1" : L"0"));
    wl(L"clipboard_port=" + std::to_wstring(cfg.clipboard_port));
    wl(L"clipboard_room_key=" + cfg.clipboard_room_key);
    wl(L"clipboard_relay_url=" + cfg.clipboard_relay_url);

    for (const auto& s : cfg.shares) {
        wl(L"share=" + s.alias + L"|" + (s.read_only ? L"1" : L"0") + L"|" +
           (s.enabled ? L"1" : L"0") + L"|" + s.local_path);
    }
    for (const auto& t : cfg.temp_links) {
        wl(L"temp_link=" + t.token + L"|" + std::to_wstring(t.created_epoch) + L"|" +
           t.file_name + L"|" + t.local_path);
    }
    return out.good();
}

bool IsVirtualAdapterName(const std::wstring& friendly, const std::wstring& desc) {
    std::wstring low = friendly + L" " + desc;
    for (auto& ch : low) ch = static_cast<wchar_t>(towlower(ch));

    // Allow Windows Mobile Hotspot / Wi-Fi Direct / Hosted Network adapters (e.g. 192.168.137.x)
    // whose driver description contains "Microsoft Wi-Fi Direct Virtual Adapter".
    if (low.find(L"wi-fi direct") != std::wstring::npos ||
        low.find(L"wifi direct") != std::wstring::npos ||
        low.find(L"hosted network") != std::wstring::npos) {
        return false;
    }

    static constexpr const wchar_t* kVirtTokens[] = {
        L"vmware", L"vmnet", L"virtualbox", L"vbox", L"hyper-v", L"vethernet",
        L"wsl", L"loopback", L"virtual", L"tap-", L"wintun", L"tun", L"wireguard",
        L"zerotier", L"tailscale", L"radmin", L"clash", L"mihomo", L"sing-box",
        L"npcap", L"bluetooth", L"docker", L"vpn"
    };
    for (const auto* tok : kVirtTokens) {
        if (low.find(tok) != std::wstring::npos) return true;
    }
    return false;
}

std::wstring ComputeDirectedBroadcastIp(const std::wstring& ipv4, uint8_t prefix_len) {
    detail::EnsureNetStackInit();
    in_addr addr{};
    if (InetPtonW(AF_INET, ipv4.c_str(), &addr) != 1) return {};
    const uint8_t plen = (prefix_len >= 1 && prefix_len <= 32) ? prefix_len : 24;
    const uint32_t ip_h = ntohl(addr.s_addr);
    const uint32_t mask_h = (plen >= 32) ? 0xFFFFFFFFu : (0xFFFFFFFFu << (32 - plen));
    const uint32_t bcast_h = (ip_h & mask_h) | (~mask_h);
    in_addr baddr{};
    baddr.s_addr = htonl(bcast_h);
    wchar_t buf[64]{};
    if (!InetNtopW(AF_INET, &baddr, buf, 64)) return {};
    return std::wstring(buf);
}

std::vector<LanAdapterInfo> EnumerateLanAdapters() {
    std::vector<LanAdapterInfo> result;
    ULONG buflen = 32768;
    std::vector<uint8_t> buf(buflen);
    auto* addrs = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
    const ULONG flags = GAA_FLAG_INCLUDE_GATEWAYS | GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    ULONG rc = GetAdaptersAddresses(AF_INET, flags, nullptr, addrs, &buflen);
    if (rc == ERROR_BUFFER_OVERFLOW) {
        buf.resize(buflen);
        addrs = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
        rc = GetAdaptersAddresses(AF_INET, flags, nullptr, addrs, &buflen);
    }
    if (rc != NO_ERROR) return result;

    for (auto* a = addrs; a; a = a->Next) {
        if (a->OperStatus != IfOperStatusUp) continue;
        if (a->IfType == IF_TYPE_SOFTWARE_LOOPBACK || a->IfType == IF_TYPE_TUNNEL) continue;
        const std::wstring fname = a->FriendlyName ? a->FriendlyName : L"";
        const std::wstring desc = a->Description ? a->Description : L"";
        const bool has_gw = (a->FirstGatewayAddress != nullptr);
        const bool is_virt = IsVirtualAdapterName(fname, desc);
        for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
            if (!u->Address.lpSockaddr || u->Address.lpSockaddr->sa_family != AF_INET) continue;
            auto* sin = reinterpret_cast<sockaddr_in*>(u->Address.lpSockaddr);
            wchar_t ipbuf[64]{};
            if (InetNtopW(AF_INET, &sin->sin_addr, ipbuf, 64)) {
                std::wstring ip(ipbuf);
                if (!ip.starts_with(L"127.") && !ip.starts_with(L"169.254.")) {
                    const uint8_t plen = (u->OnLinkPrefixLength >= 1 && u->OnLinkPrefixLength <= 32)
                        ? static_cast<uint8_t>(u->OnLinkPrefixLength)
                        : 24;
                    std::wstring bcast = ComputeDirectedBroadcastIp(ip, plen);
                    result.push_back({
                        fname.empty() ? desc : fname,
                        desc,
                        std::move(ip),
                        has_gw,
                        is_virt,
                        plen,
                        std::move(bcast)
                    });
                }
            }
        }
    }
    // Sort: physical + gateway first -> physical (incl. Wi-Fi Direct hotspot) -> virtual + gateway -> virtual
    std::stable_sort(result.begin(), result.end(), [](const LanAdapterInfo& a, const LanAdapterInfo& b) {
        auto score = [](const LanAdapterInfo& x) {
            int s = 0;
            if (!x.is_virtual) s += 100;
            if (x.has_gateway) s += 50;
            if (x.ip.starts_with(L"192.168.") || x.ip.starts_with(L"10.")) s += 10;
            return s;
        };
        return score(a) > score(b);
    });
    return result;
}

std::vector<std::wstring> GetLocalLanIpv4Addresses() {
    std::vector<std::wstring> result;
    for (const auto& a : EnumerateLanAdapters()) result.push_back(a.ip);
    return result;
}

std::wstring PickPrimaryLanIp(const std::wstring& preferred_ip) {
    const auto adapters = EnumerateLanAdapters();
    if (!preferred_ip.empty()) {
        for (const auto& a : adapters) {
            if (a.ip == preferred_ip) return a.ip;
        }
        return preferred_ip;
    }
    return adapters.empty() ? L"127.0.0.1" : adapters.front().ip;
}

std::wstring BuildShareLanUrl(const ShareConfig& cfg, const std::wstring& sub_path, bool webdav_endpoint) {
    const std::wstring base = L"http://" + PickPrimaryLanIp(cfg.bind_ip) + L":" + std::to_wstring(cfg.port);
    const std::wstring prefix = webdav_endpoint ? L"/dav" : L"/browse";
    if (sub_path.empty() || sub_path == L"/") return base + prefix + L"/";
    std::wstring enc = detail::UrlEncodePath(sub_path.front() == L'/' ? sub_path : (L"/" + sub_path));
    return base + prefix + enc;
}

std::wstring BuildSharePublicUrl(const ShareConfig& cfg, const std::wstring& sub_path, bool webdav_endpoint) {
    std::wstring dom = TrimWs(cfg.public_domain);
    if (dom.empty()) return {};
    if (!dom.starts_with(L"http://") && !dom.starts_with(L"https://")) {
        dom = L"http://" + dom;
    }
    dom = StripTrailingSlash(dom);
    const std::wstring prefix = webdav_endpoint ? L"/dav" : L"/browse";
    if (sub_path.empty() || sub_path == L"/") return dom + prefix + L"/";
    std::wstring enc = detail::UrlEncodePath(sub_path.front() == L'/' ? sub_path : (L"/" + sub_path));
    return dom + prefix + enc;
}

std::wstring BuildTempLinkLanUrl(const ShareConfig& cfg, const TempFileLink& link) {
    return L"http://" + PickPrimaryLanIp(cfg.bind_ip) + L":" + std::to_wstring(cfg.port) +
           L"/t/" + link.token + L"/" + detail::UrlEncodePath(link.file_name);
}

std::wstring BuildTempLinkPublicUrl(const ShareConfig& cfg, const TempFileLink& link) {
    std::wstring dom = TrimWs(cfg.public_domain);
    if (dom.empty()) return {};
    if (!dom.starts_with(L"http://") && !dom.starts_with(L"https://")) {
        dom = L"http://" + dom;
    }
    dom = StripTrailingSlash(dom);
    return dom + L"/t/" + link.token + L"/" + detail::UrlEncodePath(link.file_name);
}

} // namespace blink::remote

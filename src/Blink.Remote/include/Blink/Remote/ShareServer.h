#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace blink::remote {

struct ShareItem {
    std::wstring alias;      // URL segment name, e.g. "Movies" or "D_Drive"
    std::wstring local_path; // Local folder or drive root, e.g. "D:\\Videos" or "D:\\"
    bool read_only = true;
    bool enabled = true;
};

struct TempFileLink {
    std::wstring token;      // 32-char random hex token
    std::wstring file_name;  // Display filename for browser download
    std::wstring local_path; // Full local file path
    int64_t created_epoch = 0;
};

struct ShareConfig {
    bool enabled = false;           // Master toggle: only serves & discoverable when true
    uint16_t port = 52440;          // Customizable TCP port
    bool enable_webdav = true;      // True: WebDAV + Browser UI; False: Browser download only
    bool require_auth = true;       // ON by default; user must uncheck to allow passwordless sharing
    std::wstring username = L"blink";
    std::wstring password;          // Independent Blink account stored in Windows Credential Manager
    std::wstring public_domain;     // Optional custom domain/URL for NAT traversal (e.g. https://nas.me:8443)
    std::wstring device_name;       // Shown in LAN discovery & browser header
    std::vector<ShareItem> shares;
    std::vector<TempFileLink> temp_links;
};

struct LanPeerInfo {
    std::wstring device_name;
    std::wstring ip;
    uint16_t port = 52440;
    bool require_auth = true;
    bool webdav_enabled = true;
    int share_count = 0;
};

// Persistence (%LOCALAPPDATA%\BlinkV2\shares.ini + Windows Credential Manager)
ShareConfig LoadShareConfig();
bool SaveShareConfig(const ShareConfig& cfg);
std::wstring GenerateShareToken();
std::wstring SanitizeShareAlias(const std::wstring& raw_name);

// Network & URL helpers
std::vector<std::wstring> GetLocalLanIpv4Addresses();
std::wstring PickPrimaryLanIp();
std::wstring BuildShareLanUrl(const ShareConfig& cfg, const std::wstring& sub_path, bool webdav_endpoint);
std::wstring BuildSharePublicUrl(const ShareConfig& cfg, const std::wstring& sub_path, bool webdav_endpoint);
std::wstring BuildTempLinkLanUrl(const ShareConfig& cfg, const TempFileLink& link);
std::wstring BuildTempLinkPublicUrl(const ShareConfig& cfg, const TempFileLink& link);

// Built-in HTTP + WebDAV + Browser Download Share Server (thread-safe singleton)
bool StartOrUpdateShareServer(const ShareConfig& cfg, std::wstring* out_err = nullptr);
void StopShareServer();
bool IsShareServerRunning();
uint16_t ActiveShareServerPort();

// LAN Peer Discovery (UDP port 52441; only replies when ShareConfig::enabled == true)
std::vector<LanPeerInfo> DiscoverLanPeers(int timeout_ms = 800);

} // namespace blink::remote

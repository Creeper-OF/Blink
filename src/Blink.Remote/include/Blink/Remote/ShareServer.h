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
    uint16_t port = 52440;          // WebDAV / HTTP customizable TCP port
    bool enable_webdav = true;      // WebDAV + Browser UI service switch
    bool webdav_http_enabled = true;  // WebDAV HTTP toggle (default ON, can be unchecked)
    bool webdav_https_enabled = true; // WebDAV HTTPS reverse-proxy marker
    uint16_t webdav_https_port = 52443;
    std::wstring webdav_cert_source;  // Local cert path or http(s):// network URL
    bool enable_smb = false;        // SMB protocol switch (native Windows SMB info)
    uint16_t smb_port = 445;
    bool enable_ftp = false;        // Built-in FTP server switch
    uint16_t ftp_port = 2121;
    uint16_t ftp_pasv_min = 55536;
    uint16_t ftp_pasv_max = 55899;
    uint32_t ftp_idle_sec = 900;
    bool enable_sftp = false;       // SFTP server switch (config persisted)
    uint16_t sftp_port = 2222;
    bool enable_nfs = false;        // NFS server switch (config persisted)
    uint16_t nfs_port = 2049;
    bool enable_dlna = false;       // DLNA media server switch (config persisted)
    uint16_t dlna_port = 8200;
    bool require_auth = true;       // ON by default; user must uncheck to allow passwordless sharing
    std::wstring username = L"blink";
    std::wstring password;          // Independent Blink account stored in Windows Credential Manager
    std::wstring public_domain;     // Optional custom domain/URL for NAT traversal (e.g. https://nas.me:8443)
    std::wstring device_name;       // Shown in LAN discovery & browser header
    std::wstring device_id;         // Persistent 16-char lowercase hex device ID (shares.ini)
    std::wstring bind_ip;           // Empty = auto-select best physical LAN NIC; non-empty = pinned NIC IPv4
    bool clipboard_sync_enabled = false; // Stage D: opt-in LAN / relay clipboard sharing
    uint16_t clipboard_port = 52442;
    std::wstring clipboard_room_key;     // Optional room passphrase (SHA-256 matched)
    std::wstring clipboard_relay_url;    // Optional public relay URL for cross-network sync
    std::vector<ShareItem> shares;
    std::vector<TempFileLink> temp_links;
};

struct LanAdapterInfo {
    std::wstring name;         // Friendly adapter name (e.g. "WLAN", "以太网", "本地连接* 10")
    std::wstring description;  // Hardware/driver description
    std::wstring ip;           // IPv4 address
    bool has_gateway = false;
    bool is_virtual = false;
    uint8_t prefix_len = 24;   // CIDR prefix length from OnLinkPrefixLength (1..32)
    std::wstring broadcast_ip; // Directed subnet broadcast IPv4 computed from prefix_len
};

struct LanPeerInfo {
    std::wstring device_name;
    std::wstring device_id;    // Optional 9th field of BLINK_PEER_V1 (16-char lowercase hex)
    std::wstring ip;
    uint16_t port = 52440;
    bool require_auth = true;
    bool webdav_enabled = true;
    bool sftp_enabled = false;
    uint16_t sftp_port = 2222;
    int share_count = 0;
};

// Persistence (%LOCALAPPDATA%\BlinkV2\shares.ini + Windows Credential Manager)
ShareConfig LoadShareConfig();
bool SaveShareConfig(const ShareConfig& cfg);
std::wstring GenerateShareToken();
std::wstring SanitizeShareAlias(const std::wstring& raw_name);

// Network & URL helpers
bool IsVirtualAdapterName(const std::wstring& friendly, const std::wstring& desc);
std::wstring ComputeDirectedBroadcastIp(const std::wstring& ipv4, uint8_t prefix_len);
std::wstring SelectReachablePeerIp(const std::wstring& source_ip,
                                   const std::wstring& advertised_ip,
                                   const std::vector<LanAdapterInfo>& adapters);
std::vector<LanAdapterInfo> EnumerateLanAdapters();
std::vector<std::wstring> GetLocalLanIpv4Addresses();
std::wstring PickPrimaryLanIp(const std::wstring& preferred_ip = L"");
std::wstring BuildShareLanUrl(const ShareConfig& cfg, const std::wstring& sub_path, bool webdav_endpoint);
std::wstring BuildSharePublicUrl(const ShareConfig& cfg, const std::wstring& sub_path, bool webdav_endpoint);
std::wstring BuildTempLinkLanUrl(const ShareConfig& cfg, const TempFileLink& link);
std::wstring BuildTempLinkPublicUrl(const ShareConfig& cfg, const TempFileLink& link);

// Built-in HTTP + WebDAV + Browser Download Share Server (thread-safe singleton)
bool StartOrUpdateShareServer(const ShareConfig& cfg, std::wstring* out_err = nullptr);
void StopShareServer();
bool IsShareServerRunning();
uint16_t ActiveShareServerPort();
void ClearShareServerThumbCache();
size_t ShareServerThumbCacheCount();
void ResetSftpServerReadPayloadBytes();
uint64_t GetSftpServerReadPayloadBytes();

// LAN Peer Discovery (UDP candidate ports 52441, 52451, 52461; only replies when ShareConfig::enabled == true)
std::vector<uint16_t> LanDiscoveryCandidatePorts();
uint16_t ActiveLanBeaconPort();
std::vector<LanPeerInfo> DiscoverLanPeers(int timeout_ms = 1500, bool include_self = false);

} // namespace blink::remote

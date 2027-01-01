#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace blink::remote {

enum class RemoteProtocol : uint8_t {
    WebDav = 0,
    Sftp = 1,
    Smb = 2
};

enum class RemoteConnState : uint8_t {
    Idle = 0,
    Connected,
    Syncing,
    OfflineCached,
    NotFound,
    Error
};

struct RemoteProfile {
    std::wstring name;
    RemoteProtocol protocol = RemoteProtocol::WebDav;
    std::wstring endpoint;           // WebDAV URL or SFTP/SMB host
    uint16_t port = 0;               // 0 = protocol default (443/80/22/445)
    std::wstring username;
    std::wstring password;           // Stored securely via Windows Credential Manager
    std::wstring key_path;           // Optional SSH private key path
    std::wstring ssh_client_path;    // Legacy optional path
    std::wstring remote_root = L"/"; // Initial remote directory or SMB share name
    bool allow_http = true;          // Opt-in LAN HTTP for home NAS / Alist
    bool allow_self_signed = false;  // Opt-in self-signed / private CA certificate trust
    std::wstring device_id;          // Optional Blink LAN peer device_id for DHCP IP/port auto-migration
};

struct RemoteEntry {
    std::wstring name;
    std::wstring remote_path;
    bool is_directory = false;
    uint64_t size_bytes = 0;
    std::wstring modified_text;
    uint64_t modified_ft = 0;        // Windows FILETIME 64-bit (100-ns ticks since 1601-01-01 UTC)
};

struct ResolvedWebDavEndpoint {
    bool ok = false;
    bool is_https = false;
    std::wstring host;
    uint16_t port = 80;
    std::wstring base_path;          // Normalized mount prefix, e.g. "/" or "/dav"
};

struct RemoteOpResult {
    bool ok = false;
    bool not_found = false;          // True if remote dir/file no longer exists on server
    bool disconnected = false;       // True if network/socket error (keep showing offline cache!)
    bool auth_failed = false;        // True on WebDAV HTTP 401 or SFTP authentication failure
    uint32_t status_code = 0;
    double elapsed_ms = 0.0;
    std::wstring message;
    std::vector<RemoteEntry> entries;
};

struct RemotePartialReadResult {
    bool ok = false;
    bool not_found = false;
    bool disconnected = false;
    bool auth_failed = false;
    bool is_complete_file = false;   // True when `bytes` holds the entire remote file (0..EOF)
    uint32_t status_code = 0;
    uint64_t total_file_size = 0;    // Total remote file size when reported by Content-Range / SFTP fstat
    std::string bytes;
};

struct RemoteHeaderOrFullResult {
    bool ok = false;
    bool not_found = false;
    bool disconnected = false;
    bool auth_failed = false;
    bool cancelled = false;
    bool stopped_after_header = false;
    bool is_complete_file = false;
    uint32_t status_code = 0;
    uint64_t total_file_size = 0;
    uint64_t wire_bytes_transferred = 0;
    std::string bytes;
};

// Return true to continue reading the remaining tail [header_bytes.size()..EOF) with zero re-download;
// return false when the header prefix already satisfied decoding (e.g. EXIF APP1 IFD1 hit).
using RemoteHeaderInspectCallback = std::function<bool(const std::string& header_bytes,
                                                       bool is_complete_file,
                                                       uint64_t total_file_size)>;

// Optional streaming transfer progress callback (bytes_done, bytes_total). Return false to cancel.
using RemoteProgressCallback = std::function<bool(uint64_t bytes_done, uint64_t bytes_total)>;

// Optional UI-thread SSH host-key verification callback (prevents background mutex deadlocks).
using SshHostKeyPromptCallback = std::function<bool(const std::wstring& endpoint,
                                                    uint16_t port,
                                                    const std::wstring& fingerprint,
                                                    const std::wstring& old_fingerprint,
                                                    bool changed)>;
void SetSshHostKeyPromptCallback(SshHostKeyPromptCallback cb);

// Unified WebDAV endpoint & HTTP/Unix timestamp helpers
ResolvedWebDavEndpoint ResolveWebDavEndpoint(const RemoteProfile& prof);
uint64_t ParseHttpTimeToFileTime(const std::wstring& http_time);
uint64_t UnixSecondsToFileTime(uint64_t unix_sec);

enum class WebDavThumbCapability : uint8_t {
    Unknown = 0,
    Supported = 1,
    Unsupported = 2
};

enum class WebDavThumbFetchOutcome : uint8_t {
    Hit = 0,               // HTTP 200..299 + X-Blink-Thumb: 1 -> image_bytes populated (<= 2 MiB)
    NoThumbOnServer = 1,   // X-Blink-Thumb: 0 (e.g. HTTP 404) -> server supports blink_thumb, file has no thumb
    UnsupportedServer = 2, // 200..299 without X-Blink-Thumb: 1, or 400/405/501 -> aborted 0-body & circuit-broken
    NetworkOrAuthError = 3 // Network/auth/transient error -> capability state preserved
};

struct WebDavThumbFetchResult {
    WebDavThumbFetchOutcome outcome = WebDavThumbFetchOutcome::NetworkOrAuthError;
    uint32_t http_status = 0;
    std::string content_type;
    std::string image_bytes;
};

WebDavThumbCapability GetWebDavThumbCapability(const RemoteProfile& prof);
void ResetWebDavThumbCapabilityCache();
WebDavThumbFetchResult WebDavFetchBlinkThumbnail(const RemoteProfile& prof,
                                                 const std::wstring& remote_path,
                                                 int target_px = 240);

// WebDAV (WinHTTP with persistent Keep-Alive session/connection pool)
RemoteOpResult WebDavList(const RemoteProfile& prof, const std::wstring& remote_dir);
RemoteOpResult WebDavDownload(const RemoteProfile& prof, const std::wstring& remote_path,
                              const std::wstring& local_file, bool allow_overwrite = true);
RemoteOpResult WebDavUpload(const RemoteProfile& prof, const std::wstring& local_file,
                            const std::wstring& remote_path, bool allow_overwrite = true);
RemoteOpResult WebDavMakeDir(const RemoteProfile& prof, const std::wstring& remote_dir);
RemoteOpResult WebDavDelete(const RemoteProfile& prof, const std::wstring& remote_path);
RemoteOpResult WebDavMove(const RemoteProfile& prof, const std::wstring& src_remote_path,
                          const std::wstring& dst_remote_path, bool allow_overwrite = true);
RemoteOpResult WebDavCopy(const RemoteProfile& prof, const std::wstring& src_remote_path,
                          const std::wstring& dst_remote_path, bool allow_overwrite = true);

// Native Persistent libssh2 (WinCNG) SFTP Engine (zero subprocesses, 15-40ms readdir, adaptive 4-LAN / 2-WAN read pool)
bool IsSafeSshToken(const std::wstring& token);
size_t EffectiveSftpReadPoolLaneLimit(const std::wstring& endpoint);
std::wstring NormalizeRemotePath(const std::wstring& raw);
bool IsRemoteLocationUri(const std::wstring& raw_input);
std::wstring FormatRemoteLocationUri(const RemoteProfile& prof, const std::wstring& remote_dir);
bool TryParseRemoteLocationUri(const std::wstring& raw_input,
                               const std::vector<RemoteProfile>& profiles,
                               int fallback_remote_idx,
                               int& out_remote_idx,
                               std::wstring& out_remote_dir,
                               std::wstring* out_host_token = nullptr);
RemoteOpResult SftpList(const RemoteProfile& prof, const std::wstring& remote_dir, bool force_refresh = false);
RemoteOpResult SftpDownload(const RemoteProfile& prof, const std::wstring& remote_path,
                            const std::wstring& local_file, RemoteProgressCallback progress = nullptr,
                            bool allow_overwrite = true);
RemoteOpResult SftpUpload(const RemoteProfile& prof, const std::wstring& local_file,
                          const std::wstring& remote_path, RemoteProgressCallback progress = nullptr,
                          bool allow_overwrite = true);
RemoteOpResult SftpMakeDir(const RemoteProfile& prof, const std::wstring& remote_dir);
RemoteOpResult SftpDelete(const RemoteProfile& prof, const std::wstring& remote_path, bool is_dir);
RemoteOpResult SftpRename(const RemoteProfile& prof, const std::wstring& src_remote_path,
                          const std::wstring& dst_remote_path, bool allow_overwrite = false);
void ShutdownRemoteSessions();

// Fast partial prefix read (HTTP Range: bytes=0-<max_bytes-1> on WebDAV, pooled partial SFTP read on SFTP).
// Aborts immediately after `max_bytes` even if a naive HTTP server ignores `Range` and replies 200 OK!
RemotePartialReadResult RemoteReadHeaderBytes(const RemoteProfile& prof,
                                              const std::wstring& remote_path,
                                              size_t max_bytes = 131072,
                                              uint64_t known_file_size = 0);

// Zero-redundancy header probe + seamless in-place tail resume (single SFTP handle / HTTP Range: bytes=<off>-).
RemoteHeaderOrFullResult RemoteReadHeaderOrResumeFull(
    const RemoteProfile& prof,
    const std::wstring& remote_path,
    size_t header_bytes,
    uint64_t max_full_bytes,
    uint64_t known_file_size,
    const RemoteHeaderInspectCallback& should_resume_full,
    RemoteProgressCallback progress = nullptr);

// In-memory & zero-%TEMP% 64-128 KB streaming pipeline transfers
RemoteOpResult RemoteDownloadToMemory(const RemoteProfile& prof, const std::wstring& remote_path,
                                      std::string& out_bytes, uint64_t max_bytes = 32ULL * 1024 * 1024,
                                      RemoteProgressCallback progress = nullptr);
RemoteOpResult RemoteUploadBytes(const RemoteProfile& prof, const void* data, size_t len,
                                 const std::wstring& remote_path, bool allow_overwrite = true);
RemoteOpResult RemoteBridgeStreamCopy(const RemoteProfile& src_prof, const std::wstring& src_remote_path,
                                      const RemoteProfile& dst_prof, const std::wstring& dst_remote_path,
                                      bool allow_overwrite = true, RemoteProgressCallback progress = nullptr);

// Optional WinFsp on-demand chunk-streaming virtual mount (zero 127.0.0.1 port, 100% UWP + Win32 compatible!)
// Dynamically loads winfsp-x64.dll at runtime so Blink remains zero-dependency when WinFsp is absent.
bool IsWinFspAvailable();
std::wstring RegisterWinFspVirtualFile(const RemoteProfile& prof, const std::wstring& remote_path,
                                       const std::wstring& file_name, uint64_t known_size = 0);
void ShutdownWinFspMount();

// Optional full-tree WinFsp local drive mount (RaiDrive-style) for WebDAV / SFTP profiles.
struct MountedDriveInfo {
    std::wstring profile_name;
    std::wstring drive_letter; // e.g. L"Z:"
};
bool MountRemoteDrive(const RemoteProfile& prof, std::wstring& out_drive_letter,
                      std::wstring* out_err = nullptr, const std::wstring& preferred_drive = L"");
bool UnmountRemoteDrive(const std::wstring& profile_name);
std::wstring GetMountedRemoteDriveLetter(const std::wstring& profile_name);
std::vector<MountedDriveInfo> ListMountedRemoteDrives();
void UnmountAllRemoteDrives();
bool IsPathOnMountedRemoteDrive(const std::wstring& local_path);
std::wstring ResolveMountedLaunchPath(const std::wstring& local_path);
std::wstring ResolveRemoteToMountedLocalPath(const std::wstring& profile_name, const std::wstring& remote_path);
void* ExtractRemoteExeOrIcoIcon(const RemoteProfile& prof, const std::wstring& remote_path, bool large);
void SetMountDebugLogEnabled(bool enabled);
bool IsMountDebugLogEnabled();
void AppendMountDebugLog(const std::wstring& msg);

// Local loopback HTTP/1.1 Range streaming proxy fallback (used when WinFsp is not installed)
bool IsStreamableMediaExtension(const std::wstring& file_name);
std::wstring RegisterRemoteStreamUrl(const RemoteProfile& prof, const std::wstring& remote_path,
                                     const std::wstring& file_name, uint64_t known_size = 0);
void ShutdownRemoteStreamProxy();

// SMB (Windows UNC Share via WNetAddConnection2W)
bool SmbConnectShare(const RemoteProfile& prof, std::wstring& out_unc, std::wstring* out_err = nullptr);

// Persistent Disk-Backed Directory Cache (%LOCALAPPDATA%\BlinkV2\remote_cache.dat, magic BRC2)
std::wstring RemoteCacheKey(const RemoteProfile& prof, const std::wstring& remote_dir);
bool LoadCachedRemoteDir(const RemoteProfile& prof, const std::wstring& remote_dir,
                         std::vector<RemoteEntry>& out_entries);
void SaveCachedRemoteDir(const RemoteProfile& prof, const std::wstring& remote_dir,
                         const std::vector<RemoteEntry>& entries);
void RemoveCachedRemoteDir(const RemoteProfile& prof, const std::wstring& remote_dir);
void RemoveCachedProfileDirs(const RemoteProfile& prof);
void MigrateCachedProfileDirs(const RemoteProfile& old_prof, const RemoteProfile& new_prof);
void ClearRemoteListCache();

// Persistent Verified Remote-to-Local Saved File Registry (%LOCALAPPDATA%\BlinkV2\remote_saved.dat)
// Tracks (peer_key + remote_path + size_bytes + modified_ft) -> verified local copy for 0-network open & UI badge,
// plus 256 MB LRU preview/large-file temporary disk cache (%LOCALAPPDATA%\BlinkV2\remote_preview_cache).
std::wstring RemotePeerKey(const RemoteProfile& prof);
void RegisterSavedRemoteFile(const RemoteProfile& prof, const std::wstring& remote_path,
                             uint64_t remote_size, uint64_t remote_modified_ft,
                             const std::wstring& local_path);
void RegisterSavedRemoteFileSnapshot(const RemoteProfile& prof, const std::wstring& remote_path,
                                     uint64_t remote_size, uint64_t remote_modified_ft,
                                     const std::wstring& local_path,
                                     uint64_t local_size, uint64_t local_write_ft);
bool ResolveVerifiedSavedRemoteFile(const RemoteProfile& prof, const std::wstring& remote_path,
                                    uint64_t remote_size, uint64_t remote_modified_ft,
                                    std::wstring& out_local_path);
void RemoveSavedRemoteFile(const RemoteProfile& prof, const std::wstring& remote_path);
void RenameSavedRemoteFile(const RemoteProfile& prof, const std::wstring& old_remote_path,
                           const std::wstring& new_remote_path);
void MigrateSavedRemotePeer(const RemoteProfile& old_prof, const RemoteProfile& new_prof);
void PruneInvalidSavedRemoteFiles();

std::wstring BuildRemoteEditLocalPath(const std::wstring& cache_root_dir,
                                      const RemoteProfile& prof,
                                      const std::wstring& remote_path,
                                      const std::wstring& file_name);
std::wstring GetRemotePreviewCacheDir();
std::wstring BuildRemotePreviewCachePath(const RemoteProfile& prof, const std::wstring& remote_path,
                                         const std::wstring& file_name, uint64_t size_bytes, uint64_t modified_ft);
void PruneRemotePreviewCache(uint64_t max_bytes = 256ULL * 1024ULL * 1024ULL);
void ClearRemotePreviewCache();

// Live Remote File Edit Write-Back & Sync Engine (auto-uploads in-place Ctrl+S & atomic rename saves)
struct RemoteEditSyncEvent {
    int remote_idx = -1;
    RemoteProfile profile;
    std::wstring remote_path;
    std::wstring file_name;
    std::wstring local_path;
    uint64_t synced_size_bytes = 0;
    uint64_t synced_modified_ft = 0;
    bool ok = false;
    bool auth_failed = false;
    std::wstring error_message;
};
using RemoteEditSyncCallback = std::function<void(const RemoteEditSyncEvent&)>;

void SetRemoteEditSyncCallback(RemoteEditSyncCallback cb);
void NotifyRemoteEditSyncedExternal(const RemoteEditSyncEvent& ev);
void WatchOpenedRemoteFile(int remote_idx, const RemoteProfile& prof,
                           const std::wstring& remote_path,
                           const std::wstring& file_name,
                           const std::wstring& local_path,
                           uint32_t settle_ms = 220);
bool TryGetActiveWatchedRemoteEditPath(const RemoteProfile& prof,
                                       const std::wstring& remote_path,
                                       std::wstring& out_local_path);
bool IsActivelyWatchedRemoteEditFile(const std::wstring& local_path);
void NotifyWatchedRemoteFileRenamed(const RemoteProfile& prof,
                                    const std::wstring& old_remote_path,
                                    const std::wstring& new_remote_path);
void UnwatchRemoteFile(const RemoteProfile& prof, const std::wstring& remote_path);
void ClearWatchedRemoteEditsForProfile(const RemoteProfile& prof);
void MigrateWatchedRemoteEditsProfile(const RemoteProfile& old_prof,
                                      const RemoteProfile& new_prof,
                                      int new_remote_idx = -1);
void TriggerImmediateRemoteEditSync();
size_t FlushAllDirtyRemoteEditsSync();
void ShutdownRemoteEditSync(bool flush_dirty = true);

// Unified dispatchers
RemoteOpResult RemoteList(const RemoteProfile& prof, const std::wstring& remote_dir, bool force_refresh = false);
RemoteOpResult RemoteDownload(const RemoteProfile& prof, const std::wstring& remote_path,
                              const std::wstring& local_file, RemoteProgressCallback progress = nullptr,
                              bool allow_overwrite = true);
RemoteOpResult RemoteUpload(const RemoteProfile& prof, const std::wstring& local_file,
                            const std::wstring& remote_path, RemoteProgressCallback progress = nullptr,
                            bool allow_overwrite = true);
RemoteOpResult RemoteMakeDir(const RemoteProfile& prof, const std::wstring& remote_dir);
RemoteOpResult RemoteDelete(const RemoteProfile& prof, const std::wstring& remote_path, bool is_dir);
RemoteOpResult RemoteDeleteRecursive(const RemoteProfile& prof, const std::wstring& remote_path, bool is_dir);
RemoteOpResult RemoteMove(const RemoteProfile& prof, const std::wstring& src_remote_path,
                          const std::wstring& dst_remote_path, bool allow_overwrite = true);
RemoteOpResult RemoteCopy(const RemoteProfile& prof, const std::wstring& src_remote_path,
                          const std::wstring& dst_remote_path, bool is_dir = false,
                          bool allow_overwrite = true, RemoteProgressCallback progress = nullptr);

// Saved remote profiles persistence (%LOCALAPPDATA%\BlinkV2\remotes.ini + Windows Credential Manager)
std::vector<RemoteProfile> LoadRemoteProfiles();
bool SaveRemoteProfiles(const std::vector<RemoteProfile>& profiles);
std::wstring CredentialKeyForProfile(const RemoteProfile& p);
bool SaveRemoteCredential(const std::wstring& target_key, const std::wstring& username, const std::wstring& password);
std::wstring LoadRemoteCredential(const std::wstring& target_key);
bool DeleteRemoteCredential(const std::wstring& target_key);

} // namespace blink::remote

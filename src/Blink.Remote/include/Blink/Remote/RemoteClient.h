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

// Optional streaming transfer progress callback (bytes_done, bytes_total). Return false to cancel.
using RemoteProgressCallback = std::function<bool(uint64_t bytes_done, uint64_t bytes_total)>;

// Optional UI-thread SSH host-key verification callback (prevents background mutex deadlocks).
using SshHostKeyPromptCallback = std::function<bool(const std::wstring& endpoint,
                                                    uint16_t port,
                                                    const std::wstring& fingerprint,
                                                    const std::wstring& old_fingerprint,
                                                    bool changed)>;
void SetSshHostKeyPromptCallback(SshHostKeyPromptCallback cb);

// WebDAV (WinHTTP)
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

// Native Persistent libssh2 (WinCNG) SFTP Engine (zero subprocesses, 15-40ms readdir, streaming progress)
bool IsSafeSshToken(const std::wstring& token);
std::wstring NormalizeRemotePath(const std::wstring& raw);
RemoteOpResult SftpList(const RemoteProfile& prof, const std::wstring& remote_dir, bool force_refresh = false);
RemoteOpResult SftpDownload(const RemoteProfile& prof, const std::wstring& remote_path,
                            const std::wstring& local_file, RemoteProgressCallback progress = nullptr);
RemoteOpResult SftpUpload(const RemoteProfile& prof, const std::wstring& local_file,
                          const std::wstring& remote_path, RemoteProgressCallback progress = nullptr);
RemoteOpResult SftpMakeDir(const RemoteProfile& prof, const std::wstring& remote_dir);
RemoteOpResult SftpDelete(const RemoteProfile& prof, const std::wstring& remote_path, bool is_dir);
RemoteOpResult SftpRename(const RemoteProfile& prof, const std::wstring& src_remote_path,
                          const std::wstring& dst_remote_path);
void ShutdownRemoteSessions();

// Optional WinFsp on-demand chunk-streaming virtual mount (zero 127.0.0.1 port, 100% UWP + Win32 compatible!)
// Dynamically loads winfsp-x64.dll at runtime so Blink remains zero-dependency when WinFsp is absent.
bool IsWinFspAvailable();
std::wstring RegisterWinFspVirtualFile(const RemoteProfile& prof, const std::wstring& remote_path,
                                       const std::wstring& file_name, uint64_t known_size = 0);
void ShutdownWinFspMount();

// Optional full-tree WinFsp local drive mount (RaiDrive-style) for WebDAV / SFTP profiles.
// Mounts the remote directory tree onto an available Windows drive letter (e.g. "Z:") with
// streaming chunked reads and copy-on-write staging uploads on file save/create/rename/delete.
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

// Persistent Disk-Backed Directory Cache (%LOCALAPPDATA%\BlinkV2\remote_cache.dat)
// Survives app restarts so remote folders open in 0 ms and remain browsable offline!
std::wstring RemoteCacheKey(const RemoteProfile& prof, const std::wstring& remote_dir);
bool LoadCachedRemoteDir(const RemoteProfile& prof, const std::wstring& remote_dir,
                         std::vector<RemoteEntry>& out_entries);
void SaveCachedRemoteDir(const RemoteProfile& prof, const std::wstring& remote_dir,
                         const std::vector<RemoteEntry>& entries);
void RemoveCachedRemoteDir(const RemoteProfile& prof, const std::wstring& remote_dir);
void ClearRemoteListCache();

// Unified dispatchers
RemoteOpResult RemoteList(const RemoteProfile& prof, const std::wstring& remote_dir, bool force_refresh = false);
RemoteOpResult RemoteDownload(const RemoteProfile& prof, const std::wstring& remote_path,
                              const std::wstring& local_file, RemoteProgressCallback progress = nullptr);
RemoteOpResult RemoteUpload(const RemoteProfile& prof, const std::wstring& local_file,
                            const std::wstring& remote_path, RemoteProgressCallback progress = nullptr);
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

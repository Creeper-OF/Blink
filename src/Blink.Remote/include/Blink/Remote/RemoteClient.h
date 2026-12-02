#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace blink::remote {

enum class RemoteProtocol : uint8_t {
    WebDav = 0,
    Sftp = 1,
    Smb = 2
};

struct RemoteProfile {
    std::wstring name;
    RemoteProtocol protocol = RemoteProtocol::WebDav;
    std::wstring endpoint;           // WebDAV URL (http(s)://host:port/base) or SFTP host
    uint16_t port = 0;               // 0 = protocol default (443/80/22)
    std::wstring username;
    std::wstring password;           // Retained in memory for session; never silently wiped!
    std::wstring key_path;           // Optional SSH private key path
    std::wstring ssh_client_path;    // Optional custom sftp.exe path
    std::wstring remote_root = L"/"; // Initial remote directory (supports ~ for SFTP)
    bool allow_http = true;          // Opt-in LAN HTTP for home NAS / Alist
    bool allow_self_signed = false;  // Opt-in self-signed / private CA certificate trust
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
    uint32_t status_code = 0;
    std::wstring message;
    std::vector<RemoteEntry> entries;
};

// WebDAV (WinHTTP): supports HTTPS, opt-in LAN HTTP, opt-in self-signed certs,
// safe redirects (no HTTPS->HTTP downgrade, no cross-host credential leak), and overwrite CRUD.
RemoteOpResult WebDavList(const RemoteProfile& prof, const std::wstring& remote_dir);
RemoteOpResult WebDavDownload(const RemoteProfile& prof, const std::wstring& remote_path,
                              const std::wstring& local_file, bool allow_overwrite = true);
RemoteOpResult WebDavUpload(const RemoteProfile& prof, const std::wstring& local_file,
                            const std::wstring& remote_path, bool allow_overwrite = true);
RemoteOpResult WebDavMakeDir(const RemoteProfile& prof, const std::wstring& remote_dir);
RemoteOpResult WebDavDelete(const RemoteProfile& prof, const std::wstring& remote_path);

// SFTP (OpenSSH): supports custom sftp.exe path, SSH agent, key file, custom port, ~ paths,
// and direct upload/download with strict SSH argument-injection guard.
bool IsSafeSshToken(const std::wstring& token);
std::wstring ResolveSftpExecutable(const std::wstring& custom_path = {});
RemoteOpResult SftpList(const RemoteProfile& prof, const std::wstring& remote_dir, bool force_refresh = false);
void ClearRemoteListCache();
RemoteOpResult SftpDownload(const RemoteProfile& prof, const std::wstring& remote_path,
                            const std::wstring& local_file);
RemoteOpResult SftpUpload(const RemoteProfile& prof, const std::wstring& local_file,
                          const std::wstring& remote_path);
RemoteOpResult SftpMakeDir(const RemoteProfile& prof, const std::wstring& remote_dir);
RemoteOpResult SftpDelete(const RemoteProfile& prof, const std::wstring& remote_path, bool is_dir);

// SMB (Windows UNC Share via WNetAddConnection2W): builds \\host\share and authenticates if credentials given.
bool SmbConnectShare(const RemoteProfile& prof, std::wstring& out_unc, std::wstring* out_err = nullptr);

// Unified dispatchers
RemoteOpResult RemoteList(const RemoteProfile& prof, const std::wstring& remote_dir, bool force_refresh = false);
RemoteOpResult RemoteDownload(const RemoteProfile& prof, const std::wstring& remote_path,
                              const std::wstring& local_file);
RemoteOpResult RemoteUpload(const RemoteProfile& prof, const std::wstring& local_file,
                            const std::wstring& remote_path);
RemoteOpResult RemoteMakeDir(const RemoteProfile& prof, const std::wstring& remote_dir);
RemoteOpResult RemoteDelete(const RemoteProfile& prof, const std::wstring& remote_path, bool is_dir);

// Saved remote profiles persistence (%LOCALAPPDATA%\BlinkV2\remotes.ini)
// Passwords are NEVER written to remotes.ini; they are encrypted & stored in
// Windows Credential Manager (wincred.h).
std::vector<RemoteProfile> LoadRemoteProfiles();
bool SaveRemoteProfiles(const std::vector<RemoteProfile>& profiles);
bool SaveRemoteCredential(const std::wstring& target_key, const std::wstring& username, const std::wstring& password);
std::wstring LoadRemoteCredential(const std::wstring& target_key);
bool DeleteRemoteCredential(const std::wstring& target_key);

} // namespace blink::remote

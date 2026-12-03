#include "Blink/Remote/RemoteClient.h"
#include "RemoteInternal.h"

#include <sddl.h>
#include <shlobj.h>
#include <winhttp.h>
#ifndef PNTSTATUS
typedef LONG NTSTATUS, *PNTSTATUS;
#endif
#pragma warning(push)
#pragma warning(disable: 4324)
#include <winfsp/winfsp.h>
#pragma warning(pop)

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <unordered_map>
#include <vector>

namespace blink::remote {

namespace {

using detail::AuthenticateSshSession;
using detail::Base64Encode;
using detail::ConnectTcpWithTimeout;
using detail::EnsureNetStackInit;
using detail::UrlEncodePath;
using detail::WideToUtf8;

using FnCreate = NTSTATUS(NTAPI*)(PWSTR, const FSP_FSCTL_VOLUME_PARAMS*, const FSP_FILE_SYSTEM_INTERFACE*, FSP_FILE_SYSTEM**);
using FnDelete = VOID(NTAPI*)(FSP_FILE_SYSTEM*);
using FnSetMount = NTSTATUS(NTAPI*)(FSP_FILE_SYSTEM*, PWSTR);
using FnStartDisp = NTSTATUS(NTAPI*)(FSP_FILE_SYSTEM*, ULONG);
using FnStopDisp = VOID(NTAPI*)(FSP_FILE_SYSTEM*);
using FnAddDirInfo = BOOLEAN(NTAPI*)(FSP_FSCTL_DIR_INFO*, PVOID, ULONG, PULONG);

struct WinFspApi {
    HMODULE dll = nullptr;
    FnCreate Create = nullptr;
    FnDelete Delete = nullptr;
    FnSetMount SetMountPoint = nullptr;
    FnStartDisp StartDispatcher = nullptr;
    FnStopDisp StopDispatcher = nullptr;
    FnAddDirInfo AddDirInfo = nullptr;
    bool loaded = false;
};

WinFspApi& GetWinFspApi() {
    static WinFspApi api;
    static bool tried = false;
    if (!tried) {
        tried = true;
        static const wchar_t* kCandidates[] = {
            L"C:\\Program Files (x86)\\WinFsp\\bin\\winfsp-x64.dll",
            L"C:\\Program Files\\WinFsp\\bin\\winfsp-x64.dll",
            L"winfsp-x64.dll"
        };
        for (const wchar_t* p : kCandidates) {
            api.dll = LoadLibraryW(p);
            if (api.dll) break;
        }
        if (api.dll) {
            api.Create = reinterpret_cast<FnCreate>(GetProcAddress(api.dll, "FspFileSystemCreate"));
            api.Delete = reinterpret_cast<FnDelete>(GetProcAddress(api.dll, "FspFileSystemDelete"));
            api.SetMountPoint = reinterpret_cast<FnSetMount>(GetProcAddress(api.dll, "FspFileSystemSetMountPoint"));
            api.StartDispatcher = reinterpret_cast<FnStartDisp>(GetProcAddress(api.dll, "FspFileSystemStartDispatcher"));
            api.StopDispatcher = reinterpret_cast<FnStopDisp>(GetProcAddress(api.dll, "FspFileSystemStopDispatcher"));
            api.AddDirInfo = reinterpret_cast<FnAddDirInfo>(GetProcAddress(api.dll, "FspFileSystemAddDirInfo"));
            api.loaded = (api.Create && api.Delete && api.SetMountPoint &&
                          api.StartDispatcher && api.StopDispatcher && api.AddDirInfo);
        }
    }
    return api;
}

std::wstring LowerWide(std::wstring s) {
    for (auto& c : s) {
        if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c - L'A' + L'a');
    }
    return s;
}

constexpr uint64_t kChunkSize = 2ULL * 1024ULL * 1024ULL; // 2 MB chunk keeps libssh2 read-ahead pipeline saturated!
constexpr size_t kMaxCachedChunks = 24;                   // 48 MB RAM LRU cache per file

struct VfsSftpConn {
    SOCKET sock = INVALID_SOCKET;
    LIBSSH2_SESSION* sess = nullptr;
    LIBSSH2_SFTP* sftp = nullptr;
    LIBSSH2_SFTP_HANDLE* fh = nullptr;
    uint64_t pos = UINT64_MAX;

    void Close() {
        if (fh) { libssh2_sftp_close(fh); fh = nullptr; }
        if (sftp) { libssh2_sftp_shutdown(sftp); sftp = nullptr; }
        if (sess) { libssh2_session_disconnect(sess, "bye"); libssh2_session_free(sess); sess = nullptr; }
        if (sock != INVALID_SOCKET) { closesocket(sock); sock = INVALID_SOCKET; }
        pos = UINT64_MAX;
    }
    ~VfsSftpConn() { Close(); }
};

bool OpenVfsSftpFile(const RemoteProfile& prof, const std::wstring& remote_path, VfsSftpConn& out, uint64_t* out_size = nullptr) {
    out.Close();
    out.sock = ConnectTcpWithTimeout(WideToUtf8(prof.endpoint), prof.port == 0 ? 22 : prof.port, 8000);
    if (out.sock == INVALID_SOCKET) return false;

    out.sess = libssh2_session_init();
    if (!out.sess) return false;
    libssh2_session_set_blocking(out.sess, 1);
    libssh2_session_set_timeout(out.sess, 15000);
    if (libssh2_session_handshake(out.sess, static_cast<libssh2_socket_t>(out.sock)) != 0) return false;
    if (!AuthenticateSshSession(out.sess, prof)) return false;

    out.sftp = libssh2_sftp_init(out.sess);
    if (!out.sftp) return false;

    const std::string rpath = WideToUtf8(NormalizeRemotePath(remote_path));
    if (out_size) {
        LIBSSH2_SFTP_ATTRIBUTES st{};
        if (libssh2_sftp_stat(out.sftp, rpath.c_str(), &st) == 0 && (st.flags & LIBSSH2_SFTP_ATTR_SIZE)) {
            *out_size = st.filesize;
        }
    }
    out.fh = libssh2_sftp_open(out.sftp, rpath.c_str(), LIBSSH2_FXF_READ, 0);
    if (out.fh) out.pos = 0;
    return out.fh != nullptr;
}

bool FetchWebDavChunk(const RemoteProfile& prof, const std::wstring& remote_path,
                      uint64_t offset, uint64_t len, std::vector<uint8_t>& out_buf) {
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256]{};
    wchar_t base_path[1024]{};
    uc.lpszHostName = host;
    uc.dwHostNameLength = static_cast<DWORD>(std::size(host));
    uc.lpszUrlPath = base_path;
    uc.dwUrlPathLength = static_cast<DWORD>(std::size(base_path));
    if (!WinHttpCrackUrl(prof.endpoint.c_str(), 0, 0, &uc)) return false;
    const bool is_https = (uc.nScheme == INTERNET_SCHEME_HTTPS);
    if (!is_https && !prof.allow_http) return false;

    std::wstring full_path = base_path;
    while (full_path.size() > 1 && full_path.back() == L'/') full_path.pop_back();
    const std::wstring rel = NormalizeRemotePath(remote_path);
    full_path = (full_path == L"/") ? rel : (full_path + rel);

    HINTERNET hSession = WinHttpOpen(L"BlinkV2/2.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                     WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) return false;
    HINTERNET hConn = WinHttpConnect(hSession, host, uc.nPort, 0);
    if (!hConn) { WinHttpCloseHandle(hSession); return false; }

    HINTERNET hReq = WinHttpOpenRequest(hConn, L"GET", UrlEncodePath(full_path).c_str(), nullptr,
                                        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                        is_https ? WINHTTP_FLAG_SECURE : 0);
    if (!hReq) { WinHttpCloseHandle(hConn); WinHttpCloseHandle(hSession); return false; }
    if (is_https && prof.allow_self_signed) {
        DWORD sec = SECURITY_FLAG_IGNORE_UNKNOWN_CA | SECURITY_FLAG_IGNORE_CERT_CN_INVALID |
                    SECURITY_FLAG_IGNORE_CERT_DATE_INVALID;
        WinHttpSetOption(hReq, WINHTTP_OPTION_SECURITY_FLAGS, &sec, sizeof(sec));
    }
    std::wstring hdrs = L"Range: bytes=" + std::to_wstring(offset) + L"-" +
                        std::to_wstring(offset + len - 1) + L"\r\n";
    if (!prof.username.empty()) {
        const std::string b64 = Base64Encode(WideToUtf8(prof.username) + ":" + WideToUtf8(prof.password));
        hdrs += L"Authorization: Basic " + std::wstring(b64.begin(), b64.end()) + L"\r\n";
    }
    WinHttpAddRequestHeaders(hReq, hdrs.c_str(), static_cast<DWORD>(-1),
                             WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);

    bool ok = false;
    if (WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0, nullptr, 0, 0, 0) &&
        WinHttpReceiveResponse(hReq, nullptr)) {
        out_buf.clear();
        out_buf.reserve(static_cast<size_t>(len));
        char tmp[32768];
        DWORD avail = 0;
        while (WinHttpQueryDataAvailable(hReq, &avail) && avail > 0) {
            DWORD got = 0;
            const DWORD want = std::min<DWORD>(avail, sizeof(tmp));
            if (!WinHttpReadData(hReq, tmp, want, &got) || got == 0) break;
            out_buf.insert(out_buf.end(), tmp, tmp + got);
        }
        ok = !out_buf.empty();
    }
    WinHttpCloseHandle(hReq);
    WinHttpCloseHandle(hConn);
    WinHttpCloseHandle(hSession);
    return ok;
}

struct VirtualFileNode {
    std::wstring token;       // e.g. "a1b2c3d4"
    std::wstring file_name;   // e.g. "爱你4k横屏.mp4"
    RemoteProfile profile;
    std::wstring remote_path;
    uint64_t file_size = 0;
    uint64_t created_ft = 0;

    std::mutex io_mu;
    VfsSftpConn sftp_conn;
    std::unordered_map<uint64_t, std::vector<uint8_t>> chunks;
    std::deque<uint64_t> lru;

    bool FetchChunkLocked(uint64_t chunk_idx, std::vector<uint8_t>& out_data) {
        auto it = chunks.find(chunk_idx);
        if (it != chunks.end()) {
            out_data = it->second;
            return true;
        }
        const uint64_t offset = chunk_idx * kChunkSize;
        if (offset >= file_size) return false;
        const uint64_t want = std::min<uint64_t>(kChunkSize, file_size - offset);

        std::vector<uint8_t> buf;
        if (profile.protocol == RemoteProtocol::WebDav) {
            if (!FetchWebDavChunk(profile, remote_path, offset, want, buf)) return false;
        } else {
            bool ok = false;
            for (int attempt = 0; attempt < 2 && !ok; ++attempt) {
                if (!sftp_conn.fh) {
                    if (!OpenVfsSftpFile(profile, remote_path, sftp_conn)) break;
                }
                // CRITICAL: only call libssh2_sftp_seek64 when non-sequential!
                // Calling seek64 on sequential reads flushes libssh2's internal pipelined read-ahead buffer
                // and slashes 4K SFTP throughput by 10x!
                if (sftp_conn.pos != offset) {
                    libssh2_sftp_seek64(sftp_conn.fh, offset);
                    sftp_conn.pos = offset;
                }
                buf.resize(static_cast<size_t>(want));
                size_t got_total = 0;
                while (got_total < want) {
                    const ssize_t n = libssh2_sftp_read(
                        sftp_conn.fh,
                        reinterpret_cast<char*>(buf.data() + got_total),
                        static_cast<size_t>(want - got_total));
                    if (n > 0) {
                        got_total += static_cast<size_t>(n);
                        sftp_conn.pos += static_cast<uint64_t>(n);
                    } else if (n == 0) {
                        break;
                    } else {
                        sftp_conn.Close();
                        got_total = 0;
                        break;
                    }
                }
                if (got_total > 0) {
                    buf.resize(got_total);
                    ok = true;
                }
            }
            if (!ok) return false;
        }

        if (chunks.size() >= kMaxCachedChunks && !lru.empty()) {
            chunks.erase(lru.front());
            lru.pop_front();
        }
        lru.push_back(chunk_idx);
        chunks[chunk_idx] = buf;
        out_data = std::move(buf);
        return true;
    }

    size_t ReadRange(uint64_t offset, uint8_t* dst, size_t length) {
        if (offset >= file_size || length == 0) return 0;
        const size_t to_read = static_cast<size_t>(std::min<uint64_t>(length, file_size - offset));
        size_t copied = 0;
        std::lock_guard<std::mutex> lock(io_mu);
        while (copied < to_read) {
            const uint64_t cur = offset + copied;
            const uint64_t cidx = cur / kChunkSize;
            const size_t coff = static_cast<size_t>(cur % kChunkSize);
            std::vector<uint8_t> cdata;
            if (!FetchChunkLocked(cidx, cdata) || coff >= cdata.size()) break;
            const size_t take = std::min<size_t>(to_read - copied, cdata.size() - coff);
            std::memcpy(dst + copied, cdata.data() + coff, take);
            copied += take;
        }
        return copied;
    }
};

struct VfsOpenContext {
    bool is_dir = false;
    std::wstring token; // empty for root "\"
    std::shared_ptr<VirtualFileNode> node;
};

std::mutex g_vfs_mu;
std::unordered_map<std::wstring, std::shared_ptr<VirtualFileNode>> g_vfs_by_token; // lower token -> node
FSP_FILE_SYSTEM* g_vfs_fs = nullptr;
std::wstring g_vfs_mount_dir;
PSECURITY_DESCRIPTOR g_vfs_sd = nullptr;
ULONG g_vfs_sd_size = 0;

void FillFileInfo(const VfsOpenContext* ctx, FSP_FSCTL_FILE_INFO* info) {
    std::memset(info, 0, sizeof(*info));
    if (ctx->is_dir) {
        info->FileAttributes = FILE_ATTRIBUTE_DIRECTORY;
        info->FileSize = 0;
        info->AllocationSize = 0;
    } else if (ctx->node) {
        info->FileAttributes = FILE_ATTRIBUTE_NORMAL | FILE_ATTRIBUTE_READONLY;
        info->FileSize = ctx->node->file_size;
        info->AllocationSize = (ctx->node->file_size + 4095ULL) & ~4095ULL;
        info->CreationTime = ctx->node->created_ft;
        info->LastAccessTime = ctx->node->created_ft;
        info->LastWriteTime = ctx->node->created_ft;
        info->ChangeTime = ctx->node->created_ft;
    }
}

// Parses WinFsp path: "\" -> root, "\token" -> dir, "\token\filename" -> file
bool ResolveVfsPath(PCWSTR file_name, bool& is_dir, std::wstring& out_token, std::shared_ptr<VirtualFileNode>& out_node) {
    std::wstring p = file_name ? file_name : L"\\";
    while (p.size() > 1 && p.back() == L'\\') p.pop_back();
    if (p.empty() || p == L"\\") {
        is_dir = true;
        out_token.clear();
        return true;
    }
    if (p.front() == L'\\') p.erase(p.begin());
    const size_t sep = p.find(L'\\');
    const std::wstring tok = LowerWide(sep == std::wstring::npos ? p : p.substr(0, sep));

    std::lock_guard<std::mutex> lock(g_vfs_mu);
    auto it = g_vfs_by_token.find(tok);
    if (it == g_vfs_by_token.end()) return false;

    if (sep == std::wstring::npos) {
        is_dir = true;
        out_token = tok;
        out_node = it->second;
        return true;
    }
    const std::wstring leaf = p.substr(sep + 1);
    if (leaf.find(L'\\') != std::wstring::npos) return false;
    if (LowerWide(leaf) != LowerWide(it->second->file_name)) return false;

    is_dir = false;
    out_token = tok;
    out_node = it->second;
    return true;
}

NTSTATUS NTAPI VfsGetVolumeInfo(FSP_FILE_SYSTEM*, FSP_FSCTL_VOLUME_INFO* info) {
    std::memset(info, 0, sizeof(*info));
    info->TotalSize = 1024ULL * 1024ULL * 1024ULL * 1024ULL;
    info->FreeSize = 512ULL * 1024ULL * 1024ULL * 1024ULL;
    const wchar_t* lbl = L"BlinkRemote";
    info->VolumeLabelLength = static_cast<UINT16>(wcslen(lbl) * sizeof(wchar_t));
    std::memcpy(info->VolumeLabel, lbl, info->VolumeLabelLength);
    return STATUS_SUCCESS;
}

NTSTATUS NTAPI VfsGetSecurityByName(FSP_FILE_SYSTEM*, PWSTR file_name, PUINT32 file_attrs,
                                    PSECURITY_DESCRIPTOR sd, SIZE_T* sd_size) {
    bool is_dir = false;
    std::wstring tok;
    std::shared_ptr<VirtualFileNode> node;
    const bool found = ResolveVfsPath(file_name, is_dir, tok, node);
    if (!found) {
        return STATUS_OBJECT_NAME_NOT_FOUND;
    }
    if (file_attrs) {
        *file_attrs = is_dir ? FILE_ATTRIBUTE_DIRECTORY : (FILE_ATTRIBUTE_NORMAL | FILE_ATTRIBUTE_READONLY);
    }
    if (sd_size) {
        if (g_vfs_sd && g_vfs_sd_size > 0) {
            if (sd && *sd_size < g_vfs_sd_size) {
                *sd_size = g_vfs_sd_size;
                return STATUS_BUFFER_OVERFLOW;
            }
            if (sd) std::memcpy(sd, g_vfs_sd, g_vfs_sd_size);
            *sd_size = g_vfs_sd_size;
        } else {
            *sd_size = 0;
        }
    }
    return STATUS_SUCCESS;
}

NTSTATUS NTAPI VfsOpen(FSP_FILE_SYSTEM*, PWSTR file_name, UINT32, UINT32,
                       PVOID* out_ctx, FSP_FSCTL_FILE_INFO* info) {
    bool is_dir = false;
    std::wstring tok;
    std::shared_ptr<VirtualFileNode> node;
    if (!ResolveVfsPath(file_name, is_dir, tok, node)) {
        return STATUS_OBJECT_NAME_NOT_FOUND;
    }
    auto* ctx = new VfsOpenContext();
    ctx->is_dir = is_dir;
    ctx->token = std::move(tok);
    ctx->node = std::move(node);
    FillFileInfo(ctx, info);
    *out_ctx = ctx;
    return STATUS_SUCCESS;
}

VOID NTAPI VfsClose(FSP_FILE_SYSTEM*, PVOID file_ctx) {
    delete static_cast<VfsOpenContext*>(file_ctx);
}

NTSTATUS NTAPI VfsRead(FSP_FILE_SYSTEM*, PVOID file_ctx, PVOID buffer,
                       UINT64 offset, ULONG length, PULONG bytes_transferred) {
    auto* ctx = static_cast<VfsOpenContext*>(file_ctx);
    if (!ctx || ctx->is_dir || !ctx->node) return STATUS_INVALID_DEVICE_REQUEST;
    if (offset >= ctx->node->file_size) {
        *bytes_transferred = 0;
        return STATUS_END_OF_FILE;
    }
    const size_t got = ctx->node->ReadRange(offset, static_cast<uint8_t*>(buffer), length);
    *bytes_transferred = static_cast<ULONG>(got);
    return (got > 0 || length == 0) ? STATUS_SUCCESS : STATUS_END_OF_FILE;
}

NTSTATUS NTAPI VfsGetFileInfo(FSP_FILE_SYSTEM*, PVOID file_ctx, FSP_FSCTL_FILE_INFO* info) {
    auto* ctx = static_cast<VfsOpenContext*>(file_ctx);
    if (!ctx) return STATUS_INVALID_HANDLE;
    FillFileInfo(ctx, info);
    return STATUS_SUCCESS;
}

NTSTATUS NTAPI VfsGetSecurity(FSP_FILE_SYSTEM*, PVOID, PSECURITY_DESCRIPTOR sd, SIZE_T* sd_size) {
    if (sd_size) {
        if (g_vfs_sd && g_vfs_sd_size > 0) {
            if (sd && *sd_size < g_vfs_sd_size) {
                *sd_size = g_vfs_sd_size;
                return STATUS_BUFFER_OVERFLOW;
            }
            if (sd) std::memcpy(sd, g_vfs_sd, g_vfs_sd_size);
            *sd_size = g_vfs_sd_size;
        } else {
            *sd_size = 0;
        }
    }
    return STATUS_SUCCESS;
}

NTSTATUS NTAPI VfsReadDirectory(FSP_FILE_SYSTEM*, PVOID file_ctx, PWSTR, PWSTR marker,
                                PVOID buffer, ULONG length, PULONG bytes_transferred) {
    auto* ctx = static_cast<VfsOpenContext*>(file_ctx);
    if (!ctx || !ctx->is_dir) return STATUS_NOT_A_DIRECTORY;
    auto& api = GetWinFspApi();
    *bytes_transferred = 0;

    std::vector<std::pair<std::wstring, FSP_FSCTL_FILE_INFO>> items;
    if (ctx->token.empty()) {
        std::lock_guard<std::mutex> lock(g_vfs_mu);
        for (const auto& [tok, node] : g_vfs_by_token) {
            FSP_FSCTL_FILE_INFO fi{};
            fi.FileAttributes = FILE_ATTRIBUTE_DIRECTORY;
            items.push_back({node->token, fi});
        }
    } else if (ctx->node) {
        FSP_FSCTL_FILE_INFO fi{};
        fi.FileAttributes = FILE_ATTRIBUTE_NORMAL | FILE_ATTRIBUTE_READONLY;
        fi.FileSize = ctx->node->file_size;
        fi.AllocationSize = (ctx->node->file_size + 4095ULL) & ~4095ULL;
        items.push_back({ctx->node->file_name, fi});
    }

    bool past_marker = (marker == nullptr);
    std::vector<uint8_t> entry_buf(sizeof(FSP_FSCTL_DIR_INFO) + 1024);
    for (const auto& [name, fi] : items) {
        if (!past_marker) {
            if (_wcsicmp(name.c_str(), marker) == 0) past_marker = true;
            continue;
        }
        auto* di = reinterpret_cast<FSP_FSCTL_DIR_INFO*>(entry_buf.data());
        std::memset(di, 0, sizeof(FSP_FSCTL_DIR_INFO));
        const size_t nbytes = name.size() * sizeof(wchar_t);
        di->Size = static_cast<UINT16>(sizeof(FSP_FSCTL_DIR_INFO) + nbytes);
        di->FileInfo = fi;
        std::memcpy(di->FileNameBuf, name.data(), nbytes);
        if (!api.AddDirInfo(di, buffer, length, bytes_transferred)) break;
    }
    api.AddDirInfo(nullptr, buffer, length, bytes_transferred);
    return STATUS_SUCCESS;
}

NTSTATUS NTAPI VfsCreate(FSP_FILE_SYSTEM*, PWSTR, UINT32, UINT32, UINT32,
                         PSECURITY_DESCRIPTOR, UINT64, PVOID*, FSP_FSCTL_FILE_INFO*) {
    return STATUS_MEDIA_WRITE_PROTECTED;
}

NTSTATUS NTAPI VfsOverwrite(FSP_FILE_SYSTEM*, PVOID, UINT32, BOOLEAN, UINT64, FSP_FSCTL_FILE_INFO*) {
    return STATUS_MEDIA_WRITE_PROTECTED;
}

VOID NTAPI VfsCleanup(FSP_FILE_SYSTEM*, PVOID, PWSTR, ULONG) {}

NTSTATUS NTAPI VfsWrite(FSP_FILE_SYSTEM*, PVOID, PVOID, UINT64, ULONG, BOOLEAN, BOOLEAN, PULONG, FSP_FSCTL_FILE_INFO*) {
    return STATUS_MEDIA_WRITE_PROTECTED;
}

NTSTATUS NTAPI VfsFlush(FSP_FILE_SYSTEM*, PVOID file_ctx, FSP_FSCTL_FILE_INFO* info) {
    if (file_ctx && info) FillFileInfo(static_cast<VfsOpenContext*>(file_ctx), info);
    return STATUS_SUCCESS;
}

FSP_FILE_SYSTEM_INTERFACE g_vfs_iface = []() {
    FSP_FILE_SYSTEM_INTERFACE iface{};
    iface.GetVolumeInfo = VfsGetVolumeInfo;
    iface.GetSecurityByName = VfsGetSecurityByName;
    iface.Create = VfsCreate;
    iface.Open = VfsOpen;
    iface.Overwrite = VfsOverwrite;
    iface.Cleanup = VfsCleanup;
    iface.Close = VfsClose;
    iface.Read = VfsRead;
    iface.Write = VfsWrite;
    iface.Flush = VfsFlush;
    iface.GetFileInfo = VfsGetFileInfo;
    iface.GetSecurity = VfsGetSecurity;
    iface.ReadDirectory = VfsReadDirectory;
    return iface;
}();

bool EnsureWinFspMountedLocked() {
    if (g_vfs_fs) return true;
    auto& api = GetWinFspApi();
    if (!api.loaded) return false;

    if (!EnsureNetStackInit()) return false;

    if (!g_vfs_sd) {
        // Owner+Group + Everyone (WD) + All Application Packages / UWP (AC) read+execute
        ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"O:BAG:BAD:P(A;;FRFX;;;WD)(A;;FRFX;;;AC)", SDDL_REVISION_1, &g_vfs_sd, &g_vfs_sd_size);
    }

    PWSTR local = nullptr;
    std::wstring base = L".";
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local)) && local) {
        base = local;
        CoTaskMemFree(local);
    }
    base += L"\\BlinkV2";
    CreateDirectoryW(base.c_str(), nullptr);
    const std::wstring mnt = base + L"\\Mount";
    RemoveDirectoryW(mnt.c_str());

    FSP_FSCTL_VOLUME_PARAMS vp{};
    vp.Version = 0;
    vp.SectorSize = 4096;
    vp.SectorsPerAllocationUnit = 1;
    vp.MaxComponentLength = 255;
    vp.VolumeCreationTime = 133000000000000000ULL;
    vp.VolumeSerialNumber = 0x424C4E4Bu;
    vp.FileInfoTimeout = 1000;
    vp.CaseSensitiveSearch = 0;
    vp.CasePreservedNames = 1;
    vp.UnicodeOnDisk = 1;
    vp.PersistentAcls = 0;
    vp.ReadOnlyVolume = 1;
    vp.PostCleanupWhenModifiedOnly = 1;
    vp.UmFileContextIsUserContext2 = 1; // CRITICAL: per-handle Open/Close context (prevents double-delete!)
    wcscpy_s(vp.FileSystemName, L"BlinkVFS");

    FSP_FILE_SYSTEM* fs = nullptr;
    NTSTATUS st = api.Create(const_cast<PWSTR>(L"" FSP_FSCTL_DISK_DEVICE_NAME), &vp, &g_vfs_iface, &fs);
    if (!NT_SUCCESS(st) || !fs) return false;

    // Prefer clean hidden directory mount (%LOCALAPPDATA%\BlinkV2\Mount) so we don't clutter "This PC"
    // with an extra drive letter; fall back to auto drive letter only if directory mount fails.
    std::wstring actual_mnt = mnt;
    st = api.SetMountPoint(fs, const_cast<PWSTR>(mnt.c_str()));
    if (!NT_SUCCESS(st)) {
        st = api.SetMountPoint(fs, nullptr);
        if (!NT_SUCCESS(st) || !fs->MountPoint) {
            api.Delete(fs);
            return false;
        }
        actual_mnt = fs->MountPoint;
        while (actual_mnt.size() > 2 && actual_mnt.back() == L'\\') actual_mnt.pop_back();
    }

    st = api.StartDispatcher(fs, 0);
    if (!NT_SUCCESS(st)) {
        api.Delete(fs);
        return false;
    }

    g_vfs_fs = fs;
    g_vfs_mount_dir = actual_mnt;
    return !g_vfs_mount_dir.empty();
}

} // namespace

bool IsWinFspAvailable() {
    return GetWinFspApi().loaded;
}

std::wstring RegisterWinFspVirtualFile(const RemoteProfile& prof, const std::wstring& remote_path,
                                       const std::wstring& file_name, uint64_t known_size) {
    if (!GetWinFspApi().loaded) return {};

    // Query real file size if caller passed 0 (needed so media players know seek range!)
    uint64_t real_size = known_size;
    if (real_size == 0 && prof.protocol == RemoteProtocol::Sftp) {
        VfsSftpConn probe;
        OpenVfsSftpFile(prof, remote_path, probe, &real_size);
    }

    std::lock_guard<std::mutex> lock(g_vfs_mu);
    if (!EnsureWinFspMountedLocked()) return {};

    // Reuse existing node if same profile + remote_path already registered
    const std::wstring norm_rp = NormalizeRemotePath(remote_path);
    for (const auto& [tok, n] : g_vfs_by_token) {
        if (n->profile.endpoint == prof.endpoint && n->remote_path == norm_rp && n->file_name == file_name) {
            if (real_size > 0) n->file_size = real_size;
            return g_vfs_mount_dir + L"\\" + n->token + L"\\" + n->file_name;
        }
    }

    std::random_device rd;
    uint32_t r = rd();
    wchar_t hex[16]{};
    swprintf_s(hex, L"%08x", r);
    const std::wstring tok(hex);

    auto node = std::make_shared<VirtualFileNode>();
    node->token = tok;
    node->file_name = file_name;
    node->profile = prof;
    node->remote_path = norm_rp;
    node->file_size = real_size;
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    node->created_ft = (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;

    if (g_vfs_by_token.size() > 32) {
        g_vfs_by_token.clear();
    }
    g_vfs_by_token[tok] = node;
    return g_vfs_mount_dir + L"\\" + tok + L"\\" + file_name;
}

void ShutdownWinFspMount() {
    FSP_FILE_SYSTEM* fs = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_vfs_mu);
        fs = g_vfs_fs;
        g_vfs_fs = nullptr;
        g_vfs_by_token.clear();
    }
    if (fs) {
        auto& api = GetWinFspApi();
        if (api.loaded) {
            api.StopDispatcher(fs);
            api.Delete(fs);
        }
    }
    if (g_vfs_mount_dir.size() > 3) {
        RemoveDirectoryW(g_vfs_mount_dir.c_str());
    }
    g_vfs_mount_dir.clear();
    if (g_vfs_sd) {
        LocalFree(g_vfs_sd);
        g_vfs_sd = nullptr;
        g_vfs_sd_size = 0;
    }
}

} // namespace blink::remote

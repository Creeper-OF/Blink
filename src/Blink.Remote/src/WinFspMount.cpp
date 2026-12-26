#include "Blink/Remote/RemoteClient.h"
#include "Blink/Core/Logger.h"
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
#include <chrono>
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
        if (sess) { libssh2_session_set_timeout(sess, 400); }
        if (sock != INVALID_SOCKET) { shutdown(sock, SD_BOTH); }
        if (sftp) { libssh2_sftp_shutdown(sftp); sftp = nullptr; }
        if (sess) { libssh2_session_free(sess); sess = nullptr; }
        if (sock != INVALID_SOCKET) { closesocket(sock); sock = INVALID_SOCKET; }
        pos = UINT64_MAX;
    }
    ~VfsSftpConn() { Close(); }
};

bool OpenVfsSftpFile(const RemoteProfile& prof, const std::wstring& remote_path, VfsSftpConn& out, uint64_t* out_size = nullptr) {
    out.Close();
    out.sock = ConnectTcpWithTimeout(WideToUtf8(prof.endpoint), prof.port == 0 ? 22 : prof.port, 3500);
    if (out.sock == INVALID_SOCKET) return false;

    out.sess = libssh2_session_init();
    if (!out.sess) return false;
    libssh2_session_set_blocking(out.sess, 1);
    libssh2_session_set_timeout(out.sess, 5000);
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
    if (len == 0) return false;
    const auto ep = ResolveWebDavEndpoint(prof);
    if (!ep.ok) return false;
    if (!ep.is_https && !prof.allow_http) return false;

    std::wstring full_path = ep.base_path;
    while (full_path.size() > 1 && full_path.back() == L'/') full_path.pop_back();
    const std::wstring rel = NormalizeRemotePath(remote_path);
    full_path = (full_path == L"/") ? rel : (full_path + rel);

    HINTERNET hConn = detail::AcquirePooledWinHttpConnect(ep.host, ep.port, ep.is_https);
    if (!hConn) return false;

    HINTERNET hReq = WinHttpOpenRequest(hConn, L"GET", UrlEncodePath(full_path).c_str(), nullptr,
                                        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                        ep.is_https ? WINHTTP_FLAG_SECURE : 0);
    if (!hReq) return false;
    WinHttpSetTimeouts(hReq, 6000, 8000, 30000, 30000);
    if (ep.is_https && prof.allow_self_signed) {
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
        DWORD status = 0, st_sz = sizeof(status);
        WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status, &st_sz, WINHTTP_NO_HEADER_INDEX);
        if (status == 206 || (status == 200 && offset == 0)) {
            out_buf.clear();
            out_buf.reserve(static_cast<size_t>(len));
            char tmp[32768];
            DWORD avail = 0;
            while (WinHttpQueryDataAvailable(hReq, &avail) && avail > 0 && out_buf.size() < len) {
                DWORD got = 0;
                const size_t rem = static_cast<size_t>(len) - out_buf.size();
                const DWORD want = static_cast<DWORD>(std::min<size_t>({static_cast<size_t>(avail), sizeof(tmp), rem}));
                if (!WinHttpReadData(hReq, tmp, want, &got) || got == 0) break;
                out_buf.insert(out_buf.end(), tmp, tmp + got);
            }
            ok = !out_buf.empty();
        }
    }
    WinHttpCloseHandle(hReq);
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
    wcscpy_s(vp.FileSystemName, L"NTFS");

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
    UnmountAllRemoteDrives();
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

// ============================================================================
// Optional Full-Tree WinFsp Local Drive Mount (WebDAV / SFTP -> Z:\, Y:\, ...)
// ============================================================================
namespace {

constexpr uint64_t kDefaultWinFileTime = 133500000000000000ULL;

struct MountDirCacheEntry {
    std::vector<RemoteEntry> entries;
    std::chrono::steady_clock::time_point fetched_at{};
};

struct MountedRemoteFs {
    RemoteProfile profile;
    std::wstring drive_letter; // e.g. L"Z:"
    std::wstring mount_dir;    // e.g. C:\Users\...\BlinkV2\Mounts\Name (UAC-visible NTFS reparse point)
    bool uses_dos_subst = false;
    FSP_FILE_SYSTEM* fs = nullptr;
    PSECURITY_DESCRIPTOR rw_sd = nullptr;
    ULONG rw_sd_size = 0;

    std::mutex cache_mu;
    std::chrono::steady_clock::time_point net_fail_until{};
    std::unordered_map<std::wstring, MountDirCacheEntry> dir_cache; // lower remote_dir -> entries
    std::unordered_map<std::wstring, std::shared_ptr<VirtualFileNode>> file_nodes; // lower remote_path -> warm node
    std::deque<std::wstring> file_node_lru;

    static bool IsShellJunkProbe(const std::wstring& leaf_lower) {
        return leaf_lower == L"desktop.ini" || leaf_lower == L"autorun.inf" ||
               leaf_lower == L"thumbs.db" || leaf_lower == L"folder.jpg" ||
               leaf_lower == L"folder.gif" || leaf_lower == L"folder.ico" ||
               leaf_lower == L"favicon.ico" || leaf_lower == L".blink_folder_icon.ico" ||
               leaf_lower == L"$recycle.bin" || leaf_lower == L"system volume information" ||
               leaf_lower == L".git" || leaf_lower == L".svn" || leaf_lower == L".hg" ||
               leaf_lower == L".vs" || leaf_lower == L"pagefile.sys" || leaf_lower == L"hiberfil.sys";
    }

    std::shared_ptr<VirtualFileNode> GetOrCreateReadNode(const std::wstring& rpath,
                                                         const std::wstring& name,
                                                         uint64_t size_bytes,
                                                         uint64_t ts) {
        const std::wstring key = LowerWide(NormalizeRemotePath(rpath));
        std::lock_guard<std::mutex> lock(cache_mu);
        auto it = file_nodes.find(key);
        if (it != file_nodes.end() && it->second && it->second->file_size == size_bytes) {
            return it->second;
        }
        auto node = std::make_shared<VirtualFileNode>();
        node->profile = profile;
        node->remote_path = NormalizeRemotePath(rpath);
        node->file_name = name;
        node->file_size = size_bytes;
        node->created_ft = ts;
        if (file_nodes.size() >= 24 && !file_node_lru.empty()) {
            file_nodes.erase(file_node_lru.front());
            file_node_lru.pop_front();
        }
        file_node_lru.push_back(key);
        file_nodes[key] = node;
        return node;
    }

    void InvalidateFileNode(const std::wstring& rpath) {
        std::lock_guard<std::mutex> lock(cache_mu);
        file_nodes.erase(LowerWide(NormalizeRemotePath(rpath)));
    }

    std::wstring WinPathToRemote(PCWSTR win_path) const {
        std::wstring base = NormalizeRemotePath(profile.remote_root.empty() ? L"/" : profile.remote_root);
        std::wstring rel = win_path ? win_path : L"\\";
        for (auto& ch : rel) {
            if (ch == L'\\') ch = L'/';
        }
        rel = NormalizeRemotePath(rel);
        if (rel == L"/") return base;
        if (base == L"/") return rel;
        return NormalizeRemotePath(base + rel);
    }

    static std::wstring ParentRemotePath(const std::wstring& rp) {
        const std::wstring n = NormalizeRemotePath(rp);
        if (n == L"/") return L"/";
        const size_t pos = n.find_last_of(L'/');
        if (pos == std::wstring::npos || pos == 0) return L"/";
        return n.substr(0, pos);
    }

    static std::wstring LeafRemoteName(const std::wstring& rp) {
        const std::wstring n = NormalizeRemotePath(rp);
        if (n == L"/") return {};
        const size_t pos = n.find_last_of(L'/');
        return (pos == std::wstring::npos) ? n : n.substr(pos + 1);
    }

    void InvalidateDir(const std::wstring& remote_dir) {
        std::lock_guard<std::mutex> lock(cache_mu);
        dir_cache.erase(LowerWide(NormalizeRemotePath(remote_dir)));
    }

    bool GetDirEntries(const std::wstring& remote_dir, std::vector<RemoteEntry>& out_entries) {
        const std::wstring norm = NormalizeRemotePath(remote_dir);
        const std::wstring key = LowerWide(norm);
        const auto now = std::chrono::steady_clock::now();
        bool has_stale = false;
        std::vector<RemoteEntry> stale_entries;
        {
            std::lock_guard<std::mutex> lock(cache_mu);
            auto it = dir_cache.find(key);
            if (it != dir_cache.end()) {
                if (std::chrono::duration_cast<std::chrono::seconds>(now - it->second.fetched_at).count() < 30) {
                    out_entries = it->second.entries;
                    return true;
                }
                has_stale = true;
                stale_entries = it->second.entries;
            }
            // Circuit breaker: fail fast for 4s after a timeout/drop instead of stacking hangs
            if (now < net_fail_until) {
                if (has_stale) { out_entries = std::move(stale_entries); return true; }
                return false;
            }
        }
        const auto t0 = std::chrono::steady_clock::now();
        const auto res = RemoteList(profile, norm, false);
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        if (IsMountDebugLogEnabled() && (blink::core::IsFullLogEnabled() || !res.ok || ms > 100)) {
            AppendMountDebugLog(L"WinFsp GetDirEntries(" + norm + L") ok=" + (res.ok ? L"1" : L"0") +
                                L" entries=" + std::to_wstring(res.entries.size()) +
                                L" ms=" + std::to_wstring(ms) + (res.ok ? L"" : (L" err=" + res.message)));
        }
        if (!res.ok) {
            std::lock_guard<std::mutex> lock(cache_mu);
            net_fail_until = std::chrono::steady_clock::now() + std::chrono::seconds(4);
            if (has_stale) { out_entries = std::move(stale_entries); return true; }
            return false;
        }
        {
            std::lock_guard<std::mutex> lock(cache_mu);
            net_fail_until = {};
            if (dir_cache.size() > 128) dir_cache.clear();
            dir_cache[key] = {res.entries, std::chrono::steady_clock::now()};
        }
        out_entries = res.entries;
        return true;
    }

    bool ResolveRemote(PCWSTR win_path, bool& out_is_dir, RemoteEntry& out_entry, std::wstring& out_remote_path) {
        out_remote_path = WinPathToRemote(win_path);
        const std::wstring root = NormalizeRemotePath(profile.remote_root.empty() ? L"/" : profile.remote_root);
        if (LowerWide(out_remote_path) == LowerWide(root)) {
            out_is_dir = true;
            out_entry = {};
            out_entry.is_directory = true;
            out_entry.remote_path = root;
            return true;
        }
        const std::wstring parent = ParentRemotePath(out_remote_path);
        const std::wstring leaf_l = LowerWide(LeafRemoteName(out_remote_path));
        if (IsShellJunkProbe(leaf_l)) {
            std::lock_guard<std::mutex> lock(cache_mu);
            auto it = dir_cache.find(LowerWide(NormalizeRemotePath(parent)));
            if (it == dir_cache.end()) return false;
            for (const auto& e : it->second.entries) {
                if (LowerWide(e.name) == leaf_l) {
                    out_is_dir = e.is_directory;
                    out_entry = e;
                    out_remote_path = NormalizeRemotePath(e.remote_path.empty() ? out_remote_path : e.remote_path);
                    return true;
                }
            }
            return false;
        }
        std::vector<RemoteEntry> list;
        if (!GetDirEntries(parent, list)) return false;
        for (const auto& e : list) {
            if (LowerWide(e.name) == leaf_l) {
                out_is_dir = e.is_directory;
                out_entry = e;
                out_remote_path = NormalizeRemotePath(e.remote_path.empty() ? out_remote_path : e.remote_path);
                return true;
            }
        }
        return false;
    }
};

struct MountOpenCtx {
    bool is_dir = false;
    std::wstring remote_path;
    uint64_t file_size = 0;
    uint64_t timestamp = kDefaultWinFileTime;
    std::shared_ptr<VirtualFileNode> read_node;

    // Copy-on-write local staging file for write/create/overwrite/resize
    std::mutex stage_mu;
    HANDLE stage_handle = INVALID_HANDLE_VALUE;
    std::wstring stage_path;
    bool dirty = false;
    bool uploaded = false;

    void CloseStageHandle() {
        if (stage_handle != INVALID_HANDLE_VALUE) {
            CloseHandle(stage_handle);
            stage_handle = INVALID_HANDLE_VALUE;
        }
    }

    ~MountOpenCtx() {
        CloseStageHandle();
        if (!stage_path.empty()) {
            DeleteFileW(stage_path.c_str());
        }
    }
};

std::wstring MakeMountStageTempPath() {
    wchar_t tmp[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tmp);
    std::wstring dir = std::wstring(tmp) + L"BlinkMountStage";
    CreateDirectoryW(dir.c_str(), nullptr);
    std::random_device rd;
    wchar_t name[48]{};
    swprintf_s(name, L"\\stg_%08x_%08x.tmp", rd(), GetTickCount());
    return dir + name;
}

bool EnsureStagingFileLocked(MountedRemoteFs* mfs, MountOpenCtx* ctx, bool preload_remote) {
    if (ctx->stage_handle != INVALID_HANDLE_VALUE) return true;
    ctx->stage_path = MakeMountStageTempPath();
    if (preload_remote && ctx->file_size > 0) {
        const auto dl = RemoteDownload(mfs->profile, ctx->remote_path, ctx->stage_path);
        if (!dl.ok) {
            DeleteFileW(ctx->stage_path.c_str());
            ctx->stage_path.clear();
            return false;
        }
    }
    ctx->stage_handle = CreateFileW(
        ctx->stage_path.c_str(),
        GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_ALWAYS,
        FILE_ATTRIBUTE_TEMPORARY,
        nullptr);
    if (ctx->stage_handle == INVALID_HANDLE_VALUE) {
        DeleteFileW(ctx->stage_path.c_str());
        ctx->stage_path.clear();
        return false;
    }
    return true;
}

void EmitMountedFileSyncNotification(const RemoteProfile& prof,
                                     const std::wstring& remote_path,
                                     uint64_t size_bytes,
                                     uint64_t modified_ft) {
    RemoteEditSyncEvent ev;
    ev.remote_idx = -1;
    ev.profile = prof;
    ev.remote_path = NormalizeRemotePath(remote_path);
    ev.file_name = MountedRemoteFs::LeafRemoteName(ev.remote_path);
    ev.synced_size_bytes = size_bytes;
    ev.synced_modified_ft = modified_ft;
    ev.ok = true;
    NotifyRemoteEditSyncedExternal(ev);
}

bool FlushStagingUploadLocked(MountedRemoteFs* mfs, MountOpenCtx* ctx, bool close_handle = true) {
    if (!ctx->dirty || ctx->uploaded || ctx->stage_path.empty()) return true;
    if (ctx->stage_handle != INVALID_HANDLE_VALUE) {
        FlushFileBuffers(ctx->stage_handle);
        if (close_handle) {
            ctx->CloseStageHandle();
        }
    }
    const auto up = RemoteUpload(mfs->profile, ctx->stage_path, ctx->remote_path);
    if (up.ok) {
        ctx->uploaded = true;
        ctx->dirty = false;
        FILETIME ft{};
        GetSystemTimeAsFileTime(&ft);
        ctx->timestamp = (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
        const std::wstring parent_rp = MountedRemoteFs::ParentRemotePath(ctx->remote_path);
        mfs->InvalidateFileNode(ctx->remote_path);
        mfs->InvalidateDir(parent_rp);
        RemoveCachedRemoteDir(mfs->profile, parent_rp);
        RemoveSavedRemoteFile(mfs->profile, ctx->remote_path);
        EmitMountedFileSyncNotification(mfs->profile, ctx->remote_path, ctx->file_size, ctx->timestamp);
        return true;
    }
    return false;
}

void FillMountFileInfo(const MountOpenCtx* ctx, FSP_FSCTL_FILE_INFO* info) {
    std::memset(info, 0, sizeof(*info));
    info->FileAttributes = ctx->is_dir ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_ARCHIVE;
    info->FileSize = ctx->is_dir ? 0 : ctx->file_size;
    info->AllocationSize = ctx->is_dir ? 0 : ((ctx->file_size + 4095ULL) & ~4095ULL);
    info->CreationTime = ctx->timestamp;
    info->LastAccessTime = ctx->timestamp;
    info->LastWriteTime = ctx->timestamp;
    info->ChangeTime = ctx->timestamp;
}

NTSTATUS NTAPI MntGetVolumeInfo(FSP_FILE_SYSTEM* fs, FSP_FSCTL_VOLUME_INFO* info) {
    auto* mfs = static_cast<MountedRemoteFs*>(fs->UserContext);
    std::memset(info, 0, sizeof(*info));
    info->TotalSize = 1024ULL * 1024ULL * 1024ULL * 1024ULL;
    info->FreeSize = 512ULL * 1024ULL * 1024ULL * 1024ULL;
    std::wstring lbl = (mfs && !mfs->profile.name.empty()) ? mfs->profile.name : L"BlinkNet";
    if (lbl.size() > 31) lbl.resize(31);
    info->VolumeLabelLength = static_cast<UINT16>(lbl.size() * sizeof(wchar_t));
    std::memcpy(info->VolumeLabel, lbl.data(), info->VolumeLabelLength);
    return STATUS_SUCCESS;
}

NTSTATUS NTAPI MntGetSecurityByName(FSP_FILE_SYSTEM* fs, PWSTR file_name, PUINT32 file_attrs,
                                    PSECURITY_DESCRIPTOR sd, SIZE_T* sd_size) {
    auto* mfs = static_cast<MountedRemoteFs*>(fs->UserContext);
    if (!mfs) return STATUS_INVALID_DEVICE_REQUEST;
    bool is_dir = false;
    RemoteEntry entry;
    std::wstring rpath;
    if (!mfs->ResolveRemote(file_name, is_dir, entry, rpath)) {
        return STATUS_OBJECT_NAME_NOT_FOUND;
    }
    if (file_attrs) *file_attrs = is_dir ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_ARCHIVE;
    if (sd_size) {
        if (mfs->rw_sd && mfs->rw_sd_size > 0) {
            if (sd && *sd_size < mfs->rw_sd_size) {
                *sd_size = mfs->rw_sd_size;
                return STATUS_BUFFER_OVERFLOW;
            }
            if (sd) std::memcpy(sd, mfs->rw_sd, mfs->rw_sd_size);
            *sd_size = mfs->rw_sd_size;
        } else {
            *sd_size = 0;
        }
    }
    return STATUS_SUCCESS;
}

NTSTATUS NTAPI MntCreate(FSP_FILE_SYSTEM* fs, PWSTR file_name, UINT32 create_options,
                         UINT32, UINT32, PSECURITY_DESCRIPTOR, UINT64,
                         PVOID* out_ctx, FSP_FSCTL_FILE_INFO* info) {
    auto* mfs = static_cast<MountedRemoteFs*>(fs->UserContext);
    if (!mfs) return STATUS_INVALID_DEVICE_REQUEST;
    const std::wstring rpath = mfs->WinPathToRemote(file_name);
    const bool is_dir = (create_options & FILE_DIRECTORY_FILE) != 0;

    if (is_dir) {
        const auto res = RemoteMakeDir(mfs->profile, rpath);
        if (!res.ok) return STATUS_ACCESS_DENIED;
        mfs->InvalidateDir(MountedRemoteFs::ParentRemotePath(rpath));
        auto* ctx = new MountOpenCtx();
        ctx->is_dir = true;
        ctx->remote_path = rpath;
        FILETIME ft{};
        GetSystemTimeAsFileTime(&ft);
        ctx->timestamp = (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
        FillMountFileInfo(ctx, info);
        *out_ctx = ctx;
        return STATUS_SUCCESS;
    }

    auto* ctx = new MountOpenCtx();
    ctx->is_dir = false;
    ctx->remote_path = rpath;
    ctx->file_size = 0;
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    ctx->timestamp = (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
    {
        std::lock_guard<std::mutex> lock(ctx->stage_mu);
        if (!EnsureStagingFileLocked(mfs, ctx, false)) {
            delete ctx;
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        ctx->dirty = true;
    }
    FillMountFileInfo(ctx, info);
    *out_ctx = ctx;
    return STATUS_SUCCESS;
}

NTSTATUS NTAPI MntOpen(FSP_FILE_SYSTEM* fs, PWSTR file_name, UINT32 create_options, UINT32,
                       PVOID* out_ctx, FSP_FSCTL_FILE_INFO* info) {
    auto* mfs = static_cast<MountedRemoteFs*>(fs->UserContext);
    if (!mfs) return STATUS_INVALID_DEVICE_REQUEST;
    bool is_dir = false;
    RemoteEntry entry;
    std::wstring rpath;
    if (!mfs->ResolveRemote(file_name, is_dir, entry, rpath)) {
        return STATUS_OBJECT_NAME_NOT_FOUND;
    }
    constexpr UINT32 kOptDir = 0x00000001u;
    constexpr UINT32 kOptNonDir = 0x00000040u;
    constexpr NTSTATUS kStatusNotADir = static_cast<NTSTATUS>(0xC0000103L);
    constexpr NTSTATUS kStatusIsADir = static_cast<NTSTATUS>(0xC00000BAL);
    if ((create_options & kOptDir) && !is_dir) return kStatusNotADir;
    if ((create_options & kOptNonDir) && is_dir) return kStatusIsADir;
    auto* ctx = new MountOpenCtx();
    ctx->is_dir = is_dir;
    ctx->remote_path = rpath;
    ctx->file_size = is_dir ? 0 : entry.size_bytes;
    if (entry.modified_ft != 0) {
        ctx->timestamp = entry.modified_ft;
    } else {
        FILETIME ft{};
        GetSystemTimeAsFileTime(&ft);
        ctx->timestamp = (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
    }
    if (!is_dir) {
        ctx->read_node = mfs->GetOrCreateReadNode(rpath, entry.name, entry.size_bytes, ctx->timestamp);
    }
    FillMountFileInfo(ctx, info);
    *out_ctx = ctx;
    return STATUS_SUCCESS;
}

NTSTATUS NTAPI MntOverwrite(FSP_FILE_SYSTEM* fs, PVOID file_ctx, UINT32, BOOLEAN,
                            UINT64, FSP_FSCTL_FILE_INFO* info) {
    auto* mfs = static_cast<MountedRemoteFs*>(fs->UserContext);
    auto* ctx = static_cast<MountOpenCtx*>(file_ctx);
    if (!mfs || !ctx || ctx->is_dir) return STATUS_INVALID_DEVICE_REQUEST;
    std::lock_guard<std::mutex> lock(ctx->stage_mu);
    ctx->CloseStageHandle();
    if (!ctx->stage_path.empty()) {
        DeleteFileW(ctx->stage_path.c_str());
        ctx->stage_path.clear();
    }
    ctx->file_size = 0;
    ctx->uploaded = false;
    if (!EnsureStagingFileLocked(mfs, ctx, false)) return STATUS_INSUFFICIENT_RESOURCES;
    ctx->dirty = true;
    FillMountFileInfo(ctx, info);
    return STATUS_SUCCESS;
}

VOID NTAPI MntCleanup(FSP_FILE_SYSTEM* fs, PVOID file_ctx, PWSTR, ULONG flags) {
    auto* mfs = static_cast<MountedRemoteFs*>(fs->UserContext);
    auto* ctx = static_cast<MountOpenCtx*>(file_ctx);
    if (!mfs || !ctx) return;
    if (flags & FspCleanupDelete) {
        const std::wstring parent_rp = MountedRemoteFs::ParentRemotePath(ctx->remote_path);
        RemoteDeleteRecursive(mfs->profile, ctx->remote_path, ctx->is_dir);
        mfs->InvalidateFileNode(ctx->remote_path);
        mfs->InvalidateDir(parent_rp);
        if (ctx->is_dir) {
            mfs->InvalidateDir(ctx->remote_path);
            RemoveCachedRemoteDir(mfs->profile, ctx->remote_path);
        }
        RemoveCachedRemoteDir(mfs->profile, parent_rp);
        RemoveSavedRemoteFile(mfs->profile, ctx->remote_path);
        ctx->dirty = false;
        return;
    }
    std::lock_guard<std::mutex> lock(ctx->stage_mu);
    FlushStagingUploadLocked(mfs, ctx, true);
}

VOID NTAPI MntClose(FSP_FILE_SYSTEM* fs, PVOID file_ctx) {
    auto* mfs = static_cast<MountedRemoteFs*>(fs->UserContext);
    auto* ctx = static_cast<MountOpenCtx*>(file_ctx);
    if (mfs && ctx && ctx->dirty) {
        std::lock_guard<std::mutex> lock(ctx->stage_mu);
        FlushStagingUploadLocked(mfs, ctx);
    }
    delete ctx;
}

NTSTATUS NTAPI MntRead(FSP_FILE_SYSTEM*, PVOID file_ctx, PVOID buffer,
                       UINT64 offset, ULONG length, PULONG bytes_transferred) {
    auto* ctx = static_cast<MountOpenCtx*>(file_ctx);
    if (!ctx || ctx->is_dir) return STATUS_INVALID_DEVICE_REQUEST;
    {
        std::lock_guard<std::mutex> lock(ctx->stage_mu);
        if (ctx->stage_handle != INVALID_HANDLE_VALUE) {
            if (offset >= ctx->file_size) {
                *bytes_transferred = 0;
                return STATUS_END_OF_FILE;
            }
            LARGE_INTEGER li{};
            li.QuadPart = static_cast<LONGLONG>(offset);
            SetFilePointerEx(ctx->stage_handle, li, nullptr, FILE_BEGIN);
            DWORD got = 0;
            if (!ReadFile(ctx->stage_handle, buffer, length, &got, nullptr)) {
                return STATUS_UNSUCCESSFUL;
            }
            *bytes_transferred = got;
            return (got > 0 || length == 0) ? STATUS_SUCCESS : STATUS_END_OF_FILE;
        }
    }
    if (!ctx->read_node) return STATUS_END_OF_FILE;
    if (offset >= ctx->read_node->file_size) {
        *bytes_transferred = 0;
        return STATUS_END_OF_FILE;
    }
    size_t got = ctx->read_node->ReadRange(offset, static_cast<uint8_t*>(buffer), length);
    if (got == 0 && length > 0 && offset < ctx->read_node->file_size) {
        got = ctx->read_node->ReadRange(offset, static_cast<uint8_t*>(buffer), length);
    }
    *bytes_transferred = static_cast<ULONG>(got);
    return (got > 0 || length == 0) ? STATUS_SUCCESS : STATUS_END_OF_FILE;
}

NTSTATUS NTAPI MntWrite(FSP_FILE_SYSTEM* fs, PVOID file_ctx, PVOID buffer,
                        UINT64 offset, ULONG length, BOOLEAN write_to_eof, BOOLEAN constrained_io,
                        PULONG bytes_transferred, FSP_FSCTL_FILE_INFO* info) {
    auto* mfs = static_cast<MountedRemoteFs*>(fs->UserContext);
    auto* ctx = static_cast<MountOpenCtx*>(file_ctx);
    if (!mfs || !ctx || ctx->is_dir) return STATUS_INVALID_DEVICE_REQUEST;

    std::lock_guard<std::mutex> lock(ctx->stage_mu);
    if (!EnsureStagingFileLocked(mfs, ctx, true)) return STATUS_INSUFFICIENT_RESOURCES;

    uint64_t pos = write_to_eof ? ctx->file_size : offset;
    if (constrained_io) {
        if (pos >= ctx->file_size) {
            *bytes_transferred = 0;
            FillMountFileInfo(ctx, info);
            return STATUS_SUCCESS;
        }
        if (pos + length > ctx->file_size) {
            length = static_cast<ULONG>(ctx->file_size - pos);
        }
    }
    LARGE_INTEGER li{};
    li.QuadPart = static_cast<LONGLONG>(pos);
    if (!SetFilePointerEx(ctx->stage_handle, li, nullptr, FILE_BEGIN)) return STATUS_UNSUCCESSFUL;
    DWORD written = 0;
    if (!WriteFile(ctx->stage_handle, buffer, length, &written, nullptr)) return STATUS_UNSUCCESSFUL;
    *bytes_transferred = written;
    if (pos + written > ctx->file_size) ctx->file_size = pos + written;
    ctx->dirty = true;
    ctx->uploaded = false;
    FillMountFileInfo(ctx, info);
    return STATUS_SUCCESS;
}

NTSTATUS NTAPI MntFlush(FSP_FILE_SYSTEM* fs, PVOID file_ctx, FSP_FSCTL_FILE_INFO* info) {
    auto* mfs = static_cast<MountedRemoteFs*>(fs->UserContext);
    auto* ctx = static_cast<MountOpenCtx*>(file_ctx);
    if (mfs && ctx && !ctx->is_dir) {
        std::lock_guard<std::mutex> lock(ctx->stage_mu);
        if (ctx->stage_handle != INVALID_HANDLE_VALUE) {
            FlushFileBuffers(ctx->stage_handle);
        }
        if (ctx->dirty && !ctx->uploaded) {
            if (!FlushStagingUploadLocked(mfs, ctx, false)) {
                return STATUS_ACCESS_DENIED;
            }
        }
    }
    if (ctx && info) FillMountFileInfo(ctx, info);
    return STATUS_SUCCESS;
}

NTSTATUS NTAPI MntGetFileInfo(FSP_FILE_SYSTEM*, PVOID file_ctx, FSP_FSCTL_FILE_INFO* info) {
    auto* ctx = static_cast<MountOpenCtx*>(file_ctx);
    if (!ctx) return STATUS_INVALID_HANDLE;
    FillMountFileInfo(ctx, info);
    return STATUS_SUCCESS;
}

NTSTATUS NTAPI MntSetBasicInfo(FSP_FILE_SYSTEM*, PVOID file_ctx, UINT32,
                               UINT64, UINT64, UINT64 last_write, UINT64,
                               FSP_FSCTL_FILE_INFO* info) {
    auto* ctx = static_cast<MountOpenCtx*>(file_ctx);
    if (!ctx) return STATUS_INVALID_HANDLE;
    if (last_write != 0 && last_write != static_cast<UINT64>(-1)) ctx->timestamp = last_write;
    FillMountFileInfo(ctx, info);
    return STATUS_SUCCESS;
}

NTSTATUS NTAPI MntSetFileSize(FSP_FILE_SYSTEM* fs, PVOID file_ctx, UINT64 new_size,
                              BOOLEAN set_alloc, FSP_FSCTL_FILE_INFO* info) {
    auto* mfs = static_cast<MountedRemoteFs*>(fs->UserContext);
    auto* ctx = static_cast<MountOpenCtx*>(file_ctx);
    if (!mfs || !ctx || ctx->is_dir) return STATUS_INVALID_DEVICE_REQUEST;
    if (!set_alloc) {
        std::lock_guard<std::mutex> lock(ctx->stage_mu);
        if (!EnsureStagingFileLocked(mfs, ctx, new_size > 0)) return STATUS_INSUFFICIENT_RESOURCES;
        LARGE_INTEGER li{};
        li.QuadPart = static_cast<LONGLONG>(new_size);
        if (SetFilePointerEx(ctx->stage_handle, li, nullptr, FILE_BEGIN)) {
            SetEndOfFile(ctx->stage_handle);
        }
        ctx->file_size = new_size;
        ctx->dirty = true;
        ctx->uploaded = false;
    }
    FillMountFileInfo(ctx, info);
    return STATUS_SUCCESS;
}

NTSTATUS NTAPI MntCanDelete(FSP_FILE_SYSTEM*, PVOID file_ctx, PWSTR) {
    return file_ctx ? STATUS_SUCCESS : STATUS_INVALID_HANDLE;
}

NTSTATUS NTAPI MntRename(FSP_FILE_SYSTEM* fs, PVOID file_ctx, PWSTR file_name,
                         PWSTR new_file_name, BOOLEAN replace_if_exists) {
    auto* mfs = static_cast<MountedRemoteFs*>(fs->UserContext);
    if (!mfs) return STATUS_INVALID_DEVICE_REQUEST;
    auto* ctx = static_cast<MountOpenCtx*>(file_ctx);
    const std::wstring old_rp = mfs->WinPathToRemote(file_name);
    const std::wstring new_rp = mfs->WinPathToRemote(new_file_name);
    const std::wstring old_parent = MountedRemoteFs::ParentRemotePath(old_rp);
    const std::wstring new_parent = MountedRemoteFs::ParentRemotePath(new_rp);

    // Atomic save-via-rename (e.g. VS Code / Notepad++ / Office / Rust / Go):
    // When renaming an open handle whose staged bytes have not yet been uploaded to old_rp,
    // upload directly to new_rp in one round-trip and clean up any prior old_rp!
    if (ctx && !ctx->is_dir) {
        std::lock_guard<std::mutex> lock(ctx->stage_mu);
        if (ctx->dirty && !ctx->uploaded && !ctx->stage_path.empty()) {
            if (!replace_if_exists) {
                bool existing_dir = false;
                RemoteEntry existing_entry;
                std::wstring existing_rp;
                if (mfs->ResolveRemote(new_file_name, existing_dir, existing_entry, existing_rp)) {
                    return static_cast<NTSTATUS>(0xC0000035L); // STATUS_OBJECT_NAME_COLLISION
                }
            }
            if (ctx->stage_handle != INVALID_HANDLE_VALUE) {
                FlushFileBuffers(ctx->stage_handle);
            }
            const auto up = RemoteUpload(mfs->profile, ctx->stage_path, new_rp);
            if (!up.ok) return STATUS_ACCESS_DENIED;
            if (LowerWide(old_rp) != LowerWide(new_rp)) {
                RemoteDelete(mfs->profile, old_rp, false);
                RemoveSavedRemoteFile(mfs->profile, old_rp);
            }
            ctx->remote_path = new_rp;
            ctx->uploaded = true;
            ctx->dirty = false;
            FILETIME ft{};
            GetSystemTimeAsFileTime(&ft);
            ctx->timestamp = (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
            mfs->InvalidateFileNode(old_rp);
            mfs->InvalidateFileNode(new_rp);
            mfs->InvalidateDir(old_parent);
            mfs->InvalidateDir(new_parent);
            RemoveCachedRemoteDir(mfs->profile, old_parent);
            RemoveCachedRemoteDir(mfs->profile, new_parent);
            RemoveSavedRemoteFile(mfs->profile, new_rp);
            EmitMountedFileSyncNotification(mfs->profile, new_rp, ctx->file_size, ctx->timestamp);
            return STATUS_SUCCESS;
        }
    }

    const auto res = RemoteMove(mfs->profile, old_rp, new_rp, replace_if_exists != FALSE);
    if (!res.ok) return STATUS_ACCESS_DENIED;
    if (ctx) {
        std::lock_guard<std::mutex> lock(ctx->stage_mu);
        ctx->remote_path = new_rp;
    }
    mfs->InvalidateFileNode(old_rp);
    mfs->InvalidateFileNode(new_rp);
    mfs->InvalidateDir(old_parent);
    mfs->InvalidateDir(new_parent);
    RemoveCachedRemoteDir(mfs->profile, old_parent);
    RemoveCachedRemoteDir(mfs->profile, new_parent);
    RenameSavedRemoteFile(mfs->profile, old_rp, new_rp);
    return STATUS_SUCCESS;
}

NTSTATUS NTAPI MntGetSecurity(FSP_FILE_SYSTEM* fs, PVOID, PSECURITY_DESCRIPTOR sd, SIZE_T* sd_size) {
    auto* mfs = static_cast<MountedRemoteFs*>(fs->UserContext);
    if (sd_size) {
        if (mfs && mfs->rw_sd && mfs->rw_sd_size > 0) {
            if (sd && *sd_size < mfs->rw_sd_size) {
                *sd_size = mfs->rw_sd_size;
                return STATUS_BUFFER_OVERFLOW;
            }
            if (sd) std::memcpy(sd, mfs->rw_sd, mfs->rw_sd_size);
            *sd_size = mfs->rw_sd_size;
        } else {
            *sd_size = 0;
        }
    }
    return STATUS_SUCCESS;
}

NTSTATUS NTAPI MntReadDirectory(FSP_FILE_SYSTEM* fs, PVOID file_ctx, PWSTR, PWSTR marker,
                                PVOID buffer, ULONG length, PULONG bytes_transferred) {
    auto* mfs = static_cast<MountedRemoteFs*>(fs->UserContext);
    auto* ctx = static_cast<MountOpenCtx*>(file_ctx);
    if (!mfs || !ctx || !ctx->is_dir) return STATUS_NOT_A_DIRECTORY;
    auto& api = GetWinFspApi();
    *bytes_transferred = 0;

    std::vector<RemoteEntry> entries;
    if (!mfs->GetDirEntries(ctx->remote_path, entries)) {
        return STATUS_SUCCESS;
    }

    bool past_marker = (marker == nullptr);
    std::vector<uint8_t> entry_buf(sizeof(FSP_FSCTL_DIR_INFO) + 1024);
    for (const auto& e : entries) {
        if (e.name.empty()) continue;
        if (!past_marker) {
            if (_wcsicmp(e.name.c_str(), marker) == 0) past_marker = true;
            continue;
        }
        auto* di = reinterpret_cast<FSP_FSCTL_DIR_INFO*>(entry_buf.data());
        std::memset(di, 0, sizeof(FSP_FSCTL_DIR_INFO));
        const size_t nbytes = e.name.size() * sizeof(wchar_t);
        if (nbytes > 1000) continue;
        di->Size = static_cast<UINT16>(sizeof(FSP_FSCTL_DIR_INFO) + nbytes);
        di->FileInfo.FileAttributes = e.is_directory ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_ARCHIVE;
        di->FileInfo.FileSize = e.is_directory ? 0 : e.size_bytes;
        di->FileInfo.AllocationSize = e.is_directory ? 0 : ((e.size_bytes + 4095ULL) & ~4095ULL);
        const uint64_t entry_ts = (e.modified_ft != 0) ? e.modified_ft : kDefaultWinFileTime;
        di->FileInfo.CreationTime = entry_ts;
        di->FileInfo.LastAccessTime = entry_ts;
        di->FileInfo.LastWriteTime = entry_ts;
        di->FileInfo.ChangeTime = entry_ts;
        std::memcpy(di->FileNameBuf, e.name.data(), nbytes);
        if (!api.AddDirInfo(di, buffer, length, bytes_transferred)) break;
    }
    api.AddDirInfo(nullptr, buffer, length, bytes_transferred);
    return STATUS_SUCCESS;
}

FSP_FILE_SYSTEM_INTERFACE g_mnt_iface = []() {
    FSP_FILE_SYSTEM_INTERFACE iface{};
    iface.GetVolumeInfo = MntGetVolumeInfo;
    iface.GetSecurityByName = MntGetSecurityByName;
    iface.Create = MntCreate;
    iface.Open = MntOpen;
    iface.Overwrite = MntOverwrite;
    iface.Cleanup = MntCleanup;
    iface.Close = MntClose;
    iface.Read = MntRead;
    iface.Write = MntWrite;
    iface.Flush = MntFlush;
    iface.GetFileInfo = MntGetFileInfo;
    iface.SetBasicInfo = MntSetBasicInfo;
    iface.SetFileSize = MntSetFileSize;
    iface.CanDelete = MntCanDelete;
    iface.Rename = MntRename;
    iface.GetSecurity = MntGetSecurity;
    iface.ReadDirectory = MntReadDirectory;
    return iface;
}();

std::mutex g_mnt_mu;
std::unordered_map<std::wstring, std::unique_ptr<MountedRemoteFs>> g_mounted_drives; // lower profile name -> fs

std::wstring PickFreeDriveLetter() {
    const DWORD mask = GetLogicalDrives();
    for (int idx = 25; idx >= 12; --idx) { // Z: down to M:
        if ((mask & (1u << idx)) == 0) {
            wchar_t drv[3] = {static_cast<wchar_t>(L'A' + idx), L':', L'\0'};
            return drv;
        }
    }
    return {};
}

} // namespace

bool MountRemoteDrive(const RemoteProfile& prof, std::wstring& out_drive_letter,
                      std::wstring* out_err, const std::wstring& preferred_drive) {
    out_drive_letter.clear();
    if (prof.protocol != RemoteProtocol::WebDav && prof.protocol != RemoteProtocol::Sftp) {
        if (out_err) *out_err = L"仅 WebDAV 与 SFTP 远端支持 WinFsp 本地磁盘挂载";
        return false;
    }
    auto& api = GetWinFspApi();
    if (!api.loaded) {
        if (out_err) *out_err = L"未检测到 WinFsp，请先安装 WinFsp 后再挂载为本地磁盘";
        return false;
    }
    if (!EnsureNetStackInit()) {
        if (out_err) *out_err = L"网络栈初始化失败";
        return false;
    }

    const std::wstring key = LowerWide(prof.name);
    {
        std::lock_guard<std::mutex> lock(g_mnt_mu);
        auto it = g_mounted_drives.find(key);
        if (it != g_mounted_drives.end() && it->second && it->second->fs) {
            out_drive_letter = it->second->drive_letter;
            return true;
        }
    }

    // Verify connectivity before allocating a drive letter
    const auto probe = RemoteList(prof, prof.remote_root.empty() ? L"/" : prof.remote_root, true);
    if (!probe.ok) {
        if (out_err) *out_err = probe.message.empty() ? L"无法连接远端服务器，挂载取消" : probe.message;
        return false;
    }

    auto mfs = std::make_unique<MountedRemoteFs>();
    mfs->profile = prof;
    {
        const std::wstring norm_root = NormalizeRemotePath(prof.remote_root.empty() ? L"/" : prof.remote_root);
        mfs->dir_cache[LowerWide(norm_root)] = {probe.entries, std::chrono::steady_clock::now()};
    }
    ConvertStringSecurityDescriptorToSecurityDescriptorW(
        L"O:BAG:BAD:P(A;;FA;;;WD)(A;;FA;;;AC)", SDDL_REVISION_1, &mfs->rw_sd, &mfs->rw_sd_size);

    FSP_FSCTL_VOLUME_PARAMS vp{};
    vp.Version = 0;
    vp.SectorSize = 4096;
    vp.SectorsPerAllocationUnit = 1;
    vp.MaxComponentLength = 255;
    vp.VolumeCreationTime = kDefaultWinFileTime;
    vp.VolumeSerialNumber = 0x424C4E50u + static_cast<UINT32>(std::hash<std::wstring>{}(key) & 0xFFFFu);
    vp.FileInfoTimeout = 5000;
    vp.CaseSensitiveSearch = 0;
    vp.CasePreservedNames = 1;
    vp.UnicodeOnDisk = 1;
    vp.PersistentAcls = 0;
    vp.ReadOnlyVolume = 0;
    vp.PostCleanupWhenModifiedOnly = 1;
    vp.UmFileContextIsUserContext2 = 1;
    wcscpy_s(vp.FileSystemName, L"NTFS");

    FSP_FILE_SYSTEM* fs = nullptr;
    NTSTATUS st = api.Create(const_cast<PWSTR>(L"" FSP_FSCTL_DISK_DEVICE_NAME), &vp, &g_mnt_iface, &fs);
    if (!NT_SUCCESS(st) || !fs) {
        if (mfs->rw_sd) LocalFree(mfs->rw_sd);
        if (out_err) *out_err = L"创建 WinFsp 虚拟磁盘失败";
        return false;
    }
    fs->UserContext = mfs.get();

    std::wstring wanted_drive;
    if (preferred_drive.size() >= 2 && preferred_drive[1] == L':') {
        const wchar_t ch = static_cast<wchar_t>(towupper(preferred_drive[0]));
        if (ch >= L'D' && ch <= L'Z') {
            const DWORD mask = GetLogicalDrives();
            if ((mask & (1u << (ch - L'A'))) == 0) {
                wanted_drive = std::wstring(1, ch) + L":";
            }
        }
    }
    if (wanted_drive.empty()) wanted_drive = PickFreeDriveLetter();
    // Prefer NTFS directory mount (%LOCALAPPDATA%\BlinkV2\Mounts\<Name>) + DefineDosDeviceW drive letter
    // so BOTH regular apps (via Z:) AND UAC-elevated Administrator apps (via NTFS mount dir) work seamlessly!
    std::wstring mount_dir;
    bool mounted_via_dir = false;
    if (!wanted_drive.empty()) {
        wchar_t local_app[MAX_PATH]{};
        if (GetEnvironmentVariableW(L"LOCALAPPDATA", local_app, MAX_PATH) > 0) {
            const std::wstring base_dir = std::wstring(local_app) + L"\\BlinkV2\\Mounts";
            CreateDirectoryW((std::wstring(local_app) + L"\\BlinkV2").c_str(), nullptr);
            CreateDirectoryW(base_dir.c_str(), nullptr);
            std::wstring safe_name;
            for (wchar_t c : prof.name) {
                if (c == L'\\' || c == L'/' || c == L':' || c == L'*' || c == L'?' ||
                    c == L'"' || c == L'<' || c == L'>' || c == L'|') safe_name.push_back(L'_');
                else safe_name.push_back(c);
            }
            if (safe_name.empty()) safe_name = L"Remote";
            mount_dir = base_dir + L"\\" + safe_name;
            RemoveDirectoryW(mount_dir.c_str());
            st = api.SetMountPoint(fs, const_cast<PWSTR>(mount_dir.c_str()));
            if (NT_SUCCESS(st)) {
                if (DefineDosDeviceW(0, wanted_drive.c_str(), mount_dir.c_str())) {
                    mounted_via_dir = true;
                } else {
                    api.SetMountPoint(fs, nullptr);
                }
            }
        }
    }
    std::wstring actual;
    if (mounted_via_dir) {
        mfs->mount_dir = mount_dir;
        mfs->uses_dos_subst = true;
        actual = wanted_drive;
    } else {
        st = api.SetMountPoint(fs, wanted_drive.empty() ? nullptr : const_cast<PWSTR>(wanted_drive.c_str()));
        if (!NT_SUCCESS(st) && !wanted_drive.empty()) {
            st = api.SetMountPoint(fs, nullptr);
        }
        if (!NT_SUCCESS(st) || !fs->MountPoint) {
            api.Delete(fs);
            if (mfs->rw_sd) LocalFree(mfs->rw_sd);
            if (out_err) *out_err = L"分配本地盘符失败（可能所有盘符已被占用）";
            return false;
        }
        actual = fs->MountPoint;
        while (actual.size() > 2 && actual.back() == L'\\') actual.pop_back();
    }

    st = api.StartDispatcher(fs, 0);
    if (!NT_SUCCESS(st)) {
        api.Delete(fs);
        if (mfs->rw_sd) LocalFree(mfs->rw_sd);
        if (out_err) *out_err = L"启动 WinFsp 虚拟盘调度线程失败";
        return false;
    }

    mfs->fs = fs;
    mfs->drive_letter = actual;
    out_drive_letter = actual;

    std::lock_guard<std::mutex> lock(g_mnt_mu);
    g_mounted_drives[key] = std::move(mfs);
    return true;
}

bool UnmountRemoteDrive(const std::wstring& profile_name) {
    std::unique_ptr<MountedRemoteFs> mfs;
    {
        std::lock_guard<std::mutex> lock(g_mnt_mu);
        auto it = g_mounted_drives.find(LowerWide(profile_name));
        if (it == g_mounted_drives.end()) return false;
        mfs = std::move(it->second);
        g_mounted_drives.erase(it);
    }
    if (mfs) {
        if (mfs->uses_dos_subst && !mfs->drive_letter.empty()) {
            DefineDosDeviceW(DDD_REMOVE_DEFINITION, mfs->drive_letter.c_str(), nullptr);
        }
        auto& api = GetWinFspApi();
        if (mfs->fs && api.loaded) {
            api.StopDispatcher(mfs->fs);
            api.Delete(mfs->fs);
            mfs->fs = nullptr;
        }
        if (mfs->rw_sd) {
            LocalFree(mfs->rw_sd);
            mfs->rw_sd = nullptr;
        }
    }
    return true;
}

std::wstring GetMountedRemoteDriveLetter(const std::wstring& profile_name) {
    std::lock_guard<std::mutex> lock(g_mnt_mu);
    auto it = g_mounted_drives.find(LowerWide(profile_name));
    if (it != g_mounted_drives.end() && it->second && it->second->fs) {
        return it->second->drive_letter;
    }
    return {};
}

std::vector<MountedDriveInfo> ListMountedRemoteDrives() {
    std::vector<MountedDriveInfo> out;
    std::lock_guard<std::mutex> lock(g_mnt_mu);
    for (const auto& [k, mfs] : g_mounted_drives) {
        if (mfs && mfs->fs) {
            out.push_back({mfs->profile.name, mfs->drive_letter});
        }
    }
    return out;
}

void UnmountAllRemoteDrives() {
    std::vector<std::unique_ptr<MountedRemoteFs>> to_close;
    {
        std::lock_guard<std::mutex> lock(g_mnt_mu);
        for (auto& [k, mfs] : g_mounted_drives) {
            to_close.push_back(std::move(mfs));
        }
        g_mounted_drives.clear();
    }
    auto& api = GetWinFspApi();
    for (auto& mfs : to_close) {
        if (!mfs) continue;
        if (mfs->uses_dos_subst && !mfs->drive_letter.empty()) {
            DefineDosDeviceW(DDD_REMOVE_DEFINITION, mfs->drive_letter.c_str(), nullptr);
        }
        if (mfs->fs && api.loaded) {
            api.StopDispatcher(mfs->fs);
            api.Delete(mfs->fs);
            mfs->fs = nullptr;
        }
        if (mfs->rw_sd) {
            LocalFree(mfs->rw_sd);
            mfs->rw_sd = nullptr;
        }
    }
}

namespace {
std::atomic<bool> g_mount_debug_log{false};
std::mutex g_mount_log_mu;
} // namespace

void SetMountDebugLogEnabled(bool enabled) {
    g_mount_debug_log.store(enabled, std::memory_order_release);
    if (enabled) AppendMountDebugLog(L"=== Blink Mount Debug Log Started ===");
}

bool IsMountDebugLogEnabled() {
    return g_mount_debug_log.load(std::memory_order_acquire) || blink::core::IsFullLogEnabled();
}

void AppendMountDebugLog(const std::wstring& msg) {
    if (blink::core::IsFullLogEnabled()) {
        blink::core::LogLine(L"WINFSP", msg);
    }
    if (!g_mount_debug_log.load(std::memory_order_acquire)) return;
    wchar_t local_app[MAX_PATH]{};
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", local_app, MAX_PATH) == 0) return;
    const std::wstring dir = std::wstring(local_app) + L"\\BlinkV2";
    CreateDirectoryW(dir.c_str(), nullptr);
    const std::wstring log_path = dir + L"\\mount_debug.log";
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t prefix[64]{};
    swprintf_s(prefix, L"[%02u:%02u:%02u.%03u][tid=%lu] ",
               st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, GetCurrentThreadId());
    const std::string utf8 = WideToUtf8(std::wstring(prefix) + msg + L"\r\n");
    std::lock_guard<std::mutex> lk(g_mount_log_mu);
    HANDLE fh = CreateFileW(log_path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (fh != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        WriteFile(fh, utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr);
        CloseHandle(fh);
    }
}

bool IsPathOnMountedRemoteDrive(const std::wstring& local_path) {
    if (local_path.empty()) return false;
    const std::wstring low = LowerWide(local_path);
    std::lock_guard<std::mutex> lock(g_mnt_mu);
    for (const auto& [k, mfs] : g_mounted_drives) {
        if (!mfs || !mfs->fs) continue;
        if (!mfs->drive_letter.empty() && low.size() >= 2 && low[1] == L':' &&
            static_cast<wchar_t>(towlower(mfs->drive_letter[0])) == low[0]) {
            return true;
        }
        if (!mfs->mount_dir.empty()) {
            const std::wstring md = LowerWide(mfs->mount_dir);
            if (low == md || (low.size() > md.size() && low.rfind(md, 0) == 0 && low[md.size()] == L'\\')) {
                return true;
            }
        }
    }
    return false;
}

std::wstring ResolveMountedLaunchPath(const std::wstring& local_path) {
    if (local_path.size() < 2 || local_path[1] != L':') return local_path;
    const wchar_t dl = static_cast<wchar_t>(towupper(local_path[0]));
    std::lock_guard<std::mutex> lock(g_mnt_mu);
    for (const auto& [k, mfs] : g_mounted_drives) {
        if (!mfs || !mfs->fs || mfs->mount_dir.empty() || mfs->drive_letter.empty()) continue;
        if (static_cast<wchar_t>(towupper(mfs->drive_letter[0])) == dl) {
            std::wstring rel = local_path.substr(2);
            if (rel.empty()) return mfs->mount_dir;
            if (rel[0] != L'\\') rel = L"\\" + rel;
            return mfs->mount_dir + rel;
        }
    }
    return local_path;
}

std::wstring ResolveRemoteToMountedLocalPath(const std::wstring& profile_name, const std::wstring& remote_path) {
    std::lock_guard<std::mutex> lock(g_mnt_mu);
    auto it = g_mounted_drives.find(LowerWide(profile_name));
    if (it == g_mounted_drives.end() || !it->second || !it->second->fs) return {};
    const auto& mfs = it->second;
    const std::wstring root = !mfs->mount_dir.empty() ? mfs->mount_dir : mfs->drive_letter;
    if (root.empty()) return {};
    std::wstring rel = NormalizeRemotePath(remote_path);
    std::wstring prof_root = NormalizeRemotePath(mfs->profile.remote_root.empty() ? L"/" : mfs->profile.remote_root);
    if (prof_root != L"/" && LowerWide(rel).rfind(LowerWide(prof_root), 0) == 0) {
        rel = rel.substr(prof_root.size());
    }
    for (wchar_t& ch : rel) if (ch == L'/') ch = L'\\';
    while (!rel.empty() && rel.front() == L'\\') rel.erase(rel.begin());
    return rel.empty() ? root : (root + L"\\" + rel);
}

namespace {
bool ReadRemoteSlice(const RemoteProfile& prof, const std::wstring& rpath,
                     uint64_t offset, size_t len, std::vector<uint8_t>& out) {
    out.clear();
    if (len == 0) return false;
    if (prof.protocol == RemoteProtocol::WebDav) {
        return FetchWebDavChunk(prof, rpath, offset, len, out) && !out.empty();
    }
    VfsSftpConn conn;
    if (!OpenVfsSftpFile(prof, rpath, conn)) return false;
    libssh2_sftp_seek64(conn.fh, offset);
    out.resize(len);
    size_t got = 0;
    while (got < len) {
        const ssize_t n = libssh2_sftp_read(conn.fh, reinterpret_cast<char*>(out.data() + got), len - got);
        if (n <= 0) break;
        got += static_cast<size_t>(n);
    }
    conn.Close();
    out.resize(got);
    return !out.empty();
}
uint16_t RdU16(const std::vector<uint8_t>& b, size_t off) {
    return (off + 2 <= b.size()) ? static_cast<uint16_t>(b[off] | (b[off + 1] << 8)) : 0;
}
uint32_t RdU32(const std::vector<uint8_t>& b, size_t off) {
    return (off + 4 <= b.size())
        ? (static_cast<uint32_t>(b[off]) | (static_cast<uint32_t>(b[off + 1]) << 8) |
           (static_cast<uint32_t>(b[off + 2]) << 16) | (static_cast<uint32_t>(b[off + 3]) << 24))
        : 0;
}
} // namespace

void* ExtractRemoteExeOrIcoIcon(const RemoteProfile& prof, const std::wstring& remote_path, bool large) {
    const int desired = large ? 48 : 24;
    const std::wstring low = LowerWide(remote_path);
    if (low.ends_with(L".ico")) {
        std::vector<uint8_t> data;
        if (!ReadRemoteSlice(prof, remote_path, 0, 262144, data) || data.size() < 22) return nullptr;
        const uint16_t cnt = RdU16(data, 4);
        if (cnt == 0 || cnt > 64) return nullptr;
        int best_idx = -1;
        int best_score = 999999;
        for (int i = 0; i < cnt; ++i) {
            const size_t eo = 6 + static_cast<size_t>(i) * 16;
            if (eo + 16 > data.size()) break;
            const int w = data[eo] == 0 ? 256 : data[eo];
            const int sc = std::abs(w - desired);
            if (sc < best_score) { best_score = sc; best_idx = i; }
        }
        if (best_idx < 0) return nullptr;
        const size_t eo = 6 + static_cast<size_t>(best_idx) * 16;
        const uint32_t bytes = RdU32(data, eo + 8);
        const uint32_t off = RdU32(data, eo + 12);
        if (bytes == 0 || off + bytes > data.size()) return nullptr;
        return CreateIconFromResourceEx(const_cast<PBYTE>(data.data() + off), bytes, TRUE,
                                        0x00030000, desired, desired, LR_DEFAULTCOLOR);
    }
    if (!low.ends_with(L".exe")) return nullptr;

    // 1. Read first 4KB PE header & section table
    std::vector<uint8_t> hdr;
    if (!ReadRemoteSlice(prof, remote_path, 0, 4096, hdr) || hdr.size() < 256) return nullptr;
    if (hdr[0] != 'M' || hdr[1] != 'Z') return nullptr;
    const uint32_t pe_off = RdU32(hdr, 0x3C);
    if (pe_off + 24 > hdr.size() || RdU32(hdr, pe_off) != 0x00004550u) return nullptr;
    const uint16_t num_sec = RdU16(hdr, pe_off + 6);
    const uint16_t opt_sz = RdU16(hdr, pe_off + 20);
    const size_t sec_off = pe_off + 24 + opt_sz;
    if (sec_off + static_cast<size_t>(num_sec) * 40 > hdr.size()) return nullptr;

    // Locate .rsrc section
    uint32_t rsrc_va = 0, rsrc_raw = 0, rsrc_sz = 0;
    for (uint16_t i = 0; i < num_sec; ++i) {
        const size_t so = sec_off + static_cast<size_t>(i) * 40;
        if (std::memcmp(hdr.data() + so, ".rsrc\0\0\0", 8) == 0) {
            rsrc_va = RdU32(hdr, so + 12);
            rsrc_sz = RdU32(hdr, so + 16);
            rsrc_raw = RdU32(hdr, so + 20);
            break;
        }
    }
    if (rsrc_raw == 0 || rsrc_sz < 32) return nullptr;

    // 2. Read up to 256KB of .rsrc (covers directory tree + standard icons in 1 range read!)
    const size_t rsrc_read = std::min<size_t>(rsrc_sz, 262144);
    std::vector<uint8_t> rsrc;
    if (!ReadRemoteSlice(prof, remote_path, rsrc_raw, rsrc_read, rsrc) || rsrc.size() < 32) return nullptr;

    auto find_dir_entry = [&](size_t dir_off, uint32_t want_id, bool first_any) -> uint32_t {
        if (dir_off + 16 > rsrc.size()) return 0;
        const uint16_t named = RdU16(rsrc, dir_off + 12);
        const uint16_t id_cnt = RdU16(rsrc, dir_off + 14);
        const size_t total = static_cast<size_t>(named) + static_cast<size_t>(id_cnt);
        for (size_t i = 0; i < total; ++i) {
            const size_t eo = dir_off + 16 + i * 8;
            if (eo + 8 > rsrc.size()) break;
            const uint32_t id = RdU32(rsrc, eo);
            const uint32_t val = RdU32(rsrc, eo + 4);
            if (first_any || id == want_id) return val;
        }
        return 0;
    };

    auto read_data_entry = [&](uint32_t data_off, std::vector<uint8_t>& out_bytes) -> bool {
        if (data_off + 16 > rsrc.size()) return false;
        const uint32_t rva = RdU32(rsrc, data_off);
        const uint32_t sz = RdU32(rsrc, data_off + 4);
        if (rva < rsrc_va || sz == 0 || sz > 262144) return false;
        const uint32_t rel = rva - rsrc_va;
        if (rel + sz <= rsrc.size()) {
            out_bytes.assign(rsrc.begin() + rel, rsrc.begin() + rel + sz);
            return true;
        }
        return ReadRemoteSlice(prof, remote_path, rsrc_raw + rel, sz, out_bytes);
    };

    // Walk RT_GROUP_ICON (14) -> first group -> first lang
    const uint32_t grp_dir = find_dir_entry(0, 14u, false);
    if ((grp_dir & 0x80000000u) == 0) return nullptr;
    const uint32_t grp_name = find_dir_entry(grp_dir & 0x7FFFFFFFu, 0, true);
    if ((grp_name & 0x80000000u) == 0) return nullptr;
    const uint32_t grp_lang = find_dir_entry(grp_name & 0x7FFFFFFFu, 0, true);
    if (grp_lang == 0 || (grp_lang & 0x80000000u) != 0) return nullptr;

    std::vector<uint8_t> grp_data;
    if (!read_data_entry(grp_lang, grp_data) || grp_data.size() < 20) return nullptr;
    const uint16_t icnt = RdU16(grp_data, 4);
    if (icnt == 0 || icnt > 64) return nullptr;
    uint16_t best_icon_id = 0;
    int best_score = 999999;
    for (int i = 0; i < icnt; ++i) {
        const size_t eo = 6 + static_cast<size_t>(i) * 14;
        if (eo + 14 > grp_data.size()) break;
        const int w = grp_data[eo] == 0 ? 256 : grp_data[eo];
        const int sc = std::abs(w - desired);
        if (sc < best_score) {
            best_score = sc;
            best_icon_id = RdU16(grp_data, eo + 12);
        }
    }
    if (best_icon_id == 0) return nullptr;

    // Walk RT_ICON (3) -> best_icon_id -> first lang
    const uint32_t ico_dir = find_dir_entry(0, 3u, false);
    if ((ico_dir & 0x80000000u) == 0) return nullptr;
    const uint32_t ico_name = find_dir_entry(ico_dir & 0x7FFFFFFFu, best_icon_id, false);
    if ((ico_name & 0x80000000u) == 0) return nullptr;
    const uint32_t ico_lang = find_dir_entry(ico_name & 0x7FFFFFFFu, 0, true);
    if (ico_lang == 0 || (ico_lang & 0x80000000u) != 0) return nullptr;

    std::vector<uint8_t> ico_bytes;
    if (!read_data_entry(ico_lang, ico_bytes) || ico_bytes.empty()) return nullptr;
    return CreateIconFromResourceEx(const_cast<PBYTE>(ico_bytes.data()),
                                    static_cast<DWORD>(ico_bytes.size()), TRUE,
                                    0x00030000, desired, desired, LR_DEFAULTCOLOR);
}

} // namespace blink::remote

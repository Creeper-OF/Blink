#include "Blink/Remote/RemoteClient.h"

#include <fstream>
#include <mutex>
#include <shlobj.h>
#include <unordered_map>
#include <vector>
#include <windows.h>

namespace blink::remote {

namespace {

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                                      nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::wstring CacheFilePath() {
    PWSTR local = nullptr;
    std::wstring dir = L".";
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local)) && local) {
        dir = local;
        CoTaskMemFree(local);
    }
    dir += L"\\BlinkV2";
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir + L"\\remote_cache.dat";
}

void WriteU32(std::ofstream& out, uint32_t v) { out.write(reinterpret_cast<const char*>(&v), sizeof(v)); }
void WriteU64(std::ofstream& out, uint64_t v) { out.write(reinterpret_cast<const char*>(&v), sizeof(v)); }
void WriteStr(std::ofstream& out, const std::wstring& w) {
    const std::string u = WideToUtf8(w);
    WriteU32(out, static_cast<uint32_t>(u.size()));
    if (!u.empty()) out.write(u.data(), static_cast<std::streamsize>(u.size()));
}

bool ReadU32(std::ifstream& in, uint32_t& v) { return static_cast<bool>(in.read(reinterpret_cast<char*>(&v), sizeof(v))); }
bool ReadU64(std::ifstream& in, uint64_t& v) { return static_cast<bool>(in.read(reinterpret_cast<char*>(&v), sizeof(v))); }
bool ReadStr(std::ifstream& in, std::wstring& w) {
    uint32_t len = 0;
    if (!ReadU32(in, len) || len > 1024 * 1024) return false;
    std::string u(len, '\0');
    if (len > 0 && !in.read(u.data(), static_cast<std::streamsize>(len))) return false;
    w = Utf8ToWide(u);
    return true;
}

constexpr uint32_t kCacheMagicV1 = 0x31435242u; // "BRC1"
constexpr uint32_t kCacheMagicV2 = 0x32435242u; // "BRC2" (includes uint64 modified_ft)

std::mutex g_cache_mu;
bool g_cache_loaded = false;
std::unordered_map<std::wstring, std::vector<RemoteEntry>> g_disk_cache;

void EnsureLoadedLocked() {
    if (g_cache_loaded) return;
    g_cache_loaded = true;

    std::ifstream in(CacheFilePath(), std::ios::binary);
    if (!in) return;

    uint32_t magic = 0, dir_count = 0;
    if (!ReadU32(in, magic) || (magic != kCacheMagicV1 && magic != kCacheMagicV2) || !ReadU32(in, dir_count)) {
        return;
    }
    if (dir_count > 50000) return;

    const bool has_ft = (magic == kCacheMagicV2);
    for (uint32_t d = 0; d < dir_count; ++d) {
        std::wstring key;
        uint32_t cnt = 0;
        if (!ReadStr(in, key) || !ReadU32(in, cnt) || cnt > 200000) break;
        std::vector<RemoteEntry> entries;
        entries.reserve(cnt);
        bool ok = true;
        for (uint32_t i = 0; i < cnt; ++i) {
            RemoteEntry e;
            uint32_t is_dir = 0;
            if (!ReadStr(in, e.name) || !ReadStr(in, e.remote_path) ||
                !ReadU32(in, is_dir) || !ReadU64(in, e.size_bytes) ||
                !ReadStr(in, e.modified_text)) {
                ok = false;
                break;
            }
            if (has_ft && !ReadU64(in, e.modified_ft)) {
                ok = false;
                break;
            }
            e.is_directory = (is_dir != 0);
            entries.push_back(std::move(e));
        }
        if (!ok) break;
        g_disk_cache[std::move(key)] = std::move(entries);
    }
}

void FlushLocked() {
    const std::wstring path = CacheFilePath();
    const std::wstring tmp = path + L".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) return;
        WriteU32(out, kCacheMagicV2);
        WriteU32(out, static_cast<uint32_t>(g_disk_cache.size()));
        for (const auto& [key, entries] : g_disk_cache) {
            WriteStr(out, key);
            WriteU32(out, static_cast<uint32_t>(entries.size()));
            for (const auto& e : entries) {
                WriteStr(out, e.name);
                WriteStr(out, e.remote_path);
                WriteU32(out, e.is_directory ? 1u : 0u);
                WriteU64(out, e.size_bytes);
                WriteStr(out, e.modified_text);
                WriteU64(out, e.modified_ft);
            }
        }
        if (!out.good()) return;
    }
    MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
}

std::wstring ProfileCachePrefix(const RemoteProfile& prof) {
    const wchar_t* proto_s = (prof.protocol == RemoteProtocol::Sftp) ? L"sftp"
                           : (prof.protocol == RemoteProtocol::Smb)  ? L"smb" : L"dav";
    if (prof.protocol == RemoteProtocol::WebDav) {
        const auto ep = ResolveWebDavEndpoint(prof);
        if (ep.ok) {
            return std::wstring(proto_s) + L"|" + (ep.is_https ? L"https://" : L"http://") +
                   ep.host + ep.base_path + L":" + std::to_wstring(ep.port) + L"|" + prof.username + L"|";
        }
    }
    uint16_t effective_port = prof.port;
    if (effective_port == 0) {
        if (prof.protocol == RemoteProtocol::Sftp) effective_port = 22;
        else if (prof.protocol == RemoteProtocol::Smb) effective_port = 445;
        else effective_port = (prof.endpoint.rfind(L"http://", 0) == 0) ? 80 : 443;
    }
    return std::wstring(proto_s) + L"|" + prof.endpoint + L":" + std::to_wstring(effective_port) +
           L"|" + prof.username + L"|";
}

} // namespace

std::wstring NormalizeRemotePath(const std::wstring& raw) {
    std::wstring s = raw.empty() ? L"/" : raw;
    std::wstring norm;
    for (wchar_t ch : s) {
        if (ch == L'\\') ch = L'/';
        if (ch == L'/' && !norm.empty() && norm.back() == L'/') continue;
        norm.push_back(ch);
    }
    if (norm.empty() || norm.front() != L'/') {
        if (norm == L"." || norm == L"./") return L"/";
        norm.insert(norm.begin(), L'/');
    }
    while (norm.size() > 1 && norm.back() == L'/') norm.pop_back();
    return norm;
}

std::wstring RemoteCacheKey(const RemoteProfile& prof, const std::wstring& remote_dir) {
    return ProfileCachePrefix(prof) + NormalizeRemotePath(remote_dir);
}

bool LoadCachedRemoteDir(const RemoteProfile& prof, const std::wstring& remote_dir,
                         std::vector<RemoteEntry>& out_entries) {
    std::lock_guard<std::mutex> lock(g_cache_mu);
    EnsureLoadedLocked();
    const auto it = g_disk_cache.find(RemoteCacheKey(prof, remote_dir));
    if (it == g_disk_cache.end()) return false;
    out_entries = it->second;
    return true;
}

void SaveCachedRemoteDir(const RemoteProfile& prof, const std::wstring& remote_dir,
                         const std::vector<RemoteEntry>& entries) {
    std::lock_guard<std::mutex> lock(g_cache_mu);
    EnsureLoadedLocked();
    g_disk_cache[RemoteCacheKey(prof, remote_dir)] = entries;
    FlushLocked();
}

void RemoveCachedRemoteDir(const RemoteProfile& prof, const std::wstring& remote_dir) {
    std::lock_guard<std::mutex> lock(g_cache_mu);
    EnsureLoadedLocked();
    if (g_disk_cache.erase(RemoteCacheKey(prof, remote_dir)) > 0) {
        FlushLocked();
    }
}

void RemoveCachedProfileDirs(const RemoteProfile& prof) {
    const std::wstring prefix = ProfileCachePrefix(prof);
    std::lock_guard<std::mutex> lock(g_cache_mu);
    EnsureLoadedLocked();
    bool erased = false;
    for (auto it = g_disk_cache.begin(); it != g_disk_cache.end(); ) {
        if (it->first.starts_with(prefix)) {
            it = g_disk_cache.erase(it);
            erased = true;
        } else {
            ++it;
        }
    }
    if (erased) FlushLocked();
}

void MigrateCachedProfileDirs(const RemoteProfile& old_prof, const RemoteProfile& new_prof) {
    const std::wstring old_prefix = ProfileCachePrefix(old_prof);
    const std::wstring new_prefix = ProfileCachePrefix(new_prof);
    if (old_prefix == new_prefix) return;

    std::lock_guard<std::mutex> lock(g_cache_mu);
    EnsureLoadedLocked();
    std::vector<std::pair<std::wstring, std::vector<RemoteEntry>>> moved;
    for (auto it = g_disk_cache.begin(); it != g_disk_cache.end(); ) {
        if (it->first.starts_with(old_prefix)) {
            moved.emplace_back(new_prefix + it->first.substr(old_prefix.size()), std::move(it->second));
            it = g_disk_cache.erase(it);
        } else {
            ++it;
        }
    }
    if (!moved.empty()) {
        for (auto& kv : moved) {
            g_disk_cache[std::move(kv.first)] = std::move(kv.second);
        }
        FlushLocked();
    }
}

void ClearRemoteListCache() {
    std::lock_guard<std::mutex> lock(g_cache_mu);
    EnsureLoadedLocked();
    g_disk_cache.clear();
    FlushLocked();
}

} // namespace blink::remote

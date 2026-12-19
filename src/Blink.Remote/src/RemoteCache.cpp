#include "Blink/Remote/RemoteClient.h"
#include "Blink/Core/FileBrowser.h"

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

namespace {

std::wstring TrimWideSpacesAndQuotes(std::wstring s) {
    auto is_trim = [](wchar_t ch) {
        return ch == L' ' || ch == L'\t' || ch == L'\r' || ch == L'\n' || ch == L'"';
    };
    while (!s.empty() && is_trim(s.front())) s.erase(s.begin());
    while (!s.empty() && is_trim(s.back())) s.pop_back();
    return s;
}

std::wstring StripHttpSchemeForMatch(std::wstring ep) {
    ep = TrimWideSpacesAndQuotes(std::move(ep));
    for (auto& ch : ep) {
        if (ch == L'\\') ch = L'/';
    }
    const std::wstring low = core::ToLowerFast(ep);
    if (low.starts_with(L"https://")) ep.erase(0, 8);
    else if (low.starts_with(L"http://")) ep.erase(0, 7);
    while (!ep.empty() && ep.back() == L'/') ep.pop_back();
    return ep;
}

} // namespace

bool IsRemoteLocationUri(const std::wstring& raw_input) {
    std::wstring s = TrimWideSpacesAndQuotes(raw_input);
    if (s.empty()) return false;
    for (auto& ch : s) {
        if (ch == L'\\') ch = L'/';
    }
    const std::wstring low = core::ToLowerFast(s);
    return low.starts_with(L"sftp:/") || low.starts_with(L"webdav:/");
}

std::wstring FormatRemoteLocationUri(const RemoteProfile& prof, const std::wstring& remote_dir) {
    const std::wstring scheme = (prof.protocol == RemoteProtocol::Sftp) ? L"sftp://" : L"webdav://";
    const std::wstring label = prof.name.empty() ? StripHttpSchemeForMatch(prof.endpoint) : prof.name;
    return scheme + label + NormalizeRemotePath(remote_dir);
}

bool TryParseRemoteLocationUri(const std::wstring& raw_input,
                               const std::vector<RemoteProfile>& profiles,
                               int fallback_remote_idx,
                               int& out_remote_idx,
                               std::wstring& out_remote_dir,
                               std::wstring* out_host_token) {
    out_remote_idx = -1;
    out_remote_dir = L"/";
    if (out_host_token) out_host_token->clear();

    std::wstring s = TrimWideSpacesAndQuotes(raw_input);
    if (s.empty()) return false;
    for (auto& ch : s) {
        if (ch == L'\\') ch = L'/';
    }
    const std::wstring low = core::ToLowerFast(s);
    const bool is_sftp = low.starts_with(L"sftp:/");
    const bool is_dav = low.starts_with(L"webdav:/");
    if (!is_sftp && !is_dav) return false;

    const RemoteProtocol wanted_proto = is_sftp ? RemoteProtocol::Sftp : RemoteProtocol::WebDav;
    size_t pos = is_sftp ? 5 : 7; // right after "sftp:" or "webdav:"
    while (pos < s.size() && (s[pos] == L'/' || s[pos] == L' ')) {
        ++pos;
    }
    const std::wstring rest = s.substr(pos);
    const std::wstring rest_low = core::ToLowerFast(rest);

    auto match_prefix_boundary = [&](const std::wstring& candidate_raw, size_t& out_consumed) -> bool {
        const std::wstring key = TrimWideSpacesAndQuotes(candidate_raw);
        if (key.empty()) return false;
        const std::wstring key_low = core::ToLowerFast(key);
        if (!rest_low.starts_with(key_low)) return false;
        size_t after = key_low.size();
        while (after < rest.size() && rest[after] == L' ') {
            ++after;
        }
        if (after == rest.size() || rest[after] == L'/') {
            out_consumed = after;
            return true;
        }
        return false;
    };

    int best_idx = -1;
    int best_proto_score = -1;
    size_t best_key_len = 0;
    size_t best_consumed = 0;

    for (int i = 0; i < static_cast<int>(profiles.size()); ++i) {
        const auto& rp = profiles[static_cast<size_t>(i)];
        if (rp.protocol == RemoteProtocol::Smb) continue;
        const int proto_score = (rp.protocol == wanted_proto) ? 1 : 0;

        const std::wstring candidates[3] = {
            rp.name,
            rp.endpoint,
            StripHttpSchemeForMatch(rp.endpoint),
        };
        for (const auto& cand : candidates) {
            if (cand.empty()) continue;
            size_t consumed = 0;
            if (match_prefix_boundary(cand, consumed)) {
                const size_t klen = TrimWideSpacesAndQuotes(cand).size();
                if (proto_score > best_proto_score ||
                    (proto_score == best_proto_score && klen > best_key_len)) {
                    best_idx = i;
                    best_proto_score = proto_score;
                    best_key_len = klen;
                    best_consumed = consumed;
                }
            }
        }
    }

    if (best_idx >= 0) {
        const std::wstring raw_dir = (best_consumed < rest.size()) ? rest.substr(best_consumed) : L"/";
        out_remote_idx = best_idx;
        out_remote_dir = NormalizeRemotePath(raw_dir);
        if (out_host_token) {
            const auto& bp = profiles[static_cast<size_t>(best_idx)];
            *out_host_token = bp.name.empty() ? bp.endpoint : bp.name;
        }
        return true;
    }

    const size_t slash = rest.find(L'/');
    std::wstring host_tok = (slash == std::wstring::npos) ? rest : rest.substr(0, slash);
    while (!host_tok.empty() && host_tok.back() == L' ') host_tok.pop_back();
    if (out_host_token) *out_host_token = host_tok;

    if (host_tok.empty() &&
        fallback_remote_idx >= 0 &&
        fallback_remote_idx < static_cast<int>(profiles.size()) &&
        profiles[static_cast<size_t>(fallback_remote_idx)].protocol != RemoteProtocol::Smb) {
        out_remote_idx = fallback_remote_idx;
        out_remote_dir = NormalizeRemotePath(slash == std::wstring::npos ? L"/" : rest.substr(slash));
        return true;
    }
    return false;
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

#include "Blink/Core/BlkIndex.h"
#include "Blink/Core/FileBrowser.h"

#include <algorithm>
#include <cstring>
#include <mutex>
#include <shlobj.h>
#include <sstream>
#include <windows.h>

namespace blink::core {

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

std::wstring Utf8ToWide(const char* s, size_t len) {
    if (!s || len == 0) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s, static_cast<int>(len), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s, static_cast<int>(len), out.data(), n);
    return out;
}

std::wstring KnownDir(REFKNOWNFOLDERID id, const wchar_t* fallback) {
    PWSTR raw = nullptr;
    std::wstring dir;
    if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &raw)) && raw) {
        dir = raw;
        CoTaskMemFree(raw);
    } else {
        dir = fallback;
    }
    dir += L"\\BlinkV2";
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir;
}

bool FileExistsNonEmpty(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) return false;
    return (fad.nFileSizeHigh > 0 || fad.nFileSizeLow >= sizeof(BlkHeader));
}

bool ContainsAsciiLower(const char* hay, size_t hay_len, const std::string& needle) {
    if (needle.empty()) return true;
    if (needle.size() > hay_len) return false;
    const char first = needle[0];
    const size_t limit = hay_len - needle.size() + 1;
    size_t pos = 0;
    while (pos < limit) {
        const void* found = std::memchr(hay + pos, first, limit - pos);
        if (!found) return false;
        const size_t idx = static_cast<const char*>(found) - hay;
        if (needle.size() == 1 || std::memcmp(hay + idx + 1, needle.data() + 1, needle.size() - 1) == 0) {
            return true;
        }
        pos = idx + 1;
    }
    return false;
}

} // namespace

std::wstring DefaultSystemIndexPath() {
    return KnownDir(FOLDERID_ProgramData, L"C:\\ProgramData") + L"\\index.blk6";
}

std::wstring DefaultUserIndexPath() {
    return KnownDir(FOLDERID_LocalAppData, L".") + L"\\index.blk6";
}

std::wstring ResolveBestIndexPath() {
    const auto sys_path = DefaultSystemIndexPath();
    const auto usr_path = DefaultUserIndexPath();
    const bool has_sys = FileExistsNonEmpty(sys_path);
    const bool has_usr = FileExistsNonEmpty(usr_path);
    if (has_sys && has_usr) {
        WIN32_FILE_ATTRIBUTE_DATA s_fad{}, u_fad{};
        if (GetFileAttributesExW(sys_path.c_str(), GetFileExInfoStandard, &s_fad) &&
            GetFileAttributesExW(usr_path.c_str(), GetFileExInfoStandard, &u_fad)) {
            const uint64_t st = (static_cast<uint64_t>(s_fad.ftLastWriteTime.dwHighDateTime) << 32) |
                                s_fad.ftLastWriteTime.dwLowDateTime;
            const uint64_t ut = (static_cast<uint64_t>(u_fad.ftLastWriteTime.dwHighDateTime) << 32) |
                                u_fad.ftLastWriteTime.dwLowDateTime;
            return (st >= ut) ? sys_path : usr_path;
        }
    }
    if (has_sys) return sys_path;
    return usr_path;
}

BlkIndex::~BlkIndex() {
    Close();
}

void BlkIndex::Close() {
    if (view_) {
        UnmapViewOfFile(view_);
        view_ = nullptr;
    }
    if (mapping_handle_) {
        CloseHandle(mapping_handle_);
        mapping_handle_ = nullptr;
    }
    if (file_handle_ && file_handle_ != INVALID_HANDLE_VALUE) {
        CloseHandle(file_handle_);
        file_handle_ = nullptr;
    }
    view_size_ = 0;
    header_ = nullptr;
    volumes_ = nullptr;
    nodes_ = nullptr;
    name_arena_ = nullptr;
    lower_arena_ = nullptr;
    pinyin_arena_ = nullptr;
}

bool BlkIndex::Open(const std::wstring& path) {
    Close();
    LARGE_INTEGER t0{}, t1{}, freq{};
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);

    HANDLE fh = CreateFileW(
        path.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_RANDOM_ACCESS,
        nullptr);
    if (fh == INVALID_HANDLE_VALUE) return false;

    LARGE_INTEGER fsize{};
    if (!GetFileSizeEx(fh, &fsize) || fsize.QuadPart < static_cast<LONGLONG>(sizeof(BlkHeader))) {
        CloseHandle(fh);
        return false;
    }

    HANDLE mh = CreateFileMappingW(fh, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (!mh) {
        CloseHandle(fh);
        return false;
    }

    const auto* view = static_cast<const uint8_t*>(MapViewOfFile(mh, FILE_MAP_READ, 0, 0, 0));
    if (!view) {
        CloseHandle(mh);
        CloseHandle(fh);
        return false;
    }

    const size_t total = static_cast<size_t>(fsize.QuadPart);
    const auto* hdr = reinterpret_cast<const BlkHeader*>(view);
    if (hdr->magic != kBlkMagic || hdr->version != kBlkVersion) {
        UnmapViewOfFile(view);
        CloseHandle(mh);
        CloseHandle(fh);
        return false;
    }

    // Verify header checksum & section bounds
    BlkHeader copy = *hdr;
    copy.checksum_fnv64 = 0;
    const uint64_t expected_chk = Fnv1a64(&copy, sizeof(copy));
    const size_t vol_off = sizeof(BlkHeader);
    const size_t node_off = vol_off + static_cast<size_t>(hdr->volume_count) * sizeof(BlkVolume);
    const size_t name_off = node_off + static_cast<size_t>(hdr->node_count) * sizeof(BlkNode);
    const size_t lower_off = name_off + static_cast<size_t>(hdr->name_arena_bytes);
    const size_t pinyin_off = lower_off + static_cast<size_t>(hdr->lower_arena_bytes);
    const size_t end_off = pinyin_off + static_cast<size_t>(hdr->pinyin_arena_bytes);

    if (hdr->checksum_fnv64 != expected_chk || end_off > total) {
        UnmapViewOfFile(view);
        CloseHandle(mh);
        CloseHandle(fh);
        return false;
    }

    file_handle_ = fh;
    mapping_handle_ = mh;
    view_ = view;
    view_size_ = total;
    header_ = hdr;
    volumes_ = reinterpret_cast<const BlkVolume*>(view + vol_off);
    nodes_ = reinterpret_cast<const BlkNode*>(view + node_off);
    name_arena_ = reinterpret_cast<const char*>(view + name_off);
    lower_arena_ = reinterpret_cast<const char*>(view + lower_off);
    pinyin_arena_ = reinterpret_cast<const char*>(view + pinyin_off);
    file_path_ = path;

    QueryPerformanceCounter(&t1);
    open_ms_ = static_cast<double>(t1.QuadPart - t0.QuadPart) * 1000.0 /
               static_cast<double>(freq.QuadPart > 0 ? freq.QuadPart : 1);
    return true;
}

std::wstring BlkIndex::NodeNameWide(uint32_t idx) const {
    if (!header_ || idx >= header_->node_count) return {};
    const auto& n = nodes_[idx];
    if (static_cast<uint64_t>(n.name_off) + n.name_len > header_->name_arena_bytes) return {};
    return Utf8ToWide(name_arena_ + n.name_off, n.name_len);
}

std::wstring BlkIndex::ReconstructPath(uint32_t idx) const {
    if (!header_ || idx >= header_->node_count) return {};
    std::vector<uint32_t> chain;
    chain.reserve(16);
    uint32_t cur = idx;
    for (int depth = 0; depth < 128 && cur != kInvalidNode && cur < header_->node_count; ++depth) {
        chain.push_back(cur);
        const uint32_t parent = nodes_[cur].parent_idx;
        if (parent == cur) break;
        cur = parent;
    }

    std::wstring path;
    for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
        const std::wstring seg = NodeNameWide(*it);
        if (path.empty()) {
            path = seg;
        } else if (path.back() == L'\\') {
            path += seg;
        } else {
            path.push_back(L'\\');
            path += seg;
        }
    }
    return path;
}

BlkSearchResult BlkIndex::Search(const BlkSearchQuery& q, ThreadPool* pool) const {
    LARGE_INTEGER t0{}, t1{}, freq{};
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);

    BlkSearchResult res;
    if (!header_ || header_->node_count == 0) return res;

    // Parse query tokens (supports spaces, ext:xxx, dir:, file:)
    std::vector<std::string> tokens;
    uint16_t ext_filter_hash = 0;
    bool dirs_only = q.dirs_only;
    bool files_only = q.files_only;

    std::wstringstream wss(ToLowerFast(q.text));
    std::wstring wtok;
    while (wss >> wtok) {
        if (wtok.starts_with(L"ext:") && wtok.size() > 4) {
            const std::string fake = "x." + WideToUtf8(wtok.substr(4));
            ext_filter_hash = HashExtensionLower(fake.data(), fake.size());
            files_only = true;
        } else if (wtok == L"dir:" || wtok == L"folder:") {
            dirs_only = true;
        } else if (wtok == L"file:") {
            files_only = true;
        } else {
            tokens.push_back(WideToUtf8(wtok));
        }
    }

    const uint32_t n = header_->node_count;
    const uint32_t cap = std::max<uint32_t>(1, q.max_results);
    const std::wstring root_lower = ToLowerFast(NormalizeDirectoryPath(q.root_filter));

    struct RawMatch {
        uint32_t idx;
        int32_t score;
    };

    // ThreadPool::ParallelFor dispatches up to (WorkerCount() + 1) concurrent chunks
    // (slot 0 on the calling thread, slots 1..WorkerCount() on worker threads).
    // Allocate one dedicated shard per slot so two threads NEVER collide on the same vector!
    const uint32_t shard_count = (pool && n >= 8192) ? (pool->WorkerCount() + 1u) : 1u;
    std::vector<std::vector<RawMatch>> shards(shard_count);
    std::vector<uint32_t> shard_totals(shard_count, 0);

    auto scan_range = [&](size_t begin, size_t end, uint32_t widx) {
        if (widx >= shard_count) return;
        auto& out = shards[widx];
        uint32_t local_total = 0;
        const size_t shard_cap = static_cast<size_t>(cap) * 2 + 64;

        for (size_t i = begin; i < end; ++i) {
            const auto& node = nodes_[i];
            const bool is_dir = (node.flags & kBlkFlagDir) != 0;
            if (dirs_only && !is_dir) continue;
            if (files_only && is_dir) continue;
            if (ext_filter_hash != 0 && node.ext_hash != ext_filter_hash) continue;

            const size_t loff = node.lower_off;
            const size_t llen = (loff < header_->lower_arena_bytes)
                ? std::min<size_t>(node.name_len, static_cast<size_t>(header_->lower_arena_bytes - loff))
                : 0;
            const char* lstr = (llen > 0) ? (lower_arena_ + loff) : "";

            bool all_ok = true;
            int32_t score = is_dir ? 25 : 0;
            for (const auto& tok : tokens) {
                if (ContainsAsciiLower(lstr, llen, tok)) {
                    if (llen == tok.size()) score += 120;
                    else if (std::memcmp(lstr, tok.data(), tok.size()) == 0) score += 60;
                    else score += 20;
                } else if (node.pinyin_off != kInvalidNode &&
                           node.pinyin_off < header_->pinyin_arena_bytes) {
                    const char* py = pinyin_arena_ + node.pinyin_off;
                    const size_t max_py = static_cast<size_t>(header_->pinyin_arena_bytes - node.pinyin_off);
                    const void* nul = std::memchr(py, '\0', max_py);
                    const size_t pylen = nul ? static_cast<size_t>(static_cast<const char*>(nul) - py) : max_py;
                    if (ContainsAsciiLower(py, pylen, tok)) {
                        score += (pylen >= tok.size() && std::memcmp(py, tok.data(), tok.size()) == 0) ? 45 : 15;
                    } else {
                        all_ok = false;
                        break;
                    }
                } else {
                    all_ok = false;
                    break;
                }
            }
            if (!all_ok) continue;

            ++local_total;
            if (out.size() < shard_cap) {
                score -= static_cast<int32_t>(std::min<uint16_t>(node.name_len, 80)) / 4;
                out.push_back({static_cast<uint32_t>(i), score});
            }
        }
        shard_totals[widx] += local_total;
    };

    if (pool && shard_count > 1) {
        pool->ParallelFor(TaskLane::Realtime, n, 4096, scan_range);
    } else {
        scan_range(0, n, 0);
    }

    std::vector<RawMatch> merged;
    for (uint32_t s = 0; s < shard_count; ++s) {
        res.total_matches += shard_totals[s];
        merged.insert(merged.end(), shards[s].begin(), shards[s].end());
    }

    std::sort(merged.begin(), merged.end(), [](const RawMatch& a, const RawMatch& b) {
        return a.score > b.score;
    });

    res.hits.reserve(std::min<size_t>(merged.size(), cap));
    for (const auto& m : merged) {
        std::wstring full = ReconstructPath(m.idx);
        if (!root_lower.empty()) {
            const std::wstring fl = ToLowerFast(full);
            if (!fl.starts_with(root_lower)) continue;
        }
        const auto& node = nodes_[m.idx];
        res.hits.push_back({
            m.idx,
            NodeNameWide(m.idx),
            std::move(full),
            node.size_bytes,
            node.modified_ft,
            node.flags,
            m.score
        });
        if (res.hits.size() >= cap) break;
    }

    QueryPerformanceCounter(&t1);
    res.elapsed_ms = static_cast<double>(t1.QuadPart - t0.QuadPart) * 1000.0 /
                     static_cast<double>(freq.QuadPart > 0 ? freq.QuadPart : 1);
    return res;
}

uint32_t BlkIndex::FindDirectoryNodeFast(const std::wstring& dir_path) const {
    if (!header_ || header_->node_count == 0) return kInvalidNode;
    const std::wstring norm = ToLowerFast(NormalizeDirectoryPath(dir_path));
    if (norm.empty()) return kInvalidNode;

    // Fast path 1: check untruncated volume root nodes directly in O(V)
    // (BlkVolume::root_path is a 16-wchar summary preview, whereas root_node_idx stores the full path in name_arena_)
    for (uint32_t v = 0; v < header_->volume_count; ++v) {
        const uint32_t ridx = volumes_[v].root_node_idx;
        if (ridx < header_->node_count &&
            ToLowerFast(NormalizeDirectoryPath(NodeNameWide(ridx))) == norm) {
            return ridx;
        }
    }

    // Fast path 2: prefilter non-root directories by lowercase UTF-8 leaf name before calling ReconstructPath()
    // (cuts 500k-node directory lookup from ~18ms down to <0.18ms!)
    std::wstring leaf_w = norm;
    if (leaf_w.size() > 3 && leaf_w.back() == L'\\') leaf_w.pop_back();
    const size_t slash = leaf_w.find_last_of(L'\\');
    if (slash != std::wstring::npos && slash + 1 < leaf_w.size()) {
        leaf_w = leaf_w.substr(slash + 1);
    }
    const std::string leaf_utf8 = WideToUtf8(leaf_w);

    for (uint32_t i = 0; i < header_->node_count; ++i) {
        const auto& node = nodes_[i];
        if ((node.flags & kBlkFlagDir) == 0) continue;
        if (node.parent_idx != kInvalidNode && !leaf_utf8.empty()) {
            const size_t loff = node.lower_off;
            if (loff >= header_->lower_arena_bytes) continue;
            const void* nul = std::memchr(lower_arena_ + loff, '\0',
                                          static_cast<size_t>(header_->lower_arena_bytes - loff));
            const size_t llen = nul
                ? static_cast<size_t>(static_cast<const char*>(nul) - (lower_arena_ + loff))
                : static_cast<size_t>(node.name_len);
            if (llen != leaf_utf8.size() ||
                std::memcmp(lower_arena_ + loff, leaf_utf8.data(), llen) != 0) {
                continue;
            }
        }
        if (ToLowerFast(NormalizeDirectoryPath(ReconstructPath(i))) == norm) {
            return i;
        }
    }
    return kInvalidNode;
}

std::vector<BlkTreeSizeEntry> BlkIndex::TreeSizes(const std::wstring& root_path, uint32_t top_n) const {
    std::vector<BlkTreeSizeEntry> out;
    const uint32_t target_parent = FindDirectoryNodeFast(root_path);
    if (target_parent == kInvalidNode) return out;

    for (uint32_t i = 0; i < header_->node_count; ++i) {
        if (nodes_[i].parent_idx == target_parent) {
            out.push_back({
                NodeNameWide(i),
                ReconstructPath(i),
                nodes_[i].size_bytes,
                (nodes_[i].flags & kBlkFlagDir) != 0
            });
        }
    }
    std::sort(out.begin(), out.end(), [](const BlkTreeSizeEntry& a, const BlkTreeSizeEntry& b) {
        return a.size_bytes > b.size_bytes;
    });
    if (top_n > 0 && out.size() > top_n) out.resize(top_n);
    return out;
}

std::unordered_map<std::wstring, uint64_t> BlkIndex::LookupImmediateChildFolderSizes(
    const std::wstring& parent_dir,
    bool* out_has_valid_sizes) const {
    if (out_has_valid_sizes) *out_has_valid_sizes = false;
    std::unordered_map<std::wstring, uint64_t> out;
    const uint32_t target_parent = FindDirectoryNodeFast(parent_dir);
    if (target_parent == kInvalidNode) return out;

    const uint32_t vol_idx = (nodes_[target_parent].flags >> 24) & 0xFFu;
    const bool walked_with_sizes =
        (vol_idx < header_->volume_count) && (volumes_[vol_idx].is_mft_indexed == 0);
    if (!walked_with_sizes) {
        // USN_RECORD_V2 MFT scans do not carry file byte sizes; caller will use background FolderSizeScanner.
        return out;
    }
    if (out_has_valid_sizes) *out_has_valid_sizes = true;

    for (uint32_t i = 0; i < header_->node_count; ++i) {
        if (nodes_[i].parent_idx == target_parent && (nodes_[i].flags & kBlkFlagDir) != 0) {
            const std::wstring nm = NodeNameWide(i);
            if (!nm.empty()) {
                out[ToLowerFast(nm)] = nodes_[i].size_bytes;
            }
        }
    }
    return out;
}

} // namespace blink::core

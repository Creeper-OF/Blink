#include "Blink/Core/BlkIndex.h"
#include "Blink/Core/FileBrowser.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <deque>
#include <fstream>
#include <mutex>
#include <unordered_map>
#include <windows.h>
#include <winioctl.h>

namespace blink::core {

namespace {

constexpr DWORD kCloudOfflineAttrs =
    FILE_ATTRIBUTE_OFFLINE | FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS | FILE_ATTRIBUTE_RECALL_ON_OPEN;

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                                      nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}

uint32_t PackFlags(DWORD attrs, uint32_t vol_idx) {
    uint32_t f = (vol_idx & 0xFFu) << 24;
    if (attrs & FILE_ATTRIBUTE_DIRECTORY) f |= kBlkFlagDir;
    if (attrs & FILE_ATTRIBUTE_HIDDEN) f |= kBlkFlagHidden;
    if (attrs & FILE_ATTRIBUTE_REPARSE_POINT) f |= kBlkFlagReparse;
    if (attrs & kCloudOfflineAttrs) f |= kBlkFlagCloudOffline;
    return f;
}

struct BuildArenas {
    std::vector<BlkVolume> volumes;
    std::vector<BlkNode> nodes;
    std::string name_arena;
    std::string lower_arena;
    std::string pinyin_arena;

    uint32_t AddNode(uint32_t parent_idx, const std::wstring& name, uint32_t flags,
                     uint64_t size_bytes, uint64_t modified_ft, uint64_t frn) {
        const std::string utf8 = WideToUtf8(name);
        const std::string low = WideToUtf8(ToLowerFast(name));
        const std::string py = ExtractPinyinInitialsUtf8(name);

        BlkNode node{};
        node.parent_idx = parent_idx;
        node.name_off = static_cast<uint32_t>(name_arena.size());
        node.lower_off = static_cast<uint32_t>(lower_arena.size());
        node.name_len = static_cast<uint16_t>(std::min<size_t>(utf8.size(), 65535));
        node.flags = flags;
        node.size_bytes = size_bytes;
        node.modified_ft = modified_ft;
        node.frn = frn;
        if ((flags & kBlkFlagDir) == 0) {
            node.ext_hash = HashExtensionLower(low.data(), low.size());
        }

        name_arena.append(utf8.data(), node.name_len);
        name_arena.push_back('\0');
        lower_arena.append(low.data(), std::min<size_t>(low.size(), 65535));
        lower_arena.push_back('\0');

        if (!py.empty()) {
            node.pinyin_off = static_cast<uint32_t>(pinyin_arena.size());
            pinyin_arena.append(py);
            pinyin_arena.push_back('\0');
        } else {
            node.pinyin_off = kInvalidNode;
        }

        const uint32_t idx = static_cast<uint32_t>(nodes.size());
        nodes.push_back(node);
        return idx;
    }
};

// Fast direct NTFS Master File Table scan via FSCTL_ENUM_USN_DATA (requires Admin / Service).
bool TryScanNtfsMft(const std::wstring& root_path, uint32_t vol_idx, BuildArenas& out) {
    if (root_path.size() < 2 || root_path[1] != L':' || root_path.size() > 3) return false;
    const wchar_t drive = root_path[0];
    std::wstring vol_dev = L"\\\\.\\";
    vol_dev.push_back(drive);
    vol_dev.push_back(L':');

    HANDLE hvol = CreateFileW(
        vol_dev.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS,
        nullptr);
    if (hvol == INVALID_HANDLE_VALUE) return false;

    USN_JOURNAL_DATA_V0 journal{};
    DWORD bytes = 0;
    const bool has_journal = DeviceIoControl(
        hvol, FSCTL_QUERY_USN_JOURNAL, nullptr, 0, &journal, sizeof(journal), &bytes, nullptr) != 0;

    MFT_ENUM_DATA_V0 med{};
    med.StartFileReferenceNumber = 0;
    med.LowUsn = 0;
    med.HighUsn = has_journal ? journal.NextUsn : MAXLONGLONG;

    std::vector<uint8_t> buf(1024 * 1024); // 1 MB kernel read buffer
    struct TempRec {
        uint64_t frn;
        uint64_t parent_frn;
        uint32_t node_idx;
    };
    std::vector<TempRec> temp;
    temp.reserve(65536);

    const std::wstring root_norm = std::wstring(1, drive) + L":\\";
    const uint32_t root_idx = out.AddNode(
        kInvalidNode, root_norm, PackFlags(FILE_ATTRIBUTE_DIRECTORY, vol_idx), 0, 0, 0x0005000000000005ULL);

    std::unordered_map<uint64_t, uint32_t> frn_map;
    frn_map.reserve(65536);
    frn_map[5ULL] = root_idx; // Standard NTFS root FRN (low 48 bits = 5)

    bool ok = true;
    while (true) {
        bytes = 0;
        if (!DeviceIoControl(hvol, FSCTL_ENUM_USN_DATA, &med, sizeof(med),
                             buf.data(), static_cast<DWORD>(buf.size()), &bytes, nullptr)) {
            const DWORD err = GetLastError();
            if (err != ERROR_HANDLE_EOF) ok = false;
            break;
        }
        if (bytes <= sizeof(USN)) break;

        med.StartFileReferenceNumber = *reinterpret_cast<const DWORDLONG*>(buf.data());
        DWORD off = sizeof(USN);
        while (off + sizeof(USN_RECORD_V2) <= bytes) {
            const auto* rec = reinterpret_cast<const USN_RECORD_V2*>(buf.data() + off);
            if (rec->RecordLength == 0 || off + rec->RecordLength > bytes) break;

            const wchar_t* name_ptr = reinterpret_cast<const wchar_t*>(
                reinterpret_cast<const uint8_t*>(rec) + rec->FileNameOffset);
            const size_t name_chars = rec->FileNameLength / sizeof(wchar_t);
            std::wstring name(name_ptr, name_chars);

            const uint64_t frn48 = rec->FileReferenceNumber & 0x0000FFFFFFFFFFFFULL;
            const uint64_t pfrn48 = rec->ParentFileReferenceNumber & 0x0000FFFFFFFFFFFFULL;

            const uint32_t nidx = out.AddNode(
                root_idx, name, PackFlags(rec->FileAttributes, vol_idx), 0, 0, frn48);
            frn_map[frn48] = nidx;
            temp.push_back({frn48, pfrn48, nidx});
            off += rec->RecordLength;
        }
    }
    CloseHandle(hvol);

    if (!ok && temp.empty()) return false;

    for (const auto& t : temp) {
        auto it = frn_map.find(t.parent_frn);
        if (it != frn_map.end() && it->second != t.node_idx) {
            out.nodes[t.node_idx].parent_idx = it->second;
        }
    }

    BlkVolume vol{};
    wcsncpy_s(vol.root_path, root_norm.c_str(), _TRUNCATE);
    vol.root_node_idx = root_idx;
    vol.node_count = static_cast<uint32_t>(temp.size()) + 1;
    vol.journal_id = has_journal ? journal.UsnJournalID : 0;
    vol.last_usn = has_journal ? journal.NextUsn : 0;
    vol.is_mft_indexed = 1;
    out.volumes.push_back(vol);
    return true;
}

// Fast unprivileged parallel directory tree walker (works for any standard user without UAC).
void WalkDirectoryTree(const std::wstring& root_path, uint32_t vol_idx, BuildArenas& out, ThreadPool* pool) {
    const std::wstring norm = NormalizeDirectoryPath(root_path);
    if (norm.empty()) return;

    const uint32_t root_idx = out.AddNode(
        kInvalidNode, norm, PackFlags(FILE_ATTRIBUTE_DIRECTORY, vol_idx), 0, 0, 0);

    struct DirJob {
        std::wstring path;
        uint32_t parent_idx;
    };

    std::vector<DirJob> frontier;
    frontier.push_back({norm, root_idx});
    uint32_t added = 1;

    while (!frontier.empty()) {
        const size_t batch_n = frontier.size();
        struct BatchOut {
            std::vector<FileEntry> entries;
            uint32_t parent_idx = 0;
            std::wstring dir_path;
        };
        std::vector<BatchOut> results(batch_n);

        auto worker = [&](size_t begin, size_t end, uint32_t) {
            for (size_t i = begin; i < end; ++i) {
                auto listing = EnumerateDirectory(frontier[i].path, true);
                results[i].entries = std::move(listing.entries);
                results[i].parent_idx = frontier[i].parent_idx;
                results[i].dir_path = frontier[i].path;
            }
        };

        if (pool && batch_n >= 4) {
            pool->ParallelFor(TaskLane::BackgroundUi, batch_n, 2, worker);
        } else {
            worker(0, batch_n, 0);
        }

        std::vector<DirJob> next_frontier;
        for (auto& r : results) {
            for (const auto& e : r.entries) {
                const uint32_t nidx = out.AddNode(
                    r.parent_idx, e.name, PackFlags(e.attributes, vol_idx),
                    e.size_bytes, e.modified_ft, 0);
                ++added;
                // Index junctions/symlinks themselves, but do not infinitely recurse into reparse loops
                if (e.is_directory && !e.is_reparse) {
                    next_frontier.push_back({JoinPath(r.dir_path, e.name), nidx});
                }
            }
        }
        frontier = std::move(next_frontier);
    }

    BlkVolume vol{};
    wcsncpy_s(vol.root_path, norm.c_str(), _TRUNCATE);
    vol.root_node_idx = root_idx;
    vol.node_count = added;
    vol.is_mft_indexed = 0;
    out.volumes.push_back(vol);
}

void RollupFolderSizes(std::vector<BlkNode>& nodes) {
    for (size_t i = 0; i < nodes.size(); ++i) {
        if ((nodes[i].flags & kBlkFlagDir) != 0) continue;
        const uint64_t sz = nodes[i].size_bytes;
        if (sz == 0) continue;
        uint32_t cur = nodes[i].parent_idx;
        for (int depth = 0; depth < 128 && cur != kInvalidNode && cur < nodes.size(); ++depth) {
            nodes[cur].size_bytes += sz;
            const uint32_t next = nodes[cur].parent_idx;
            if (next == cur) break;
            cur = next;
        }
    }
}

} // namespace

BlkBuildStats BuildBlkIndex(const std::vector<std::wstring>& roots,
                            const std::wstring& output_path,
                            ThreadPool* pool,
                            bool prefer_mft) {
    LARGE_INTEGER t0{}, t1{}, t2{}, freq{};
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);

    BlkBuildStats stats;
    stats.output_path = output_path;

    BuildArenas arenas;
    arenas.nodes.reserve(65536);
    arenas.name_arena.reserve(2 * 1024 * 1024);
    arenas.lower_arena.reserve(2 * 1024 * 1024);

    for (uint32_t vi = 0; vi < static_cast<uint32_t>(roots.size()); ++vi) {
        const std::wstring r = NormalizeDirectoryPath(roots[vi]);
        if (r.empty()) continue;

        if (prefer_mft && TryScanNtfsMft(r, vi, arenas)) {
            stats.used_mft = true;
        } else {
            WalkDirectoryTree(r, vi, arenas, pool);
        }
    }

    RollupFolderSizes(arenas.nodes);

    QueryPerformanceCounter(&t1);
    stats.scan_ms = static_cast<double>(t1.QuadPart - t0.QuadPart) * 1000.0 /
                    static_cast<double>(freq.QuadPart > 0 ? freq.QuadPart : 1);

    FILETIME now_ft{};
    GetSystemTimeAsFileTime(&now_ft);

    BlkHeader hdr{};
    hdr.magic = kBlkMagic;
    hdr.version = kBlkVersion;
    hdr.volume_count = static_cast<uint32_t>(arenas.volumes.size());
    hdr.node_count = static_cast<uint32_t>(arenas.nodes.size());
    hdr.name_arena_bytes = arenas.name_arena.size();
    hdr.lower_arena_bytes = arenas.lower_arena.size();
    hdr.pinyin_arena_bytes = arenas.pinyin_arena.size();
    hdr.build_time_ft = (static_cast<uint64_t>(now_ft.dwHighDateTime) << 32) | now_ft.dwLowDateTime;
    for (const auto& v : arenas.volumes) {
        if (v.last_usn > hdr.last_usn) hdr.last_usn = v.last_usn;
    }
    hdr.checksum_fnv64 = 0;
    hdr.checksum_fnv64 = Fnv1a64(&hdr, sizeof(hdr));

    const std::wstring tmp_path = output_path + L".tmp";
    {
        std::ofstream out(tmp_path, std::ios::binary | std::ios::trunc);
        if (!out) {
            stats.error = L"无法创建索引临时文件";
            return stats;
        }
        out.write(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
        if (!arenas.volumes.empty()) {
            out.write(reinterpret_cast<const char*>(arenas.volumes.data()),
                      static_cast<std::streamsize>(arenas.volumes.size() * sizeof(BlkVolume)));
        }
        if (!arenas.nodes.empty()) {
            out.write(reinterpret_cast<const char*>(arenas.nodes.data()),
                      static_cast<std::streamsize>(arenas.nodes.size() * sizeof(BlkNode)));
        }
        if (!arenas.name_arena.empty()) {
            out.write(arenas.name_arena.data(), static_cast<std::streamsize>(arenas.name_arena.size()));
        }
        if (!arenas.lower_arena.empty()) {
            out.write(arenas.lower_arena.data(), static_cast<std::streamsize>(arenas.lower_arena.size()));
        }
        if (!arenas.pinyin_arena.empty()) {
            out.write(arenas.pinyin_arena.data(), static_cast<std::streamsize>(arenas.pinyin_arena.size()));
        }
        out.flush();
        if (!out.good()) {
            stats.error = L"写入索引文件失败";
            return stats;
        }
    }

    if (!MoveFileExW(tmp_path.c_str(), output_path.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmp_path.c_str());
        stats.error = L"无法原子替换索引文件（可能正被占用）";
        return stats;
    }

    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (GetFileAttributesExW(output_path.c_str(), GetFileExInfoStandard, &fad)) {
        stats.index_file_bytes = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
    }
    stats.volume_count = hdr.volume_count;
    stats.node_count = hdr.node_count;

    QueryPerformanceCounter(&t2);
    stats.write_ms = static_cast<double>(t2.QuadPart - t1.QuadPart) * 1000.0 /
                     static_cast<double>(freq.QuadPart > 0 ? freq.QuadPart : 1);
    return stats;
}

} // namespace blink::core

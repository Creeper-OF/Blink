#pragma once

#include "Blink/Core/ThreadPool.h"

#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

namespace blink::core {

constexpr uint32_t kBlkMagic = 0x364B4C42u; // "BLK6" little-endian
constexpr uint32_t kBlkVersion = 1u;
constexpr uint32_t kInvalidNode = 0xFFFFFFFFu;

constexpr uint32_t kBlkFlagDir          = 1u << 0;
constexpr uint32_t kBlkFlagHidden       = 1u << 1;
constexpr uint32_t kBlkFlagReparse      = 1u << 2;
constexpr uint32_t kBlkFlagCloudOffline = 1u << 3;

#pragma pack(push, 1)
struct BlkHeader {
    uint32_t magic = kBlkMagic;
    uint32_t version = kBlkVersion;
    uint32_t volume_count = 0;
    uint32_t node_count = 0;
    uint64_t name_arena_bytes = 0;
    uint64_t lower_arena_bytes = 0;
    uint64_t pinyin_arena_bytes = 0;
    uint64_t build_time_ft = 0;
    int64_t  last_usn = 0;
    uint64_t checksum_fnv64 = 0;
};

struct BlkVolume {
    wchar_t  root_path[16]{};   // e.g. L"C:\\" or L"D:\\Work"
    uint32_t root_node_idx = kInvalidNode;
    uint32_t node_count = 0;
    uint64_t journal_id = 0;
    int64_t  last_usn = 0;
    uint32_t is_mft_indexed = 0;
    uint32_t reserved = 0;
};

struct BlkNode {
    uint32_t parent_idx = kInvalidNode;
    uint32_t name_off = 0;      // Offset in UTF-8 name arena
    uint32_t lower_off = 0;     // Offset in UTF-8 lowercase arena
    uint32_t pinyin_off = kInvalidNode; // Offset in ASCII pinyin-initials arena
    uint16_t name_len = 0;
    uint16_t ext_hash = 0;
    uint32_t flags = 0;         // Low bits = flags, top 8 bits = volume_idx
    uint64_t size_bytes = 0;    // File bytes OR rolled-up folder subtree bytes
    uint64_t modified_ft = 0;
    uint64_t frn = 0;           // NTFS File Reference Number (0 if walked)
};
#pragma pack(pop)

struct BlkSearchQuery {
    std::wstring text;
    std::wstring root_filter;   // Optional prefix filter (normalized lowercase)
    bool dirs_only = false;
    bool files_only = false;
    uint32_t max_results = 300;
};

struct BlkSearchHit {
    uint32_t node_idx = kInvalidNode;
    std::wstring name;
    std::wstring full_path;
    uint64_t size_bytes = 0;
    uint64_t modified_ft = 0;
    uint32_t flags = 0;
    int32_t score = 0;
};

struct BlkSearchResult {
    std::vector<BlkSearchHit> hits;
    uint32_t total_matches = 0;
    double elapsed_ms = 0.0;
};

struct BlkTreeSizeEntry {
    std::wstring name;
    std::wstring full_path;
    uint64_t size_bytes = 0;
    bool is_dir = false;
};

struct BlkBuildStats {
    uint32_t volume_count = 0;
    uint32_t node_count = 0;
    uint64_t index_file_bytes = 0;
    double scan_ms = 0.0;
    double write_ms = 0.0;
    bool used_mft = false;
    std::wstring output_path;
    std::wstring error;
};

// Default index file locations:
// Service-built system index: %ProgramData%\BlinkV2\index.blk6
// User fallback index:        %LOCALAPPDATA%\BlinkV2\index.blk6
std::wstring DefaultSystemIndexPath();
std::wstring DefaultUserIndexPath();
std::wstring ResolveBestIndexPath();

// Compact GBK-table Chinese Pinyin initials extractor (ASCII lowercase initials, empty if no CJK).
std::string ExtractPinyinInitialsUtf8(const std::wstring& w);
uint16_t HashExtensionLower(const char* lower_utf8, size_t len);
uint64_t Fnv1a64(const void* data, size_t len, uint64_t seed = 14695981039346656037ULL);

// Zero-deserialization memory-mapped reader for BLK6 index files.
class BlkIndex final {
public:
    BlkIndex() = default;
    ~BlkIndex();

    BlkIndex(const BlkIndex&) = delete;
    BlkIndex& operator=(const BlkIndex&) = delete;

    bool Open(const std::wstring& path);
    void Close();
    bool IsOpen() const noexcept { return view_ != nullptr; }

    const BlkHeader& Header() const noexcept { return *header_; }
    uint32_t NodeCount() const noexcept { return header_ ? header_->node_count : 0; }
    uint32_t VolumeCount() const noexcept { return header_ ? header_->volume_count : 0; }
    const BlkVolume* Volumes() const noexcept { return volumes_; }
    const BlkNode* Nodes() const noexcept { return nodes_; }
    const std::wstring& FilePath() const noexcept { return file_path_; }
    double LastOpenMs() const noexcept { return open_ms_; }

    std::wstring ReconstructPath(uint32_t node_idx) const;
    std::wstring NodeNameWide(uint32_t node_idx) const;

    BlkSearchResult Search(const BlkSearchQuery& q, ThreadPool* pool = nullptr) const;
    std::vector<BlkTreeSizeEntry> TreeSizes(const std::wstring& root_path, uint32_t top_n = 30) const;

    // Fast (<0.2ms) leaf-prefiltered lookup of immediate child directory rolled-up sizes (name_lower -> size_bytes).
    // Sets *out_has_valid_sizes = true only when the indexed volume actually recorded file byte sizes (non-USN-only).
    std::unordered_map<std::wstring, uint64_t> LookupImmediateChildFolderSizes(
        const std::wstring& parent_dir,
        bool* out_has_valid_sizes = nullptr) const;

private:
    uint32_t FindDirectoryNodeFast(const std::wstring& dir_path) const;

    void* file_handle_ = nullptr;
    void* mapping_handle_ = nullptr;
    const uint8_t* view_ = nullptr;
    size_t view_size_ = 0;

    const BlkHeader* header_ = nullptr;
    const BlkVolume* volumes_ = nullptr;
    const BlkNode* nodes_ = nullptr;
    const char* name_arena_ = nullptr;
    const char* lower_arena_ = nullptr;
    const char* pinyin_arena_ = nullptr;

    std::wstring file_path_;
    double open_ms_ = 0.0;
};

using BlkBuildProgressCallback = std::function<void(const std::wstring& stage, uint32_t scanned_nodes)>;

// Builds a BLK6 index file. Uses NTFS MFT direct scan when elevated/available,
// or falls back automatically to parallel multi-core directory walking.
BlkBuildStats BuildBlkIndex(
    const std::vector<std::wstring>& roots,
    const std::wstring& output_path,
    ThreadPool* pool = nullptr,
    bool prefer_mft = true,
    BlkBuildProgressCallback progress = nullptr);

} // namespace blink::core

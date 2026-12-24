#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace blink::core {

enum class FileCategory : uint8_t {
    Folder = 0,
    Generic,
    TextCode,
    Image,
    Audio,
    Video,
    Archive,
    Document,
    Executable
};

struct FileEntry {
    std::wstring name;
    std::wstring name_lower;
    std::wstring extension; // lowercase without dot, e.g. L"cpp"
    uint64_t size_bytes = 0;
    uint64_t modified_ft = 0; // FILETIME 64-bit
    uint64_t created_ft = 0;  // FILETIME 64-bit
    uint32_t attributes = 0;
    FileCategory category = FileCategory::Generic;
    bool is_directory = false;
    bool is_hidden = false;
    bool is_reparse = false;
    bool is_cloud_offline = false;
    bool is_saved_locally = false; // Verified local copy in RemoteSavedRegistry
};

struct DriveInfo {
    std::wstring root;      // e.g. L"C:\\"
    std::wstring label;     // e.g. L"Windows"
    std::wstring type_text;
    uint32_t drive_type = 0;
    uint64_t total_bytes = 0;
    uint64_t free_bytes = 0;
};

struct KnownPlace {
    std::wstring name;
    std::wstring path;
    std::wstring icon_glyph;
};

#ifndef BLINK_CORE_SORT_FIELD_DEFINED
#define BLINK_CORE_SORT_FIELD_DEFINED
enum class SortField : uint8_t {
    Name = 0,
    Modified = 1,
    Type = 2,
    Size = 3
};
#endif

struct DirectoryListing {
    std::wstring path;
    std::vector<FileEntry> entries;
    double elapsed_ms = 0.0;
    uint32_t win32_error = 0;
    std::wstring error_message;
};

// Fast, non-paranoid native directory enumeration (FindExInfoBasic + LARGE_FETCH).
// Works cleanly on local NTFS/FAT, OneDrive cloud folders, junctions/symlinks,
// mapped network drives, mounted ISOs, UNC paths, and \\wsl$.
DirectoryListing EnumerateDirectory(const std::wstring& dir_path, bool show_hidden = true);

std::vector<DriveInfo> EnumerateDrives();
// Zero-I/O kernel-only check (GetDriveTypeW + QueryDosDeviceW, cached per drive letter).
// Detects UNC paths, SMB/WebDAV DRIVE_REMOTE, and ALL third-party FUSE/WinFsp/Dokan/Rclone/RaiDrive/CloudDrive2 mounts!
bool IsPotentiallySlowOrVirtualPath(const std::wstring& path);
std::vector<KnownPlace> EnumerateKnownPlaces();

inline constexpr const wchar_t* kRecycleBinVirtualPath = L"shell:RecycleBinFolder";
bool IsRecycleBinPath(const std::wstring& raw_path);

std::wstring NormalizeDirectoryPath(const std::wstring& raw_path);
// Expands 8.3 DOS short components (e.g. "C:\Users\RUNNER~1\...\SCREEN~1.PNG") on fast local drives via GetLongPathNameW; zero I/O when no '~' is present.
std::wstring ExpandLocalShortPath(const std::wstring& raw_path);
std::wstring ParentDirectoryPath(const std::wstring& dir_path);
std::wstring JoinPath(const std::wstring& base, const std::wstring& child);

// Splits a file or subfolder target path into (parent_dir, leaf_name) for "Show in folder" / "/select".
// For drive roots ("C:\") or UNC share roots ("\\server\share"), out_parent_dir is the root and out_leaf_name is empty.
bool SplitRevealTarget(const std::wstring& raw_target,
                       std::wstring& out_parent_dir,
                       std::wstring& out_leaf_name);

// Parses all Windows Explorer & Blink "/select" CLI flag variants at args[io_index], advancing io_index if a separate path token is consumed.
// Supports: --select <p>, -select <p>, /select <p>, /select,<p>, /select, <p>, /select=<p>, /e,/select,<p>, /n,/e,/select,<p>, etc.
bool TryParseSelectCliArg(const std::vector<std::wstring>& args,
                          size_t& io_index,
                          std::wstring& out_select_path);

// Returns true if arg is a standalone legacy Explorer switch token (e.g. "/e", "/e,", "/n", "/n,", "/root") that should not be treated as a path.
bool IsIgnoredExplorerSwitchArg(const std::wstring& arg);

std::wstring FormatFileSize(uint64_t bytes);
std::wstring FormatFileTimeShort(uint64_t ft64);
FileCategory ClassifyExtension(const std::wstring& ext_lower, bool is_dir);

// Explorer-style natural numeric / semantic version & CJK Pinyin name comparator:
// - Arbitrary-length numeric runs: "Blink-2.9.8" < "Blink-2.9.9" < "Blink-2.9.10" < "Blink-2.9.11", "1.jpg" < "2.jpg" < "10.jpg"
// - Leading-zero tie-break: "001" < "01" < "1"
// - Cached GB2312/GBK Pinyin collation for CJK characters ("阿库露" < "壁纸" < "初音壁纸" < "人设")
// - Deterministic strict total order guaranteed safe for std::sort
int CompareNaturalNames(std::wstring_view a, std::wstring_view b) noexcept;
const wchar_t* SortFieldLabel(SortField field, bool is_recycle_bin = false) noexcept;
const wchar_t* SortFieldShortLabel(SortField field) noexcept;

void SortEntries(std::vector<FileEntry>& entries,
                 SortField field,
                 bool ascending,
                 const std::unordered_set<std::wstring>* known_sized_folders_lower = nullptr);
bool ContainsCaseInsensitive(const std::wstring& haystack_lower, const std::wstring& needle_lower);
std::wstring ToLowerFast(const std::wstring& s);

// Guarantees valid QPC frequency (> 1 Hz) and start timestamp across primary, child, and
// pre-warmed spare windows so frame/startup metrics never divide by a default qpc_freq=1.
void EnsureValidQpcTiming(int64_t& io_start_qpc, int64_t& io_qpc_freq) noexcept;
double ComputeElapsedMillisFromQpc(int64_t start_qpc, int64_t end_qpc, int64_t qpc_freq) noexcept;

// Fast zero-dependency embedded album cover parser for MP3 (ID3v2.2 PIC / v2.3 & v2.4 APIC) and
// FLAC (METADATA_BLOCK_PICTURE type 6). Reads only the front 192 KB header by default (expanding up to
// 2 MiB only when an identified tag/picture header explicitly spans past 192 KB) and strictly refuses
// dehydrated Cloud Files / OneDrive placeholders.
bool ExtractAudioEmbeddedCoverBytes(const uint8_t* data, size_t len, std::vector<uint8_t>& out_image_bytes);
bool ReadAudioEmbeddedCoverFromFile(const std::wstring& file_path, std::vector<uint8_t>& out_image_bytes);

// Smart stem-length detector for inline rename, batch rename, archive output & collision disambiguation:
// - Recognizes compound multi-part extensions (.tar.gz, .tar.xz, .tar.zst, .sql.gz, .nii.gz, .fastq.gz,
//   .7z.001, .part01.rar, .d.ts, .min.js.map, .module.css, .spec.ts, .xaml.cs, .g.i.cs, .grpc.pb.cc,
//   .exe.old, .sol.bak, .tar.gz.sha256, .asc/.sig, etc.) so the entire multi-part extension stays protected.
// - Preserves semantic versions & dates inside stems ("Blink-2.9.17-202612231945.exe" -> stem excludes only ".exe",
//   extensionless "Blink-2.9.17" -> full name).
// - Preserves leading-dot dotfiles (".gitignore" -> full name; ".env.local" -> ".env"; ".eslintrc.config.js" -> ".eslintrc").
// - Directories always select the full folder name.
size_t ComputeRenameStemLength(std::wstring_view filename, bool is_directory = false) noexcept;

// Directory Opus-style 3-stage F2 inline rename selection cycle:
//   Stage 1: Stem      [0, stem_len)
//   Stage 2: Full name [0, filename.size())
//   Stage 3: Extension [stem_len + 1, filename.size()) -> cycles back to Stage 1
void ComputeNextRenameSelectionRange(std::wstring_view filename,
                                     bool is_directory,
                                     size_t cur_start,
                                     size_t cur_end,
                                     size_t& out_start,
                                     size_t& out_end) noexcept;

enum class RenameExtensionAction : uint8_t {
    Unchanged = 0,
    MissingOriginalExt,
    ChangedExt
};

struct RenameExtensionCheck {
    RenameExtensionAction action = RenameExtensionAction::Unchanged;
    std::wstring old_ext;
    std::wstring new_ext;
    std::wstring rescued_name;
};

RenameExtensionCheck EvaluateRenameExtensionChange(std::wstring_view old_name,
                                                   std::wstring_view new_name,
                                                   bool is_directory);

} // namespace blink::core

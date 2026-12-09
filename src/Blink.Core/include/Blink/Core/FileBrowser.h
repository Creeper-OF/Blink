#pragma once

#include <cstdint>
#include <string>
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

enum class SortField : uint8_t {
    Name = 0,
    Modified = 1,
    Type = 2,
    Size = 3
};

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

std::wstring NormalizeDirectoryPath(const std::wstring& raw_path);
std::wstring ParentDirectoryPath(const std::wstring& dir_path);
std::wstring JoinPath(const std::wstring& base, const std::wstring& child);
std::wstring FormatFileSize(uint64_t bytes);
std::wstring FormatFileTimeShort(uint64_t ft64);
FileCategory ClassifyExtension(const std::wstring& ext_lower, bool is_dir);

void SortEntries(std::vector<FileEntry>& entries, SortField field, bool ascending);
bool ContainsCaseInsensitive(const std::wstring& haystack_lower, const std::wstring& needle_lower);
std::wstring ToLowerFast(const std::wstring& s);

} // namespace blink::core

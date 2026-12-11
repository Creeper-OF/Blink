#pragma once

#include "Blink/FileOps/FileOps.h"

#include <cstdint>
#include <string>
#include <vector>
#include <windows.h>

namespace blink::ops {

struct RecycleBinItem {
    std::wstring display_name;    // Original filename (e.g. "report.docx")
    std::wstring original_path;   // Full original path (e.g. "D:\\Docs\\report.docx")
    std::wstring original_parent; // Original parent dir (e.g. "D:\\Docs")
    std::wstring meta_i_path;     // Path to $Ixxxxxx.ext metadata header
    std::wstring data_r_path;     // Path to $Rxxxxxx.ext payload file/directory
    uint64_t size_bytes = 0;
    uint64_t deleted_ft = 0;      // 64-bit Windows FILETIME when moved to Recycle Bin
    bool is_directory = false;
};

// Parses a Windows Vista/7 (V1) or Windows 8/10/11 (V2) $Ixxxxxx metadata buffer.
bool ParseRecycleBinMetaBytes(const uint8_t* data,
                              size_t len,
                              uint64_t& out_size,
                              uint64_t& out_deleted_ft,
                              std::wstring& out_original_path);

// Scans a specific $Recycle.Bin\<SID> directory for valid ($I, $R) pairs (sorted newest-deleted first).
std::vector<RecycleBinItem> ScanRecycleBinSidFolder(const std::wstring& sid_dir);

// Enumerates the current user's Recycle Bin items across all local fixed & removable drives.
std::vector<RecycleBinItem> EnumerateSystemRecycleBin();

// Restores selected Recycle Bin items back to their original directories (creating missing parent folders
// and safely disambiguating names if a file already exists at the original path).
OpResult RestoreRecycleBinItems(const std::vector<RecycleBinItem>& items);

// Permanently deletes selected Recycle Bin items ($R payload + $I metadata).
OpResult PurgeRecycleBinItems(const std::vector<RecycleBinItem>& items);

// Empties the entire system Recycle Bin across all drives via SHEmptyRecycleBinW.
OpResult EmptySystemRecycleBin(HWND owner = nullptr);

} // namespace blink::ops

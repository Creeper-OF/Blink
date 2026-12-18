#pragma once

#include "Blink/FileOps/FileOps.h"

#include <cstdint>
#include <string>
#include <vector>
#include <windows.h>

namespace blink::ops {

inline constexpr uint64_t kRecycleDragRetentionMs = 2ULL * 60ULL * 60ULL * 1000ULL; // 2 hours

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

enum class RecycleDragDisposition : uint8_t {
    Cancelled = 0,       // Drag aborted: keep $R + $I intact and revert staging immediately
    MovedUnoptimized,    // Target consumed/moved staged files: purge staged + $R + $I immediately
    MovedOptimizedAsync, // Target (Explorer) is moving staged_path asynchronously: purge $R + $I, leave staged_path
    Copied               // Target copied/is reading staged_path (Browser/IM/Ctrl+Drag): keep $R + $I intact
};

struct RecycleDragEntry {
    RecycleBinItem item;
    std::wstring slot_dir;
    std::wstring staged_path;
    bool hardlinked = false;
    bool moved_from_r = false;
    bool copied_from_r = false;
};

struct RecycleDragSession {
    std::vector<std::wstring> session_dirs;
    std::vector<RecycleDragEntry> entries;
    std::vector<std::wstring> staged_paths;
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

// Disambiguates a restore destination path when a file/folder already exists at desired_full_path.
// Uses `item_is_dir` so dotted folder names (e.g. "Blink-2.9.13") become "Blink-2.9.13 (还原)".
std::wstring DisambiguateRestoreTargetPath(const std::wstring& desired_full_path, bool item_is_dir = false);

// Moves a file or directory across same or different volumes (recursively copying+removing cross-volume directories).
bool MovePathWithCrossVolumeFallback(const std::wstring& src_path,
                                     const std::wstring& dst_path,
                                     bool is_directory);

// Recursively copies a local file or directory to `dst_path` (stripping `$Recycle.Bin` system attributes).
bool CopyPathRecursiveClean(const std::wstring& src_path,
                            const std::wstring& dst_path,
                            bool is_directory);

// Restores selected Recycle Bin items back to their original directories (creating missing parent folders
// and safely disambiguating names if a file already exists at the original path).
OpResult RestoreRecycleBinItems(const std::vector<RecycleBinItem>& items,
                                std::vector<std::wstring>* out_restored_paths = nullptr);

// Extracts selected Recycle Bin items into an explicit destination directory using their real `display_name`
// (auto-disambiguating collisions; deletes `$R` + `$I` when `consume_from_recycle_bin == true`, or copies cleanly when false).
OpResult ExtractRecycleBinItemsToDirectory(const std::vector<RecycleBinItem>& items,
                                           const std::wstring& dest_dir,
                                           bool consume_from_recycle_bin,
                                           std::vector<std::wstring>* out_created_paths = nullptr);

// Stages Recycle Bin items under real `display_name` paths (NTFS O(1) hardlinks for files, same-volume O(1)
// renames for directories, per-index slots for duplicate display names) for native OLE CF_HDROP drag-out.
bool PrepareRecycleBinDragSession(const std::vector<RecycleBinItem>& items,
                                  RecycleDragSession& out_session,
                                  const std::wstring& custom_staging_root = L"");

// Classifies an external OLE DoDragDrop completion state into a deterministic Recycle Bin disposition.
RecycleDragDisposition ClassifyRecycleDragDisposition(HRESULT hr_drag,
                                                      DWORD drop_effect,
                                                      bool has_performed_effect,
                                                      DWORD performed_effect,
                                                      bool has_logical_effect,
                                                      DWORD logical_effect,
                                                      const RecycleDragSession& session);

// Commits or reverts a staged Recycle Bin drag session according to `disposition`.
void FinalizeRecycleBinDragSession(RecycleDragSession& session,
                                   RecycleDragDisposition disposition);

// Sweeps expired `.blink_drag_*` staging directories across `$Recycle.Bin\<SID>` and `%TEMP%\BlinkRecycleOut`.
size_t PruneStaleRecycleDragDirs(uint64_t max_age_ms = kRecycleDragRetentionMs,
                                 const std::wstring& custom_staging_root = L"");

// Permanently deletes selected Recycle Bin items ($R payload + $I metadata).
OpResult PurgeRecycleBinItems(const std::vector<RecycleBinItem>& items);

// Empties the entire system Recycle Bin across all drives via SHEmptyRecycleBinW.
OpResult EmptySystemRecycleBin(HWND owner = nullptr);

} // namespace blink::ops

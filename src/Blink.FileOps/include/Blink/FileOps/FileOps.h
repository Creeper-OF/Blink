#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>
#include <windows.h>

namespace blink::ops {

struct OpResult {
    bool ok = false;
    uint32_t win32_error = 0;
    std::wstring message;
    std::wstring created_or_target_path;
};

struct ClipboardPayload {
    std::vector<std::wstring> paths;
    bool is_cut = false;
};

struct RecycledItemRecord {
    std::wstring original_path;
    std::wstring meta_i_path;
    std::wstring data_r_path;
    bool is_directory = false;
};

enum class UndoKind : uint8_t {
    Rename = 0,
    Move = 1,
    NewFolder = 2,
    NewFile = 3,
    RecycleDelete = 4,
    RecycleRestore = 5
};

struct UndoRecord {
    UndoKind kind = UndoKind::Rename;
    std::wstring before_path;
    std::wstring after_path;
    std::vector<uint8_t> saved_bytes;
    bool allow_large_snapshot = false; // Up to 32 MB for pasted clipboard screenshots / text files
    std::vector<RecycledItemRecord> recycled_items;
    std::vector<std::wstring> restored_paths;
    std::vector<std::pair<std::wstring, std::wstring>> batch_moves;
};

struct BatchRenamePreview {
    std::wstring old_name;
    std::wstring new_name;
    std::wstring full_old_path;
    bool conflict = false;
};

struct ArchiveItem {
    std::wstring name;
    bool is_dir = false;
    uint64_t size_bytes = 0;
};

enum class ConflictKind : uint8_t {
    FileOverwrite = 0,           // Source file -> existing destination file
    FolderMerge = 1,             // Source folder -> existing destination folder
    TypeMismatchFileOverDir = 2, // Source file -> existing destination folder
    TypeMismatchDirOverFile = 3  // Source folder -> existing destination file
};

enum class ConflictAction : uint8_t {
    OverwriteOrMerge = 0,        // Overwrite file, or merge folder (checking child files)
    MergeAndOverwriteFiles = 1,  // Merge folder and overwrite all conflicting child files
    MergeAndSkipFiles = 2,       // Merge folder and skip all conflicting child files
    Skip = 3,                    // Skip item (preserve source intact even on Move)
    KeepBoth = 4,                // Auto-disambiguate destination name ("name (2).ext" / "folder (2)")
    Cancel = 5                   // Abort remaining transfer
};

struct TransferConflictInfo {
    ConflictKind kind = ConflictKind::FileOverwrite;
    bool is_move = false;
    std::wstring item_name;
    std::wstring source_display_path;
    std::wstring dest_display_path;
    uint64_t source_size_bytes = 0;
    uint64_t dest_size_bytes = 0;
    uint64_t source_modified_ft = 0;
    uint64_t dest_modified_ft = 0;
    std::wstring suggested_keep_both_name;
};

struct ConflictResolution {
    ConflictAction action = ConflictAction::Cancel;
    bool apply_to_all = false;
};

using ConflictResolverFn = std::function<ConflictResolution(const TransferConflictInfo&)>;
using TransferByteProgressFn = std::function<bool(uint64_t done_bytes, uint64_t total_bytes)>;

struct TransferExecutionStats {
    bool ok = false;
    bool cancelled = false;
    size_t transferred_items = 0;
    size_t skipped_items = 0;
    std::wstring message;
    std::vector<std::pair<std::wstring, std::wstring>> completed_top_moves;
};

std::wstring ResolveUniqueChildItemName(const std::wstring& base_name,
                                        bool is_directory,
                                        const std::function<bool(const std::wstring&)>& exists_fn);

// Native non-paranoid file operations (supports OneDrive, junctions, UNC, \\wsl$, dotfiles).
OpResult CopyOrMovePaths(HWND owner, const std::vector<std::wstring>& sources,
                         const std::wstring& dest_dir, bool is_move);
TransferExecutionStats CopyOrMovePathsWithConflictResolver(
    const std::vector<std::wstring>& sources,
    const std::wstring& dest_dir,
    bool is_move,
    const ConflictResolverFn& on_conflict,
    const TransferByteProgressFn& on_progress = nullptr);
OpResult DeletePathsToRecycleBin(HWND owner,
                                 const std::vector<std::wstring>& paths,
                                 std::vector<RecycledItemRecord>* out_recycled = nullptr);
OpResult DeletePathsPermanently(HWND owner, const std::vector<std::wstring>& paths, bool confirmed);
OpResult RenamePath(const std::wstring& old_full_path, const std::wstring& new_name);
OpResult CreateNewFolder(const std::wstring& parent_dir, const std::wstring& base_name = L"新建文件夹");
OpResult CreateNewTextFile(const std::wstring& parent_dir, const std::wstring& base_name = L"新建文本文档.txt");

// Direct clipboard screenshot / text paste-to-file helpers (auto-disambiguated filenames).
std::wstring BuildTimestampedClipboardFileName(const std::wstring& prefix,
                                               const std::wstring& ext_with_dot,
                                               const SYSTEMTIME* fixed_local_time = nullptr);
std::wstring ResolveUniqueChildFileName(const std::wstring& base_file_name,
                                        const std::function<bool(const std::wstring&)>& exists_fn);
OpResult WriteBinaryFileToDirectory(const std::wstring& parent_dir,
                                    const std::wstring& base_file_name,
                                    const void* data,
                                    size_t len);
OpResult WriteUtf8TextFileToDirectory(const std::wstring& parent_dir,
                                      const std::wstring& base_file_name,
                                      const std::wstring& wide_text);

// Third-party-friendly Windows Clipboard (CF_HDROP + Preferred DropEffect).
bool SetClipboardFiles(HWND owner, const std::vector<std::wstring>& paths, bool is_cut);
ClipboardPayload ReadClipboardFiles(HWND owner);

// Safe Undo/Redo stack (supports Rename, Move, NewFolder, NewFile, RecycleDelete, RecycleRestore).
class UndoManager final {
public:
    void Push(UndoRecord rec);
    // Coalesces an immediate post-creation inline rename into the NewFolder/NewFile UndoRecord
    // so a single Ctrl+Z cleanly deletes the newly created & named item.
    bool CoalesceFreshCreatedRename(const std::wstring& initial_created_path,
                                    const std::wstring& renamed_path);
    bool CanUndo() const noexcept { return !undo_.empty(); }
    bool CanRedo() const noexcept { return !redo_.empty(); }
    OpResult Undo();
    OpResult Redo();

private:
    std::vector<UndoRecord> undo_;
    std::vector<UndoRecord> redo_;
};

struct BatchRenameInputItem {
    std::wstring old_name;
    std::wstring full_old_path;
    bool is_dir = false;
};

// Batch Renamer: prefix/suffix/find-replace/counter preview + safe atomic execution (Local & Remote).
std::vector<BatchRenamePreview> PreviewBatchRenameItems(
    const std::vector<BatchRenameInputItem>& items,
    const std::vector<std::wstring>& existing_sibling_names,
    const std::wstring& find_text,
    const std::wstring& replace_text,
    const std::wstring& prefix,
    const std::wstring& suffix,
    bool add_counter = false,
    bool remote_posix_rules = false,
    bool case_sensitive = false);
std::vector<BatchRenamePreview> PreviewBatchRename(
    const std::vector<std::wstring>& full_paths,
    const std::wstring& find_text,
    const std::wstring& replace_text,
    const std::wstring& prefix,
    const std::wstring& suffix,
    bool add_counter = false);
OpResult ExecuteBatchRename(const std::vector<BatchRenamePreview>& plan, UndoManager* undo = nullptr);

// Native Archive listing, extraction, and pure C++20 zero-dependency ZIP creation.
bool IsSupportedArchiveExt(const std::wstring& ext_lower);
std::vector<ArchiveItem> ListArchiveEntries(const std::wstring& archive_path);
OpResult ExtractArchiveToDir(const std::wstring& archive_path,
                             const std::wstring& dest_dir,
                             bool skip_existing = false);
std::wstring SuggestZipOutputPath(const std::vector<std::wstring>& source_paths);
OpResult CreateZipArchive(const std::vector<std::wstring>& source_paths, const std::wstring& dest_zip_path);

} // namespace blink::ops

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

// Native non-paranoid file operations (supports OneDrive, junctions, UNC, \\wsl$, dotfiles).
OpResult CopyOrMovePaths(HWND owner, const std::vector<std::wstring>& sources,
                         const std::wstring& dest_dir, bool is_move);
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

// Batch Renamer: prefix/suffix/find-replace/counter preview + safe atomic execution.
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
OpResult ExtractArchiveToDir(const std::wstring& archive_path, const std::wstring& dest_dir);
std::wstring SuggestZipOutputPath(const std::vector<std::wstring>& source_paths);
OpResult CreateZipArchive(const std::vector<std::wstring>& source_paths, const std::wstring& dest_zip_path);

} // namespace blink::ops

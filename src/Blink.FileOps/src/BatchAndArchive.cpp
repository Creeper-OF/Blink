#include "Blink/FileOps/FileOps.h"
#include "Blink/Core/FileBrowser.h"

#include <algorithm>
#include <cstdio>
#include <sstream>
#include <unordered_set>

namespace blink::ops {

namespace {

std::wstring RunHiddenCaptureUtf8(const std::wstring& cmd_line, DWORD* out_exit = nullptr) {
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return {};
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si{sizeof(si)};
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdOutput = wr;
    si.hStdError = wr;

    PROCESS_INFORMATION pi{};
    std::wstring mutable_cmd = cmd_line;
    const BOOL ok = CreateProcessW(
        nullptr, mutable_cmd.data(), nullptr, nullptr, TRUE,
        CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CloseHandle(wr);

    std::string raw;
    if (ok) {
        char buf[4096];
        DWORD read_bytes = 0;
        while (ReadFile(rd, buf, sizeof(buf), &read_bytes, nullptr) && read_bytes > 0) {
            raw.append(buf, read_bytes);
            if (raw.size() > 8 * 1024 * 1024) break;
        }
        WaitForSingleObject(pi.hProcess, 15000);
        if (out_exit) GetExitCodeProcess(pi.hProcess, out_exit);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    CloseHandle(rd);

    if (raw.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, raw.data(), static_cast<int>(raw.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring wide(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, raw.data(), static_cast<int>(raw.size()), wide.data(), n);
    return wide;
}

std::wstring FileNameOf(const std::wstring& full) {
    const size_t slash = full.find_last_of(L'\\');
    return (slash != std::wstring::npos) ? full.substr(slash + 1) : full;
}

} // namespace

std::vector<BatchRenamePreview> PreviewBatchRename(
    const std::vector<std::wstring>& full_paths,
    const std::wstring& find_text,
    const std::wstring& replace_text,
    const std::wstring& prefix,
    const std::wstring& suffix,
    bool add_counter) {
    std::vector<BatchRenamePreview> plan;
    plan.reserve(full_paths.size());
    std::unordered_set<std::wstring> seen_lower;

    int counter = 1;
    for (const auto& full : full_paths) {
        const std::wstring old_name = FileNameOf(full);
        const size_t dot = old_name.find_last_of(L'.');
        const bool has_ext = (dot != std::wstring::npos && dot > 0);
        std::wstring stem = has_ext ? old_name.substr(0, dot) : old_name;
        const std::wstring ext = has_ext ? old_name.substr(dot) : L"";

        if (!find_text.empty()) {
            size_t pos = 0;
            while ((pos = stem.find(find_text, pos)) != std::wstring::npos) {
                stem.replace(pos, find_text.size(), replace_text);
                pos += replace_text.size();
            }
        }

        std::wstring new_stem = prefix + stem + suffix;
        if (add_counter) {
            wchar_t num[16]{};
            std::swprintf(num, std::size(num), L"_%03d", counter++);
            new_stem += num;
        }

        const std::wstring new_name = new_stem + ext;
        const std::wstring low = core::ToLowerFast(new_name);
        const bool bad_chars = (new_name.find_first_of(L"\\/:*?\"<>|") != std::wstring::npos);
        const bool dup = !seen_lower.insert(low).second;

        plan.push_back({old_name, new_name, full, bad_chars || dup || new_name.empty()});
    }
    return plan;
}

OpResult ExecuteBatchRename(const std::vector<BatchRenamePreview>& plan, UndoManager* undo) {
    OpResult res;
    for (const auto& item : plan) {
        if (item.conflict) {
            res.message = L"批量重命名计划存在重名或非法字符冲突，已中止执行";
            return res;
        }
    }

    int renamed = 0;
    for (const auto& item : plan) {
        if (item.old_name == item.new_name) continue;
        auto r = RenamePath(item.full_old_path, item.new_name);
        if (!r.ok) {
            res.message = L"重命名 " + item.old_name + L" 失败：" + r.message;
            return res;
        }
        if (undo) {
            undo->Push({UndoKind::Rename, item.full_old_path, r.created_or_target_path});
        }
        ++renamed;
    }

    res.ok = true;
    res.message = L"已完成 " + std::to_wstring(renamed) + L" 项批量重命名";
    return res;
}

bool IsSupportedArchiveExt(const std::wstring& ext) {
    return ext == L"zip" || ext == L"7z" || ext == L"rar" ||
           ext == L"tar" || ext == L"gz" || ext == L"tgz" ||
           ext == L"xz" || ext == L"zst";
}

std::vector<ArchiveItem> ListArchiveEntries(const std::wstring& archive_path) {
    std::vector<ArchiveItem> out;
    if (archive_path.empty()) return out;

    // Windows 11 built-in tar.exe uses libarchive and natively reads ZIP, 7z, RAR, TAR, GZ, XZ, ZST.
    const std::wstring cmd = L"tar.exe -tf \"" + archive_path + L"\"";
    DWORD exit_code = 1;
    const std::wstring listing = RunHiddenCaptureUtf8(cmd, &exit_code);
    if (exit_code != 0 || listing.empty()) return out;

    std::wstringstream ss(listing);
    std::wstring line;
    while (std::getline(ss, line)) {
        if (!line.empty() && line.back() == L'\r') line.pop_back();
        if (line.empty()) continue;
        const bool is_dir = (line.back() == L'/' || line.back() == L'\\');
        out.push_back({line, is_dir, 0});
        if (out.size() >= 2000) break;
    }
    return out;
}

OpResult ExtractArchiveToDir(const std::wstring& archive_path, const std::wstring& dest_dir) {
    OpResult res;
    if (archive_path.empty() || dest_dir.empty()) return res;
    CreateDirectoryW(dest_dir.c_str(), nullptr);

    const std::wstring cmd = L"tar.exe -xf \"" + archive_path + L"\" -C \"" + dest_dir + L"\"";
    DWORD exit_code = 1;
    RunHiddenCaptureUtf8(cmd, &exit_code);
    res.ok = (exit_code == 0);
    if (res.ok) {
        res.created_or_target_path = dest_dir;
        res.message = L"解压完成";
    } else {
        res.message = L"解压失败（可能压缩包受密码保护或格式不支持）";
    }
    return res;
}

} // namespace blink::ops

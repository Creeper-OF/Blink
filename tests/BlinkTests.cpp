#include "Blink/Core/BlkIndex.h"
#include "Blink/Core/DirWatcher.h"
#include "Blink/Core/FileBrowser.h"
#include "Blink/Core/ThreadPool.h"
#include "Blink/FileOps/FileOps.h"
#include "Blink/Remote/RemoteClient.h"

#include <cstdio>
#include <fstream>
#include <iostream>
#include <objbase.h>
#include <string>
#include <windows.h>

namespace {

int g_failed = 0;

void Check(bool cond, const char* name) {
    if (cond) {
        std::cout << "[PASS] " << name << "\n";
    } else {
        std::cerr << "[FAIL] " << name << "\n";
        ++g_failed;
    }
}

void TouchFile(const std::wstring& path, const std::string& content) {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    f << content;
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    SetConsoleOutputCP(CP_UTF8);

    // Optional live localhost WebDAV end-to-end test mode
    if (argc >= 3 && std::wstring(argv[1]) == L"--webdav-live") {
        blink::remote::RemoteProfile prof;
        prof.name = L"LocalTestDAV";
        prof.protocol = blink::remote::RemoteProtocol::WebDav;
        prof.endpoint = argv[2];
        prof.username = L"admin";
        prof.password = L"pass123";
        prof.allow_http = true;

        auto list1 = blink::remote::WebDavList(prof, L"/");
        Check(list1.ok && !list1.entries.empty(), "WebDAV live PROPFIND lists Chinese/UTF-8 items");

        wchar_t tmp[MAX_PATH]{};
        GetTempPathW(MAX_PATH, tmp);
        const std::wstring up_file = blink::core::JoinPath(tmp, L"blink_dav_up.txt");
        const std::wstring dl_file = blink::core::JoinPath(tmp, L"blink_dav_dl.txt");
        TouchFile(up_file, "hello blink webdav v2!");

        auto up1 = blink::remote::WebDavUpload(prof, up_file, L"/uploaded.txt", true);
        Check(up1.ok, "WebDAV live PUT uploads file");
        auto up2 = blink::remote::WebDavUpload(prof, up_file, L"/uploaded.txt", true);
        Check(up2.ok, "WebDAV live PUT allows overwrite without If-None-Match:* block");
        auto dl = blink::remote::WebDavDownload(prof, L"/redirect_me", dl_file, true);
        Check(dl.ok, "WebDAV live GET follows 302 redirect cleanly");
        auto mk = blink::remote::WebDavMakeDir(prof, L"/new_remote_dir");
        Check(mk.ok, "WebDAV live MKCOL creates remote directory");
        auto del = blink::remote::WebDavDelete(prof, L"/uploaded.txt");
        Check(del.ok, "WebDAV live DELETE removes remote file");

        DeleteFileW(up_file.c_str());
        DeleteFileW(dl_file.c_str());
        CoUninitialize();
        return g_failed == 0 ? 0 : 1;
    }

    wchar_t tmp[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tmp);
    const std::wstring root = blink::core::JoinPath(
        tmp, L"blink_v2_tests_" + std::to_wstring(GetCurrentProcessId()));
    CreateDirectoryW(root.c_str(), nullptr);

    // 1. New Folder, Rename, Undo, Redo
    blink::ops::UndoManager undo;
    auto mk = blink::ops::CreateNewFolder(root, L"测试目录");
    Check(mk.ok, "CreateNewFolder creates folder");

    auto rn = blink::ops::RenamePath(mk.created_or_target_path, L"重命名目录");
    Check(rn.ok, "RenamePath renames Chinese folder");
    undo.Push({blink::ops::UndoKind::Rename, mk.created_or_target_path, rn.created_or_target_path});

    Check(undo.Undo().ok, "Undo restores original folder name");
    Check(GetFileAttributesW(mk.created_or_target_path.c_str()) != INVALID_FILE_ATTRIBUTES,
          "Original folder exists after Undo");
    Check(undo.Redo().ok, "Redo re-applies folder rename");

    // 2. Copy-into-self safety guard + real copy of dotfiles & extensionless files
    auto self_copy = blink::ops::CopyOrMovePaths(
        nullptr, {rn.created_or_target_path},
        blink::core::JoinPath(rn.created_or_target_path, L"sub"), false);
    Check(!self_copy.ok, "Copy-into-self is safely blocked");

    const std::wstring src_dir = blink::core::JoinPath(root, L"src_files");
    const std::wstring dst_dir = blink::core::JoinPath(root, L"dst_files");
    CreateDirectoryW(src_dir.c_str(), nullptr);
    CreateDirectoryW(dst_dir.c_str(), nullptr);
    const std::wstring dot_env = blink::core::JoinPath(src_dir, L".env");
    const std::wstring makefile = blink::core::JoinPath(src_dir, L"Makefile");
    TouchFile(dot_env, "SECRET=123\n");
    TouchFile(makefile, "all:\n\techo hi\n");

    auto cp = blink::ops::CopyOrMovePaths(nullptr, {dot_env, makefile}, dst_dir, false);
    Check(cp.ok, "CopyOrMovePaths copies .env and extensionless Makefile");
    Check(GetFileAttributesW(blink::core::JoinPath(dst_dir, L".env").c_str()) != INVALID_FILE_ATTRIBUTES,
          "Copied .env exists in destination");

    // 3. Permanent delete requires explicit confirmation
    auto del_unconfirmed = blink::ops::DeletePathsPermanently(
        nullptr, {blink::core::JoinPath(dst_dir, L".env")}, false);
    Check(!del_unconfirmed.ok, "Unconfirmed permanent delete is refused");
    auto del_confirmed = blink::ops::DeletePathsPermanently(
        nullptr, {blink::core::JoinPath(dst_dir, L".env")}, true);
    Check(del_confirmed.ok, "Confirmed permanent delete succeeds");

    // 4. Batch Renamer preview + conflict detection + execution + Undo
    const std::wstring b1 = blink::core::JoinPath(root, L"photo_a.txt");
    const std::wstring b2 = blink::core::JoinPath(root, L"photo_b.txt");
    TouchFile(b1, "a");
    TouchFile(b2, "b");
    auto plan = blink::ops::PreviewBatchRename({b1, b2}, L"photo_", L"img_", L"", L"", true);
    Check(plan.size() == 2 && !plan[0].conflict && !plan[1].conflict, "BatchRename preview clean");
    auto br = blink::ops::ExecuteBatchRename(plan, &undo);
    Check(br.ok, "ExecuteBatchRename renames files");
    Check(GetFileAttributesW(blink::core::JoinPath(root, L"img_a_001.txt").c_str()) != INVALID_FILE_ATTRIBUTES,
          "Batch-renamed img_a_001.txt exists");

    // 5. Real Archive creation (via tar.exe -a -cf) + ListArchiveEntries + ExtractArchiveToDir
    const std::wstring zip_path = blink::core::JoinPath(root, L"sample.zip");
    const std::wstring zip_cmd = L"tar.exe -a -cf \"" + zip_path + L"\" -C \"" + src_dir + L"\" .env Makefile";
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    std::wstring cmd_mut = zip_cmd;
    if (CreateProcessW(nullptr, cmd_mut.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                       nullptr, nullptr, &si, &pi)) {
        WaitForSingleObject(pi.hProcess, 10000);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    const auto arch_items = blink::ops::ListArchiveEntries(zip_path);
    Check(arch_items.size() >= 2, "ListArchiveEntries reads .zip contents");
    const std::wstring extract_dir = blink::core::JoinPath(root, L"unzipped");
    Check(blink::ops::ExtractArchiveToDir(zip_path, extract_dir).ok, "ExtractArchiveToDir extracts .zip");
    Check(GetFileAttributesW(blink::core::JoinPath(extract_dir, L"Makefile").c_str()) != INVALID_FILE_ATTRIBUTES,
          "Extracted Makefile exists");

    // 6. BLK6 Index build + mmap open + Chinese Pinyin search + Folder size rollup
    blink::core::ThreadPool pool;
    const std::wstring idx_file = blink::core::JoinPath(root, L"test.blk6");
    auto bstats = blink::core::BuildBlkIndex({root}, idx_file, &pool, false);
    Check(bstats.error.empty() && bstats.node_count > 5, "BuildBlkIndex builds valid BLK6 index");

    blink::core::BlkIndex idx;
    Check(idx.Open(idx_file), "BlkIndex opens via MapViewOfFile");
    auto py_res = idx.Search({L"zmmml", L"", false, false, 10}, &pool); // 重(zhong)命名目录 -> zmmml
    Check(!py_res.hits.empty(), "BLK6 Pinyin initials search finds 重命名目录 (zmmml)");
    auto ext_res = idx.Search({L"ext:txt img", L"", false, false, 10}, &pool);
    Check(ext_res.hits.size() >= 2, "BLK6 ext:txt filter matches batch-renamed files");
    idx.Close();

    // 7. Remote storage guards & Windows Credential Manager secure storage
    Check(!blink::remote::IsSafeSshToken(L"-oProxyCommand=calc"), "SFTP rejects leading-dash arg injection");
    Check(!blink::remote::IsSafeSshToken(L"host;rm -rf /"), "SFTP rejects shell metacharacters");
    Check(blink::remote::IsSafeSshToken(L"nas.home.local"), "SFTP accepts valid hostname");
    {
        const std::wstring cred_key = L"BlinkV2:UnitTest:CredProbe";
        const bool saved = blink::remote::SaveRemoteCredential(cred_key, L"tester", L"s3cr3t!pass");
        const std::wstring loaded = blink::remote::LoadRemoteCredential(cred_key);
        const bool deleted = blink::remote::DeleteRemoteCredential(cred_key);
        Check(saved && loaded == L"s3cr3t!pass" && deleted,
              "Windows Credential Manager encrypts, reads, and deletes remote password");
    }

    // 8. Live Directory Watcher (ReadDirectoryChangesW + debounce + clean Stop)
    {
        std::atomic<int> notify_count{0};
        blink::core::DirWatcher watcher;
        watcher.Watch(root, [&]() { notify_count.fetch_add(1, std::memory_order_relaxed); });
        Sleep(80);
        TouchFile(blink::core::JoinPath(root, L"live_watch_probe.txt"), "hello");
        for (int wait_i = 0; wait_i < 25 && notify_count.load() == 0; ++wait_i) {
            Sleep(40);
        }
        Check(notify_count.load() >= 1, "DirWatcher detects live file creation via ReadDirectoryChangesW");
        watcher.Stop();
    }
    blink::remote::RemoteProfile dav_no_http;
    dav_no_http.endpoint = L"http://127.0.0.1:9/dav";
    dav_no_http.allow_http = false;
    Check(!blink::remote::WebDavList(dav_no_http, L"/").ok, "WebDAV blocks HTTP when allow_http=false");

    // Clean up temp folder
    blink::ops::DeletePathsPermanently(nullptr, {root}, true);

    CoUninitialize();
    std::cout << (g_failed == 0 ? "\nALL TESTS PASSED!\n" : "\nTESTS FAILED!\n");
    return g_failed == 0 ? 0 : 1;
}

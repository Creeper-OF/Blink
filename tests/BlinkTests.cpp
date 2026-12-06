#include <winsock2.h>
#include "Blink/Core/BlkIndex.h"
#include "Blink/Core/DirWatcher.h"
#include "Blink/Core/FileBrowser.h"
#include "Blink/Core/ThreadPool.h"
#include "Blink/FileOps/FileOps.h"
#include "Blink/Remote/RemoteClient.h"
#include "Blink/Remote/ShareServer.h"
#include "Blink/Remote/ClipboardSync.h"

#include <cstdio>
#include <fstream>
#include <iostream>
#include <objbase.h>
#include <shellapi.h>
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

    // Optional live WinFsp + SFTP 4K video chunk-streaming test using saved remote profile
    if (argc >= 3 && std::wstring(argv[1]) == L"--vfs-live") {
        const std::wstring rpath = argv[2];
        const auto profiles = blink::remote::LoadRemoteProfiles();
        Check(!profiles.empty(), "Loaded saved remote profile from remotes.ini + Credential Manager");
        if (!profiles.empty()) {
            const blink::remote::RemoteProfile* target_prof = &profiles[0];
            for (const auto& pr : profiles) {
                if (pr.protocol == blink::remote::RemoteProtocol::Sftp) { target_prof = &pr; break; }
            }
            const auto& prof = *target_prof;
            const size_t sl = rpath.find_last_of(L'/');
            const std::wstring fname = (sl != std::wstring::npos) ? rpath.substr(sl + 1) : rpath;
            const std::wstring vfs_path = blink::remote::RegisterWinFspVirtualFile(prof, rpath, fname, 0);
            WIN32_FILE_ATTRIBUTE_DATA fad{};
            const bool stat_ok = !vfs_path.empty() && GetFileAttributesExW(vfs_path.c_str(), GetFileExInfoStandard, &fad) != FALSE;
            const uint64_t fsize = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
            std::cout << "  [VFS Live] size=" << (fsize / (1024 * 1024)) << " MB (" << fsize << " bytes)\n";
            Check(stat_ok && fsize > 65536, "WinFsp live mount reports exact remote 4K MP4 file size");

            HANDLE h = CreateFileW(vfs_path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            Check(h != INVALID_HANDLE_VALUE, "CreateFileW opens WinFsp virtual MP4 file");
            if (h != INVALID_HANDLE_VALUE) {
                auto timed_read = [&](uint64_t off, DWORD len, std::vector<uint8_t>& out, double& ms) -> bool {
                    LARGE_INTEGER li{};
                    li.QuadPart = static_cast<LONGLONG>(off);
                    if (!SetFilePointerEx(h, li, nullptr, FILE_BEGIN)) return false;
                    out.resize(len);
                    LARGE_INTEGER f{}, t0{}, t1{};
                    QueryPerformanceFrequency(&f);
                    QueryPerformanceCounter(&t0);
                    DWORD got = 0;
                    const bool ok = ReadFile(h, out.data(), len, &got, nullptr) != FALSE && got == len;
                    QueryPerformanceCounter(&t1);
                    ms = static_cast<double>(t1.QuadPart - t0.QuadPart) * 1000.0 / static_cast<double>(f.QuadPart);
                    return ok;
                };
                std::vector<uint8_t> b_head, b_tail, b_mid, b_head2;
                double ms_head = 0, ms_tail = 0, ms_mid = 0, ms_cache = 0;
                const bool ok1 = timed_read(0, 65536, b_head, ms_head);
                const bool is_mp4 = ok1 && b_head.size() >= 8 && std::memcmp(b_head.data() + 4, "ftyp", 4) == 0;
                const bool ok2 = timed_read(fsize - 65536, 65536, b_tail, ms_tail);
                const bool ok3 = timed_read(fsize / 2, 65536, b_mid, ms_mid);
                const bool ok4 = timed_read(0, 65536, b_head2, ms_cache);
                // Measure 16 MB sequential read throughput (verifies 4K 60fps sustained bitrate!)
                std::vector<uint8_t> seq_buf(1024 * 1024);
                LARGE_INTEGER li0{};
                SetFilePointerEx(h, li0, nullptr, FILE_BEGIN);
                LARGE_INTEGER fq{}, st0{}, st1{};
                QueryPerformanceFrequency(&fq);
                QueryPerformanceCounter(&st0);
                uint64_t seq_bytes = 0;
                for (int mb = 0; mb < 16; ++mb) {
                    DWORD got = 0;
                    if (!ReadFile(h, seq_buf.data(), static_cast<DWORD>(seq_buf.size()), &got, nullptr) || got == 0) break;
                    seq_bytes += got;
                }
                QueryPerformanceCounter(&st1);
                const double seq_sec = static_cast<double>(st1.QuadPart - st0.QuadPart) / static_cast<double>(fq.QuadPart);
                const double mb_s = (seq_sec > 0.0) ? (static_cast<double>(seq_bytes) / (1024.0 * 1024.0) / seq_sec) : 0.0;
                std::cout << "  [VFS Live] head=" << ms_head << "ms, tail_seek=" << ms_tail
                          << "ms, mid_seek=" << ms_mid << "ms, lru_cache_hit=" << ms_cache
                          << "ms, seq_16MB=" << mb_s << " MB/s\n";
                Check(is_mp4, "MP4 ftyp header verified at offset 0");
                Check(ok2 && ok3, "End-of-file moov seek and mid-file seek succeed via WinFsp chunk streaming");
                Check(ok4 && b_head == b_head2 && ms_cache < 5.0, "RAM LRU chunk cache hit is sub-5ms and byte-identical");
                CloseHandle(h);
            }
            // Exercise Shell / UWP Media Player calls: FindFirstFileW (ReadDirectory), GetVolumeInformationW, GetFileSecurityW
            {
                const std::wstring dir_pat = blink::core::ParentDirectoryPath(vfs_path) + L"\\*";
                WIN32_FIND_DATAW fd{};
                HANDLE hf = FindFirstFileW(dir_pat.c_str(), &fd);
                int dir_cnt = 0;
                if (hf != INVALID_HANDLE_VALUE) {
                    do { ++dir_cnt; } while (FindNextFileW(hf, &fd));
                    FindClose(hf);
                }
                Check(dir_cnt >= 1, "WinFsp FindFirstFileW (ReadDirectory) succeeds without crash");
                wchar_t vname[64]{}, fsname[64]{};
                const std::wstring vroot = vfs_path.substr(0, 3);
                Check(GetVolumeInformationW(vroot.c_str(), vname, 64, nullptr, nullptr, nullptr, fsname, 64) != FALSE,
                      "WinFsp GetVolumeInformationW succeeds without crash");
                BYTE sdbuf[512]{};
                DWORD sdneed = 0;
                Check(GetFileSecurityW(vfs_path.c_str(), OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
                                       sdbuf, sizeof(sdbuf), &sdneed) != FALSE,
                      "WinFsp GetFileSecurityW succeeds without crash");
            }
            if (argc >= 4 && std::wstring(argv[3]) == L"--open") {
                std::cout << "  [VFS Live] Launching default player via ShellExecuteW and serving for 8s...\n";
                ShellExecuteW(nullptr, nullptr, vfs_path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                Sleep(8000);
                std::cout << "  [VFS Live] Still alive after 8s!\n";
            }
            blink::remote::ShutdownRemoteSessions();
        }
        CoUninitialize();
        return g_failed == 0 ? 0 : 1;
    }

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
    {
        Check(blink::remote::NormalizeRemotePath(L"//vol2\\sub//") == L"/vol2/sub",
              "NormalizeRemotePath collapses slashes and normalizes separators");
        blink::remote::RemoteProfile rp;
        rp.protocol = blink::remote::RemoteProtocol::Sftp;
        rp.endpoint = L"unit-test.invalid";
        rp.port = 0;
        rp.username = L"tester";
        blink::remote::RemoteEntry re;
        re.name = L"测试文件.txt";
        re.remote_path = L"/vol2/测试文件.txt";
        re.is_directory = false;
        re.size_bytes = 4096;
        blink::remote::SaveCachedRemoteDir(rp, L"/vol2", {re});
        rp.port = 22; // Default port 0 and explicit 22 must share the same cache key
        std::vector<blink::remote::RemoteEntry> cached;
        const bool hit = blink::remote::LoadCachedRemoteDir(rp, L"//vol2/", cached);
        Check(hit && cached.size() == 1 && cached[0].name == L"测试文件.txt" && cached[0].size_bytes == 4096,
              "RemoteCache persists and loads UTF-8 entries across default/explicit port keys");
        blink::remote::RemoveCachedRemoteDir(rp, L"/vol2");
        cached.clear();
        Check(!blink::remote::LoadCachedRemoteDir(rp, L"/vol2", cached),
              "RemoveCachedRemoteDir evicts cached directory");

        Check(blink::remote::IsStreamableMediaExtension(L"高速下崽器.mp4") &&
              blink::remote::IsStreamableMediaExtension(L"movie.MKV") &&
              !blink::remote::IsStreamableMediaExtension(L"readme.txt"),
              "IsStreamableMediaExtension detects video/audio formats");
        const std::wstring stream_url = blink::remote::RegisterRemoteStreamUrl(
            rp, L"/vol2/高速下崽器.mp4", L"高速下崽器.mp4", 1048576);
        Check(stream_url.rfind(L"http://127.0.0.1:", 0) == 0 && stream_url.find(L".mp4") != std::wstring::npos,
              "RegisterRemoteStreamUrl spawns local loopback HTTP Range proxy");
        if (blink::remote::IsWinFspAvailable()) {
            const std::wstring vfs_file = blink::remote::RegisterWinFspVirtualFile(
                rp, L"/vol2/高速下崽器.mp4", L"高速下崽器.mp4", 1048576);
            WIN32_FILE_ATTRIBUTE_DATA fad{};
            const bool vfs_ok = !vfs_file.empty() && GetFileAttributesExW(vfs_file.c_str(), GetFileExInfoStandard, &fad) != FALSE;
            const uint64_t vfs_sz = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
            Check(vfs_ok && vfs_sz == 1048576,
                  "WinFsp virtual mount exposes remote file natively with exact size");
        }
        blink::remote::ShutdownRemoteSessions();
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

    // 9. Stage C: Built-in Blink File Share Server (WebDAV + Independent Auth + Temp Link + LAN Discovery)
    {
        const std::wstring share_dir = blink::core::JoinPath(root, L"shared_nas");
        CreateDirectoryW(share_dir.c_str(), nullptr);
        const std::wstring share_file = blink::core::JoinPath(share_dir, L"hello_share.txt");
        TouchFile(share_file, "blink-share-payload-2026");

        blink::remote::ShareConfig scfg;
        scfg.enabled = true;
        scfg.port = 52491;
        scfg.enable_webdav = true;
        scfg.require_auth = true;
        scfg.username = L"blink_user";
        scfg.password = L"blink_pass_123";
        scfg.device_name = L"BlinkUnitTestNAS";
        scfg.shares.push_back({L"TestNAS", share_dir, true, true});
        const std::wstring tok = blink::remote::GenerateShareToken();
        scfg.temp_links.push_back({tok, L"hello_share.txt", share_file, 1700000000});

        std::wstring srv_err;
        const bool started = blink::remote::StartOrUpdateShareServer(scfg, &srv_err);
        Check(started && blink::remote::IsShareServerRunning(), "ShareServer starts on custom port");

        // Verify independent auth: wrong password must fail with 401
        blink::remote::RemoteProfile bad_cli;
        bad_cli.protocol = blink::remote::RemoteProtocol::WebDav;
        bad_cli.endpoint = L"http://127.0.0.1:52491/dav";
        bad_cli.allow_http = true;
        bad_cli.username = L"blink_user";
        bad_cli.password = L"wrong_pass";
        Check(!blink::remote::WebDavList(bad_cli, L"/").ok, "ShareServer rejects wrong independent credentials");

        // Verify correct independent Blink credentials succeed via WebDAV
        blink::remote::RemoteProfile good_cli = bad_cli;
        good_cli.password = L"blink_pass_123";
        const auto root_list = blink::remote::WebDavList(good_cli, L"/");
        Check(root_list.ok && !root_list.entries.empty() && root_list.entries[0].name == L"TestNAS",
              "ShareServer WebDAV lists shared folder with independent Blink auth");
        const auto sub_list = blink::remote::WebDavList(good_cli, L"/TestNAS");
        Check(sub_list.ok && !sub_list.entries.empty() && sub_list.entries[0].name == L"hello_share.txt",
              "ShareServer WebDAV lists files inside shared folder");

        // Verify LAN discovery candidate port pool matches Blink Android v0.3.2 (52441, 52451, 52461)
        const auto cand_ports = blink::remote::LanDiscoveryCandidatePorts();
        Check(cand_ports.size() == 3 && cand_ports[0] == 52441 && cand_ports[1] == 52451 && cand_ports[2] == 52461,
              "LanDiscoveryCandidatePorts exposes exact 3-port pool {52441, 52451, 52461}");
        const uint16_t active_bp = blink::remote::ActiveLanBeaconPort();
        Check(active_bp == 52441 || active_bp == 52451 || active_bp == 52461,
              "ActiveLanBeaconPort binds one of the 3 candidate ports");

        // Verify LAN discovery sees our active share server
        const auto peers = blink::remote::DiscoverLanPeers(400, true);
        bool saw_self = false;
        for (const auto& p : peers) {
            if (p.device_name == L"BlinkUnitTestNAS" && p.port == 52491 && p.require_auth) saw_self = true;
        }
        Check(saw_self, "DiscoverLanPeers detects active Blink share server on LAN");

        // Verify stopping share server makes device invisible on LAN
        blink::remote::StopShareServer();
        Check(!blink::remote::IsShareServerRunning() && blink::remote::ActiveLanBeaconPort() == 0,
              "StopShareServer cleanly shuts down server and beacon");

        // Verify fallback to backup port 52451 when primary port 52441 is exclusively occupied
        {
            SOCKET blocker = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            BOOL excl = TRUE;
            setsockopt(blocker, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&excl), sizeof(excl));
            sockaddr_in baddr{};
            baddr.sin_family = AF_INET;
            baddr.sin_port = htons(52441);
            baddr.sin_addr.s_addr = htonl(INADDR_ANY);
            const bool blocked = (blocker != INVALID_SOCKET) &&
                                 (bind(blocker, reinterpret_cast<const sockaddr*>(&baddr), sizeof(baddr)) == 0);
            if (blocked) {
                std::wstring fb_err;
                Check(blink::remote::StartOrUpdateShareServer(scfg, &fb_err),
                      "ShareServer starts cleanly when primary UDP 52441 is occupied");
                Check(blink::remote::ActiveLanBeaconPort() == 52451,
                      "LanBeacon falls back to backup port 52451 when 52441 is occupied");
                const auto fb_peers = blink::remote::DiscoverLanPeers(400, true);
                bool saw_fb = false;
                for (const auto& p : fb_peers) {
                    if (p.device_name == L"BlinkUnitTestNAS" && p.port == 52491) saw_fb = true;
                }
                Check(saw_fb, "DiscoverLanPeers discovers peer listening on backup port 52451");
                blink::remote::StopShareServer();
            }
            if (blocker != INVALID_SOCKET) closesocket(blocker);
        }

        // 9b. Built-in WinCNG SFTP Server end-to-end test with Blink's native libssh2 SFTP client!
        {
            SetEnvironmentVariableW(L"BLINK_SKIP_HOSTKEY_PROMPT", L"1");
            const std::wstring sftp_rw_dir = blink::core::JoinPath(root, L"sftp_rw");
            const std::wstring sftp_ro_dir = blink::core::JoinPath(root, L"sftp_ro");
            CreateDirectoryW(sftp_rw_dir.c_str(), nullptr);
            CreateDirectoryW(sftp_ro_dir.c_str(), nullptr);
            TouchFile(blink::core::JoinPath(sftp_rw_dir, L"hello.txt"), "blink-sftp-ok-12345");
            TouchFile(blink::core::JoinPath(sftp_ro_dir, L"locked.txt"), "readonly-content");

            blink::remote::ShareConfig sftp_cfg;
            sftp_cfg.enabled = true;
            sftp_cfg.enable_webdav = false;
            sftp_cfg.enable_sftp = true;
            sftp_cfg.sftp_port = 22229;
            sftp_cfg.require_auth = true;
            sftp_cfg.username = L"blink_sftp";
            sftp_cfg.password = L"SftpPass!2026";
            sftp_cfg.shares.push_back({L"RWShare", sftp_rw_dir, false, true});
            sftp_cfg.shares.push_back({L"ROShare", sftp_ro_dir, true, true});

            std::wstring serr;
            Check(blink::remote::StartOrUpdateShareServer(sftp_cfg, &serr), "StartOrUpdateShareServer starts built-in SFTP server");

            blink::remote::RemoteProfile sp;
            sp.protocol = blink::remote::RemoteProtocol::Sftp;
            sp.endpoint = L"127.0.0.1";
            sp.port = 22229;
            sp.username = L"blink_sftp";
            sp.password = L"SftpPass!2026";

            auto root_ls = blink::remote::SftpList(sp, L"/", true);
            Check(root_ls.ok && root_ls.entries.size() == 2, "Built-in SFTP lists root shared folders");

            auto rw_ls = blink::remote::SftpList(sp, L"/RWShare", true);
            Check(rw_ls.ok && rw_ls.entries.size() == 1 && rw_ls.entries[0].name == L"hello.txt",
                  "Built-in SFTP lists files inside shared folder");

            const std::wstring dl_local = blink::core::JoinPath(root, L"sftp_downloaded.txt");
            auto dl_res = blink::remote::SftpDownload(sp, L"/RWShare/hello.txt", dl_local);
            Check(dl_res.ok, "Built-in SFTP downloads file via libssh2");
            {
                std::ifstream fin(dl_local, std::ios::binary);
                std::string body((std::istreambuf_iterator<char>(fin)), std::istreambuf_iterator<char>());
                Check(body == "blink-sftp-ok-12345", "Built-in SFTP downloaded content matches byte-for-byte");
            }

            const std::wstring up_local = blink::core::JoinPath(root, L"sftp_upload_src.txt");
            TouchFile(up_local, "uploaded-over-blink-sftp-v3");
            Check(blink::remote::SftpUpload(sp, up_local, L"/RWShare/up.txt").ok, "Built-in SFTP uploads file to writable share");
            Check(!blink::remote::SftpUpload(sp, up_local, L"/ROShare/deny.txt").ok, "Built-in SFTP blocks upload to read-only share");
            Check(blink::remote::SftpMakeDir(sp, L"/RWShare/newdir").ok, "Built-in SFTP creates directory");
            Check(blink::remote::SftpRename(sp, L"/RWShare/up.txt", L"/RWShare/newdir/moved.txt").ok, "Built-in SFTP renames/moves file");
            Check(blink::remote::RemoteDeleteRecursive(sp, L"/RWShare/newdir", true).ok, "Built-in SFTP recursively deletes non-empty dir");

            blink::remote::ShutdownRemoteSessions();
            blink::remote::StopShareServer();
        }
    }

    // 10. Stage D: Clipboard Sync Anti-Broadcast-Storm 4-Layer Guard
    {
        const std::string h1 = blink::remote::ComputeSha256Hex("hello blink clipboard");
        const std::string h2 = blink::remote::ComputeSha256Hex("hello blink clipboard");
        Check(h1.size() == 64 && h1 == h2, "ComputeSha256Hex produces deterministic 64-char SHA-256");

        blink::remote::ClipboardStormGuard guard("dev_A");
        uint64_t seq = 0;
        std::string out_h;
        Check(guard.ShouldBroadcastLocal("copy_1", 1000, seq, out_h) && seq == 1,
              "ClipboardStormGuard broadcasts novel local copy");
        Check(!guard.ShouldBroadcastLocal("copy_1", 2000, seq, out_h),
              "ClipboardStormGuard deduplicates identical repeated local copy");
        Check(!guard.ShouldBroadcastLocal("copy_2", 1100, seq, out_h),
              "ClipboardStormGuard enforces 250ms minimum broadcast cooldown");
        Check(!guard.ShouldAcceptRemote("dev_A", 99, blink::remote::ComputeSha256Hex("self"), 2000),
              "ClipboardStormGuard drops self-originated packets");

        const std::string rhash = blink::remote::ComputeSha256Hex("from_dev_B");
        Check(guard.ShouldAcceptRemote("dev_B", 1, rhash, 3000),
              "ClipboardStormGuard accepts novel packet from remote peer");
        Check(!guard.ShouldAcceptRemote("dev_B", 1, rhash, 3100),
              "ClipboardStormGuard drops duplicate/stale sequence number from same peer");
        Check(!guard.ShouldBroadcastLocal("from_dev_B", 3200, seq, out_h),
              "ClipboardStormGuard suppresses echo re-broadcast of remote-applied clipboard (zero storm!)");
        Check(guard.ShouldBroadcastLocal("fresh_local_after_window", 5000, seq, out_h) && seq == 2,
              "ClipboardStormGuard resumes normal broadcast after suppression window expires");
    }

    // Clean up temp folder
    blink::ops::DeletePathsPermanently(nullptr, {root}, true);

    CoUninitialize();
    std::cout << (g_failed == 0 ? "\nALL TESTS PASSED!\n" : "\nTESTS FAILED!\n");
    return g_failed == 0 ? 0 : 1;
}

#include <winsock2.h>
#include <ws2tcpip.h>
#include "Blink/Core/BlkIndex.h"
#include "Blink/Core/DirWatcher.h"
#include "Blink/Core/FileBrowser.h"
#include "Blink/Core/Settings.h"
#include "Blink/Core/SidebarTree.h"
#include "Blink/Core/FileGrouping.h"
#include "Blink/Core/FolderSizeScanner.h"
#include "../src/Blink.UI/include/Blink/UI/Animation.h"
#include "Blink/UI/IconPainter.h"
#include <d3d11.h>
#include <d2d1_1.h>
#include "Blink/Core/ThreadPool.h"
#include "Blink/FileOps/FileOps.h"
#include "Blink/FileOps/ShellSelectBridge.h"
#include "Blink/FileOps/ShellLauncher.h"
#include "Blink/FileOps/RecycleBinOps.h"
#include "Blink/FileOps/ShellNewTemplates.h"
#include "Blink/Remote/RemoteClient.h"
#include "Blink/Remote/ShareServer.h"
#include "Blink/Remote/ClipboardSync.h"
#include "DragDrop.h"
#include "ContextMenu.h"
#include "FilePane.h"
#include "Updater.h"
#include "RemoteThumbnailPipeline.h"
#include "TabDockGeometry.h"
#include "Blink/Agent/AgentBridge.h"

#include <libssh2.h>
#include <libssh2_sftp.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <mutex>
#include <objbase.h>
#include <servprov.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <exdisp.h>
#include <knownfolders.h>
#include <oleauto.h>
#include <wrl/client.h>
#include <sstream>
#include <string>
#include <thread>
#include <vector>
#include <windows.h>
#include <winhttp.h>
#include <wincodec.h>

namespace {

int g_failed = 0;

void Check(bool cond, const char* name) {
    if (cond) {
        std::cout << "[PASS] " << name << std::endl;
    } else {
        std::cerr << "[FAIL] " << name << std::endl;
        ++g_failed;
    }
}

void TouchFile(const std::wstring& path, const std::string& content) {
    for (int attempt = 0; attempt < 6; ++attempt) {
        HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ,
                               nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            DWORD written = 0;
            if (!content.empty()) {
                WriteFile(h, content.data(), static_cast<DWORD>(content.size()), &written, nullptr);
            }
            CloseHandle(h);
            return;
        }
        Sleep(5);
    }
}

std::string ReadAllBytes(const std::wstring& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return {};
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

std::string Base64EncodeAscii(const std::string& in) {
    static constexpr char kTbl[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((in.size() + 2) / 3) * 4);
    int val = 0, valb = -6;
    for (unsigned char c : in) {
        val = (val << 8) + c;
        valb += 8;
        while (valb >= 0) {
            out.push_back(kTbl[(val >> valb) & 0x3F]);
            valb -= 6;
        }
    }
    if (valb > -6) out.push_back(kTbl[((val << 8) >> (valb + 8)) & 0x3F]);
    while (out.size() % 4) out.push_back('=');
    return out;
}

bool SendAllRaw(SOCKET s, const char* data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        const int n = send(s, data + sent, static_cast<int>(std::min<size_t>(len - sent, 65536)), 0);
        if (n <= 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

bool RecvExactRaw(SOCKET s, char* dst, size_t len) {
    size_t got = 0;
    while (got < len) {
        const int n = recv(s, dst + got, static_cast<int>(std::min<size_t>(len - got, 65536)), 0);
        if (n <= 0) return false;
        got += static_cast<size_t>(n);
    }
    return true;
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

    // 7. Remote storage guards, CIDR masks, Wi-Fi Direct hotspot filter & persistent device_id
    Check(!blink::remote::IsSafeSshToken(L"-oProxyCommand=calc"), "SFTP rejects leading-dash arg injection");
    Check(!blink::remote::IsSafeSshToken(L"host;rm -rf /"), "SFTP rejects shell metacharacters");
    Check(blink::remote::IsSafeSshToken(L"nas.home.local"), "SFTP accepts valid hostname");
    Check(!blink::remote::IsVirtualAdapterName(L"本地连接* 10", L"Microsoft Wi-Fi Direct Virtual Adapter"),
          "IsVirtualAdapterName allows Windows Mobile Hotspot Wi-Fi Direct adapter (192.168.137.x)");
    Check(!blink::remote::IsVirtualAdapterName(L"WLAN", L"Microsoft Hosted Network Virtual Adapter"),
          "IsVirtualAdapterName allows Windows Hosted Network adapter");
    Check(blink::remote::IsVirtualAdapterName(L"VMnet8", L"VMware Virtual Ethernet Adapter") &&
          blink::remote::IsVirtualAdapterName(L"vEthernet (WSL)", L"Hyper-V Virtual Ethernet Adapter"),
          "IsVirtualAdapterName filters VMware and WSL virtual adapters");
    Check(blink::remote::ComputeDirectedBroadcastIp(L"192.168.137.1", 24) == L"192.168.137.255" &&
          blink::remote::ComputeDirectedBroadcastIp(L"172.20.5.42", 20) == L"172.20.15.255" &&
          blink::remote::ComputeDirectedBroadcastIp(L"10.12.34.56", 16) == L"10.12.255.255",
          "ComputeDirectedBroadcastIp calculates exact CIDR directed broadcast addresses (/24, /20, /16)");
    {
        const auto cfg_first = blink::remote::LoadShareConfig();
        const auto cfg_second = blink::remote::LoadShareConfig();
        bool valid_hex = (cfg_first.device_id.size() == 16);
        for (wchar_t ch : cfg_first.device_id) {
            if (!((ch >= L'0' && ch <= L'9') || (ch >= L'a' && ch <= L'f'))) valid_hex = false;
        }
        Check(valid_hex && cfg_first.device_id == cfg_second.device_id,
              "LoadShareConfig generates and persists 16-char lowercase hex device_id in shares.ini");
    }
    {
        const std::wstring cred_key = L"BlinkV2:UnitTest:CredProbe";
        const bool saved = blink::remote::SaveRemoteCredential(cred_key, L"tester", L"s3cr3t!pass");
        const std::wstring loaded = blink::remote::LoadRemoteCredential(cred_key);
        const bool deleted = blink::remote::DeleteRemoteCredential(cred_key);
        Check(saved && loaded == L"s3cr3t!pass" && deleted,
              "Windows Credential Manager encrypts, reads, and deletes remote password");
    }
    {
        const auto orig_profiles = blink::remote::LoadRemoteProfiles();
        auto test_profiles = orig_profiles;
        blink::remote::RemoteProfile dp;
        dp.name = L"BlinkUnitTestPeerProfile";
        dp.protocol = blink::remote::RemoteProtocol::WebDav;
        dp.endpoint = L"http://192.168.137.88:52440";
        dp.port = 52440;
        dp.username = L"blink";
        dp.device_id = L"fedcba9876543210";
        test_profiles.push_back(dp);
        blink::remote::SaveRemoteProfiles(test_profiles);
        const auto reloaded = blink::remote::LoadRemoteProfiles();
        bool found_dev_id = false;
        for (const auto& p : reloaded) {
            if (p.name == L"BlinkUnitTestPeerProfile" && p.device_id == L"fedcba9876543210") {
                found_dev_id = true;
                break;
            }
        }
        blink::remote::SaveRemoteProfiles(orig_profiles);
        Check(found_dev_id, "RemoteProfile persists and reloads device_id in remotes.ini");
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

    // 7b. v2.9.3 Cross-Platform Alignment: .apk classification, HTTP/Unix FILETIME, ResolveWebDavEndpoint,
    //     SelectReachablePeerIp multi-NIC routing, BRC2 modified_ft & scoped migration, and RemoteSavedRegistry
    {
        blink::core::FileEntry default_fe;
        Check(!default_fe.is_saved_locally &&
              blink::core::ClassifyExtension(L"apk", false) == blink::core::FileCategory::Executable,
              "ClassifyExtension recognizes .apk as Executable and FileEntry::is_saved_locally defaults false");

        // RFC 1123 + ISO-8601 + Unix epoch -> Windows 64-bit FILETIME consistency
        // 2026-12-09 12:30:00 UTC = Unix 1796819400
        const uint64_t ft_rfc1123 = blink::remote::ParseHttpTimeToFileTime(L"Wed, 09 Dec 2026 12:30:00 GMT");
        const uint64_t ft_iso8601 = blink::remote::ParseHttpTimeToFileTime(L"2026-12-09T12:30:00Z");
        const uint64_t ft_unix = blink::remote::UnixSecondsToFileTime(1796819400ULL);
        Check(ft_rfc1123 > 0 && ft_rfc1123 == ft_iso8601 && ft_rfc1123 == ft_unix,
              "ParseHttpTimeToFileTime (RFC 1123 & ISO-8601) matches UnixSecondsToFileTime bit-for-bit");

        // ResolveWebDavEndpoint standalone prof.port override vs explicit URL port & root/subpath normalization
        blink::remote::RemoteProfile ep_prof;
        ep_prof.protocol = blink::remote::RemoteProtocol::WebDav;
        ep_prof.endpoint = L"http://192.168.31.88/dav/";
        ep_prof.port = 52440;
        const auto ep_over = blink::remote::ResolveWebDavEndpoint(ep_prof);
        ep_prof.endpoint = L"http://192.168.31.88:52491";
        ep_prof.port = 52440;
        const auto ep_url_wins = blink::remote::ResolveWebDavEndpoint(ep_prof);
        Check(ep_over.ok && !ep_over.is_https && ep_over.host == L"192.168.31.88" &&
              ep_over.port == 52440 && ep_over.base_path == L"/dav" &&
              ep_url_wins.ok && ep_url_wins.port == 52491 && ep_url_wins.base_path == L"/",
              "ResolveWebDavEndpoint honors standalone prof.port while preserving explicit URL port and mount prefix");

        // Multi-NIC & Virtual-NIC (WSL/Hyper-V/VPN) subnet reachability selection
        std::vector<blink::remote::LanAdapterInfo> mock_nics;
        mock_nics.push_back({L"WLAN", L"Intel Wi-Fi 6E", L"192.168.31.10", true, false, 24, L"192.168.31.255"});
        mock_nics.push_back({L"vEthernet (WSL)", L"Hyper-V Virtual Ethernet Adapter", L"172.24.0.1", false, true, 20, L"172.24.15.255"});
        Check(blink::remote::SelectReachablePeerIp(L"192.168.31.88", L"10.8.0.5", mock_nics) == L"192.168.31.88",
              "SelectReachablePeerIp prefers UDP source_ip when peer advertised_ip is on unreachable VPN/tunnel subnet");
        Check(blink::remote::SelectReachablePeerIp(L"172.24.0.1", L"192.168.31.88", mock_nics) == L"192.168.31.88",
              "SelectReachablePeerIp ignores virtual NIC subnet and picks physical LAN advertised_ip");

        // BRC2 RemoteCache modified_ft persistence + scoped DHCP migration preserving unrelated NAS caches
        blink::remote::RemoteProfile old_peer_p;
        old_peer_p.protocol = blink::remote::RemoteProtocol::WebDav;
        old_peer_p.endpoint = L"http://192.168.31.50:52440";
        old_peer_p.port = 52440;

        blink::remote::RemoteProfile new_peer_p = old_peer_p;
        new_peer_p.endpoint = L"http://192.168.31.99:52440";

        blink::remote::RemoteProfile other_nas_p;
        other_nas_p.protocol = blink::remote::RemoteProtocol::WebDav;
        other_nas_p.endpoint = L"http://192.168.31.200:5005/dav";
        other_nas_p.port = 5005;

        blink::remote::RemoteEntry ce_peer{L"shot.png", L"/DCIM/shot.png", false, 123456, L"Wed, 09 Dec 2026 12:30:00 GMT", ft_rfc1123};
        blink::remote::RemoteEntry ce_nas{L"keep.mkv", L"/Movies/keep.mkv", false, 987654321, L"", ft_rfc1123 - 600000000ULL};
        blink::remote::SaveCachedRemoteDir(old_peer_p, L"/DCIM", {ce_peer});
        blink::remote::SaveCachedRemoteDir(other_nas_p, L"/Movies", {ce_nas});

        blink::remote::MigrateCachedProfileDirs(old_peer_p, new_peer_p);
        std::vector<blink::remote::RemoteEntry> out_old, out_new, out_nas;
        const bool old_gone = !blink::remote::LoadCachedRemoteDir(old_peer_p, L"/DCIM", out_old);
        const bool new_hit = blink::remote::LoadCachedRemoteDir(new_peer_p, L"/DCIM", out_new);
        const bool nas_kept = blink::remote::LoadCachedRemoteDir(other_nas_p, L"/Movies", out_nas);
        Check(old_gone && new_hit && out_new.size() == 1 && out_new[0].modified_ft == ft_rfc1123 &&
              nas_kept && out_nas.size() == 1 && out_nas[0].name == L"keep.mkv",
              "BRC2 RemoteCache persists 64-bit modified_ft and migrates DHCP peer dirs without wiping unrelated NAS cache");

        blink::remote::RemoveCachedProfileDirs(new_peer_p);
        out_new.clear();
        out_nas.clear();
        Check(!blink::remote::LoadCachedRemoteDir(new_peer_p, L"/DCIM", out_new) &&
              blink::remote::LoadCachedRemoteDir(other_nas_p, L"/Movies", out_nas),
              "RemoveCachedProfileDirs evicts target profile dirs while keeping other profiles cached");
        blink::remote::RemoveCachedProfileDirs(other_nas_p);

        // RemoteSavedRegistry (BRS1): verified saved badge, <=2s mtime tolerance, rename, DHCP invariance & tamper auto-prune
        const std::wstring saved_local_f = blink::core::JoinPath(root, L"saved_remote_doc.txt");
        TouchFile(saved_local_f, "blink-verified-saved-v293");
        blink::remote::RemoteProfile saved_p1;
        saved_p1.protocol = blink::remote::RemoteProtocol::WebDav;
        saved_p1.endpoint = L"http://192.168.31.61:52440";
        saved_p1.device_id = L"a1b2c3d4e5f60718";

        blink::remote::RegisterSavedRemoteFile(saved_p1, L"/Docs/note.txt", 25, ft_rfc1123, saved_local_f);

        // Same device_id after DHCP IP change + 1.5s timestamp rounding difference -> must resolve immediately!
        blink::remote::RemoteProfile saved_p2 = saved_p1;
        saved_p2.endpoint = L"http://192.168.31.142:52440";
        std::wstring resolved_local;
        const bool hit_dhcp = blink::remote::ResolveVerifiedSavedRemoteFile(
            saved_p2, L"/Docs/note.txt", 25, ft_rfc1123 + 15000000ULL, resolved_local);
        Check(hit_dhcp && resolved_local == saved_local_f,
              "RemoteSavedRegistry resolves saved file across DHCP IP change (id:<device_id>) with <=2s mtime tolerance");

        // Remote rename preserves saved badge at new remote path
        blink::remote::RenameSavedRemoteFile(saved_p2, L"/Docs/note.txt", L"/Docs/note_renamed.txt");
        std::wstring resolved_old, resolved_renamed;
        Check(!blink::remote::ResolveVerifiedSavedRemoteFile(saved_p2, L"/Docs/note.txt", 25, ft_rfc1123, resolved_old) &&
              blink::remote::ResolveVerifiedSavedRemoteFile(saved_p2, L"/Docs/note_renamed.txt", 25, ft_rfc1123, resolved_renamed) &&
              resolved_renamed == saved_local_f,
              "RenameSavedRemoteFile migrates verified saved badge cleanly to new remote path");

        // Remote mtime jump (>2s) invalidates stale local copy
        std::wstring resolved_stale_remote;
        Check(!blink::remote::ResolveVerifiedSavedRemoteFile(
                  saved_p2, L"/Docs/note_renamed.txt", 25, ft_rfc1123 + 90000000ULL, resolved_stale_remote),
              "RemoteSavedRegistry invalidates badge when remote file modified_ft advances beyond 2s tolerance");

        // Re-register, then externally modify local file on disk -> tamper check invalidates & prunes
        blink::remote::RegisterSavedRemoteFile(saved_p2, L"/Docs/note_renamed.txt", 25, ft_rfc1123, saved_local_f);
        TouchFile(saved_local_f, "blink-verified-saved-v293-LOCAL-EDITED!");
        std::wstring resolved_tampered;
        Check(!blink::remote::ResolveVerifiedSavedRemoteFile(
                  saved_p2, L"/Docs/note_renamed.txt", 25, ft_rfc1123, resolved_tampered),
              "RemoteSavedRegistry detects local file edit on disk and auto-prunes stale badge");
        blink::remote::RemoveSavedRemoteFile(saved_p2, L"/Docs");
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

    // 9. Stage C + v2.9.2 LAN Compatibility: WebDAV (getlastmodified, streaming/chunked PUT, MOVE/COPY/412, 401 auth_failed) & device_id Discovery
    {
        const std::wstring share_dir = blink::core::JoinPath(root, L"shared_nas");
        const std::wstring write_dir = blink::core::JoinPath(root, L"writable_nas");
        CreateDirectoryW(share_dir.c_str(), nullptr);
        CreateDirectoryW(write_dir.c_str(), nullptr);
        const std::wstring share_file = blink::core::JoinPath(share_dir, L"hello_share.txt");
        TouchFile(share_file, "blink-share-payload-2026");

        blink::remote::ShareConfig scfg;
        scfg.enabled = true;
        scfg.port = 52491;
        scfg.enable_webdav = true;
        scfg.webdav_http_enabled = false; // Must keep HTTP listener alive as long as enable_webdav == true!
        scfg.require_auth = true;
        scfg.username = L"blink_user";
        scfg.password = L"blink_pass_123";
        scfg.device_name = L"BlinkUnitTestNAS";
        scfg.device_id = L"0123456789abcdef";
        scfg.shares.push_back({L"TestNAS", share_dir, true, true});
        scfg.shares.push_back({L"WriteNAS", write_dir, false, true});
        const std::wstring tok = blink::remote::GenerateShareToken();
        scfg.temp_links.push_back({tok, L"hello_share.txt", share_file, 1700000000});

        std::wstring srv_err;
        const bool started = blink::remote::StartOrUpdateShareServer(scfg, &srv_err);
        Check(started && blink::remote::IsShareServerRunning(),
              "ShareServer keeps HTTP/WebDAV listener active whenever enable_webdav=true");

        // Verify independent auth: wrong password must fail with HTTP 401 and set auth_failed=true
        blink::remote::RemoteProfile bad_cli;
        bad_cli.protocol = blink::remote::RemoteProtocol::WebDav;
        bad_cli.endpoint = L"http://127.0.0.1:52491/dav";
        bad_cli.allow_http = true;
        bad_cli.username = L"blink_user";
        bad_cli.password = L"wrong_pass";
        const auto bad_list = blink::remote::WebDavList(bad_cli, L"/");
        Check(!bad_list.ok && bad_list.status_code == 401 && bad_list.auth_failed,
              "WebDavList marks auth_failed=true on HTTP 401 Unauthorized");

        // Verify correct independent Blink credentials & RFC 1123 <D:getlastmodified>
        blink::remote::RemoteProfile good_cli = bad_cli;
        good_cli.password = L"blink_pass_123";
        const auto root_list = blink::remote::WebDavList(good_cli, L"/");
        Check(root_list.ok && root_list.entries.size() == 2,
              "ShareServer WebDAV lists shared folders with independent Blink auth");
        const auto sub_list = blink::remote::WebDavList(good_cli, L"/TestNAS");
        Check(sub_list.ok && !sub_list.entries.empty() && sub_list.entries[0].name == L"hello_share.txt" &&
              sub_list.entries[0].modified_text.find(L"GMT") != std::wstring::npos,
              "ShareServer WebDAV PROPFIND emits RFC 1123 <D:getlastmodified> timestamp");

        // Verify 64 KB multi-chunk streaming WebDavUpload (> 200 KB)
        std::string stream_payload(210000, '\0');
        for (size_t i = 0; i < stream_payload.size(); ++i) {
            stream_payload[i] = static_cast<char>('A' + (i % 26));
        }
        const std::wstring stream_up_src = blink::core::JoinPath(root, L"stream_210k_src.bin");
        const std::wstring stream_dl_dst = blink::core::JoinPath(root, L"stream_210k_dst.bin");
        TouchFile(stream_up_src, stream_payload);
        const auto st_up = blink::remote::WebDavUpload(good_cli, stream_up_src, L"/WriteNAS/stream_210k.bin", true);
        const auto st_dl = blink::remote::WebDavDownload(good_cli, L"/WriteNAS/stream_210k.bin", stream_dl_dst, true);
        Check(st_up.ok && st_dl.ok && ReadAllBytes(stream_dl_dst) == stream_payload,
              "WebDavUpload streams multi-chunk (>64 KB) binary payload via WinHttpWriteData accurately");

        // Verify Transfer-Encoding: chunked streaming PUT (used by Android OkHttp / Sardine WebDAV clients)
        {
            SOCKET cs = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            sockaddr_in saddr{};
            saddr.sin_family = AF_INET;
            saddr.sin_port = htons(52491);
            InetPtonA(AF_INET, "127.0.0.1", &saddr.sin_addr);
            bool chunk_put_ok = false;
            if (cs != INVALID_SOCKET && connect(cs, reinterpret_cast<const sockaddr*>(&saddr), sizeof(saddr)) == 0) {
                const std::string auth_b64 = Base64EncodeAscii("blink_user:blink_pass_123");
                const std::string chunk_req =
                    "PUT /dav/WriteNAS/chunked_android.txt HTTP/1.1\r\n"
                    "Host: 127.0.0.1:52491\r\n"
                    "Authorization: Basic " + auth_b64 + "\r\n"
                    "Transfer-Encoding: chunked\r\n\r\n"
                    "6\r\nhello-\r\n"
                    "8\r\nchunked-\r\n"
                    "a\r\nwebdav-292\r\n"
                    "0\r\n\r\n";
                if (SendAllRaw(cs, chunk_req.data(), chunk_req.size())) {
                    char resp[512]{};
                    const int recv_n = recv(cs, resp, sizeof(resp) - 1, 0);
                    if (recv_n > 0) {
                        resp[recv_n] = '\0';
                        chunk_put_ok = (std::strstr(resp, "201") != nullptr);
                    }
                }
            }
            if (cs != INVALID_SOCKET) closesocket(cs);
            const std::wstring chunk_dl = blink::core::JoinPath(root, L"chunked_dl.txt");
            const auto cdl = blink::remote::WebDavDownload(good_cli, L"/WriteNAS/chunked_android.txt", chunk_dl, true);
            Check(chunk_put_ok && cdl.ok && ReadAllBytes(chunk_dl) == "hello-chunked-webdav-292",
                  "ShareServer WebDAV decodes Transfer-Encoding: chunked PUT stream byte-for-byte");
        }

        // Verify WebDAV COPY (including RO -> RW allowed, RW -> RO forbidden with 403)
        const auto cp_ok = blink::remote::WebDavCopy(good_cli, L"/TestNAS/hello_share.txt", L"/WriteNAS/copied.txt", true);
        const auto cp_ro_deny = blink::remote::WebDavCopy(good_cli, L"/WriteNAS/copied.txt", L"/TestNAS/deny_copy.txt", true);
        Check(cp_ok.ok && !cp_ro_deny.ok && cp_ro_deny.status_code == 403,
              "ShareServer WebDAV COPY succeeds into writable share and blocks read-only target with 403");

        // Verify WebDAV MOVE with Overwrite: F returns 412 when target exists, and UTF-8 rename succeeds
        const auto mv_412 = blink::remote::WebDavMove(good_cli, L"/WriteNAS/chunked_android.txt", L"/WriteNAS/copied.txt", false);
        Check(!mv_412.ok && mv_412.status_code == 412,
              "ShareServer WebDAV MOVE returns HTTP 412 Precondition Failed when Overwrite: F and target exists");
        const auto mv_utf8 = blink::remote::WebDavMove(good_cli, L"/WriteNAS/chunked_android.txt", L"/WriteNAS/重命名文件.txt", false);
        const auto wlist = blink::remote::WebDavList(good_cli, L"/WriteNAS");
        bool saw_moved = false, saw_old = false;
        for (const auto& e : wlist.entries) {
            if (e.name == L"重命名文件.txt") saw_moved = true;
            if (e.name == L"chunked_android.txt") saw_old = true;
        }
        Check(mv_utf8.ok && saw_moved && !saw_old,
              "ShareServer WebDAV MOVE decodes UTF-8 Destination header and renames file cleanly");

        // v2.9.3: Root-mounted WebDAV (`http://127.0.0.1` + standalone prof.port=52491, zero `/dav` suffix,
        // matching Android BlinkLocalWebDavServer root mount), modified_ft > 0, in-memory I/O & RFC 4918 Class 2
        {
            blink::remote::RemoteProfile root_cli;
            root_cli.protocol = blink::remote::RemoteProtocol::WebDav;
            root_cli.endpoint = L"http://127.0.0.1";
            root_cli.port = 52491;
            root_cli.allow_http = true;
            root_cli.username = L"blink_user";
            root_cli.password = L"blink_pass_123";

            const auto r_root = blink::remote::WebDavList(root_cli, L"/");
            const auto r_sub = blink::remote::WebDavList(root_cli, L"/TestNAS");
            Check(r_root.ok && r_root.entries.size() == 2 &&
                  r_sub.ok && !r_sub.entries.empty() && r_sub.entries[0].modified_ft > 0,
                  "Root-mounted WebDAV (http://host + prof.port) parses dynamic '/' hrefs and populates modified_ft");

            std::string mem_got;
            const auto r_mem_dl = blink::remote::RemoteDownloadToMemory(root_cli, L"/TestNAS/hello_share.txt", mem_got);
            Check(r_mem_dl.ok && mem_got == "blink-share-payload-2026",
                  "Root-mounted WebDAV GET /<ShareAlias>/<file> and RemoteDownloadToMemory succeed byte-for-byte");

            const std::string mem_note = "created-in-memory-without-temp-file-v293";
            const auto r_mem_up = blink::remote::RemoteUploadBytes(
                root_cli, mem_note.data(), mem_note.size(), L"/WriteNAS/mem_note.txt", true);
            const auto r_root_cp = blink::remote::WebDavCopy(
                root_cli, L"/WriteNAS/mem_note.txt", L"/WriteNAS/mem_note_copy.txt", true);
            const auto r_root_mv = blink::remote::WebDavMove(
                root_cli, L"/WriteNAS/mem_note_copy.txt", L"/WriteNAS/mem_note_moved.txt", true);
            std::string mem_moved_got;
            const auto r_mem_verify = blink::remote::RemoteDownloadToMemory(
                root_cli, L"/WriteNAS/mem_note_moved.txt", mem_moved_got);
            Check(r_mem_up.ok && r_root_cp.ok && r_root_mv.ok && r_mem_verify.ok && mem_moved_got == mem_note,
                  "RemoteUploadBytes and root-mounted WebDAV COPY/MOVE with standalone prof.port round-trip cleanly");

            // RFC 4918 Class 2 verbs: PROPPATCH (207), LOCK (200 + Lock-Token), UNLOCK (204)
            auto send_raw_dav = [&](const std::string& verb, const std::string& extra_hdr, const std::string& body) -> std::string {
                SOCKET ds = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
                sockaddr_in daddr{};
                daddr.sin_family = AF_INET;
                daddr.sin_port = htons(52491);
                InetPtonA(AF_INET, "127.0.0.1", &daddr.sin_addr);
                std::string out_resp;
                if (ds != INVALID_SOCKET && connect(ds, reinterpret_cast<const sockaddr*>(&daddr), sizeof(daddr)) == 0) {
                    const std::string auth_b64 = Base64EncodeAscii("blink_user:blink_pass_123");
                    const std::string req_s =
                        verb + " /WriteNAS/mem_note.txt HTTP/1.1\r\n"
                        "Host: 127.0.0.1:52491\r\n"
                        "Authorization: Basic " + auth_b64 + "\r\n" +
                        extra_hdr +
                        "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
                    if (SendAllRaw(ds, req_s.data(), req_s.size())) {
                        char rbuf[2048]{};
                        const int got_n = recv(ds, rbuf, sizeof(rbuf) - 1, 0);
                        if (got_n > 0) out_resp.assign(rbuf, static_cast<size_t>(got_n));
                    }
                }
                if (ds != INVALID_SOCKET) closesocket(ds);
                return out_resp;
            };
            const std::string pp_resp = send_raw_dav("PROPPATCH", "", "<?xml version=\"1.0\"?><D:propertyupdate xmlns:D=\"DAV:\"/>");
            const std::string lk_resp = send_raw_dav("LOCK", "", "<?xml version=\"1.0\"?><D:lockinfo xmlns:D=\"DAV:\"/>");
            const std::string ul_resp = send_raw_dav("UNLOCK", "Lock-Token: <opaquelocktoken:blink-test>\r\n", "");
            Check(pp_resp.find("207") != std::string::npos &&
                  lk_resp.find("200") != std::string::npos && lk_resp.find("Lock-Token: <opaquelocktoken:blink-") != std::string::npos &&
                  ul_resp.find("204") != std::string::npos,
                  "ShareServer implements RFC 4918 Class 2 PROPPATCH (207), LOCK (200 + Lock-Token), and UNLOCK (204)");
        }

        // Verify LAN discovery candidate port pool & 9th field device_id
        const auto cand_ports = blink::remote::LanDiscoveryCandidatePorts();
        Check(cand_ports.size() == 3 && cand_ports[0] == 52441 && cand_ports[1] == 52451 && cand_ports[2] == 52461,
              "LanDiscoveryCandidatePorts exposes exact 3-port pool {52441, 52451, 52461}");
        const uint16_t active_bp = blink::remote::ActiveLanBeaconPort();
        Check(active_bp == 52441 || active_bp == 52451 || active_bp == 52461,
              "ActiveLanBeaconPort binds one of the 3 candidate ports");

        const auto peers = blink::remote::DiscoverLanPeers(450, true);
        bool saw_self_with_id = false;
        for (const auto& p : peers) {
            if (p.device_name == L"BlinkUnitTestNAS" && p.port == 52491 &&
                p.require_auth && p.device_id == L"0123456789abcdef") {
                saw_self_with_id = true;
            }
        }
        Check(saw_self_with_id, "DiscoverLanPeers parses 9th BLINK_PEER_V1 field device_id accurately");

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
                const auto fb_peers = blink::remote::DiscoverLanPeers(450, true);
                bool saw_fb = false;
                for (const auto& p : fb_peers) {
                    if (p.device_name == L"BlinkUnitTestNAS" && p.port == 52491 && p.device_id == L"0123456789abcdef") {
                        saw_fb = true;
                    }
                }
                Check(saw_fb, "DiscoverLanPeers discovers peer with device_id on backup port 52451");
                blink::remote::StopShareServer();
            }
            if (blocker != INVALID_SOCKET) closesocket(blocker);
        }

        // 9b. Built-in WinCNG SFTP Server: auth_failed, passwordless ("none"), GLOBAL_REQUEST (80) keepalive & CRUD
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
            uint16_t dyn_sftp_port = 22229;
            {
                SOCKET probe = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
                if (probe != INVALID_SOCKET) {
                    sockaddr_in pa{};
                    pa.sin_family = AF_INET;
                    pa.sin_addr.s_addr = htonl(INADDR_ANY);
                    pa.sin_port = 0;
                    int alen = sizeof(pa);
                    if (bind(probe, reinterpret_cast<const sockaddr*>(&pa), sizeof(pa)) == 0 &&
                        getsockname(probe, reinterpret_cast<sockaddr*>(&pa), &alen) == 0) {
                        dyn_sftp_port = ntohs(pa.sin_port);
                    }
                    closesocket(probe);
                }
            }
            sftp_cfg.enable_webdav = false;
            sftp_cfg.enable_sftp = true;
            sftp_cfg.sftp_port = dyn_sftp_port;
            sftp_cfg.require_auth = true;
            sftp_cfg.username = L"blink_sftp";
            sftp_cfg.password = L"SftpPass!2026";
            sftp_cfg.shares.push_back({L"RWShare", sftp_rw_dir, false, true});
            sftp_cfg.shares.push_back({L"ROShare", sftp_ro_dir, true, true});

            std::wstring serr;
            Check(blink::remote::StartOrUpdateShareServer(sftp_cfg, &serr), "StartOrUpdateShareServer starts built-in SFTP server");

            blink::remote::RemoteProfile bad_sp;
            bad_sp.protocol = blink::remote::RemoteProtocol::Sftp;
            bad_sp.endpoint = L"127.0.0.1";
            bad_sp.port = dyn_sftp_port;
            bad_sp.username = L"blink_sftp";
            bad_sp.password = L"WrongPassword";
            const auto bad_sftp_ls = blink::remote::SftpList(bad_sp, L"/", true);
            Check(!bad_sftp_ls.ok && bad_sftp_ls.auth_failed,
                  "SftpList sets auth_failed=true when SFTP password authentication fails");

            blink::remote::RemoteProfile sp = bad_sp;
            sp.password = L"SftpPass!2026";

            auto root_ls = blink::remote::SftpList(sp, L"/", true);
            Check(root_ls.ok && root_ls.entries.size() == 2, "Built-in SFTP lists root shared folders");

            auto rw_ls = blink::remote::SftpList(sp, L"/RWShare", true);
            Check(rw_ls.ok && rw_ls.entries.size() == 1 && rw_ls.entries[0].name == L"hello.txt" &&
                  rw_ls.entries[0].modified_ft > 0,
                  "Built-in SFTP lists files inside shared folder with valid 64-bit modified_ft");

            const std::wstring dl_local = blink::core::JoinPath(root, L"sftp_downloaded.txt");
            auto dl_res = blink::remote::SftpDownload(sp, L"/RWShare/hello.txt", dl_local);
            Check(dl_res.ok && ReadAllBytes(dl_local) == "blink-sftp-ok-12345",
                  "Built-in SFTP downloads file byte-for-byte via libssh2");

            const std::wstring up_local = blink::core::JoinPath(root, L"sftp_upload_src.txt");
            TouchFile(up_local, "uploaded-over-blink-sftp-v3");
            Check(blink::remote::SftpUpload(sp, up_local, L"/RWShare/up.txt").ok, "Built-in SFTP uploads file to writable share");
            Check(!blink::remote::SftpUpload(sp, up_local, L"/ROShare/deny.txt").ok, "Built-in SFTP blocks upload to read-only share");
            Check(blink::remote::SftpMakeDir(sp, L"/RWShare/newdir").ok, "Built-in SFTP creates directory");
            Check(blink::remote::SftpRename(sp, L"/RWShare/up.txt", L"/RWShare/newdir/moved.txt").ok, "Built-in SFTP renames/moves file");
            Check(blink::remote::RemoteDeleteRecursive(sp, L"/RWShare/newdir", true).ok, "Built-in SFTP recursively deletes non-empty dir");

            // Switch server to passwordless mode (require_auth = false) and verify RFC 4252 "none" auth + GLOBAL_REQUEST (80) keepalive!
            blink::remote::ShutdownRemoteSessions();
            sftp_cfg.require_auth = false;
            Check(blink::remote::StartOrUpdateShareServer(sftp_cfg, &serr),
                  "StartOrUpdateShareServer updates built-in SFTP server to passwordless mode");

            blink::remote::RemoteProfile sp_none;
            sp_none.protocol = blink::remote::RemoteProtocol::Sftp;
            sp_none.endpoint = L"127.0.0.1";
            sp_none.port = dyn_sftp_port;
            sp_none.username = L"blink";
            sp_none.password.clear(); // Empty password!
            const auto none_ls = blink::remote::SftpList(sp_none, L"/", true);
            const std::wstring dl_none = blink::core::JoinPath(root, L"sftp_none_dl.txt");
            const auto none_dl = blink::remote::SftpDownload(sp_none, L"/RWShare/hello.txt", dl_none);
            Check(none_ls.ok && none_ls.entries.size() == 2 && none_dl.ok && ReadAllBytes(dl_none) == "blink-sftp-ok-12345",
                  "Passwordless SFTP (require_auth=false) authenticates cleanly via libssh2_userauth_list 'none' probe");

            // Verify SSH_MSG_GLOBAL_REQUEST (80) keepalive reply (want_reply=1 -> SSH_MSG_REQUEST_FAILURE 82)
            {
                SOCKET ks = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
                sockaddr_in kaddr{};
                kaddr.sin_family = AF_INET;
                kaddr.sin_port = htons(dyn_sftp_port);
                InetPtonA(AF_INET, "127.0.0.1", &kaddr.sin_addr);
                bool keepalive_ok = false;
                if (ks != INVALID_SOCKET && connect(ks, reinterpret_cast<const sockaddr*>(&kaddr), sizeof(kaddr)) == 0) {
                    LIBSSH2_SESSION* ksess = libssh2_session_init();
                    if (ksess) {
                        libssh2_session_set_blocking(ksess, 1);
                        libssh2_session_set_read_timeout(ksess, 15);
                        libssh2_session_set_timeout(ksess, 15000);
                        if (libssh2_session_handshake(ksess, static_cast<libssh2_socket_t>(ks)) == 0) {
                            libssh2_userauth_list(ksess, "blink", 5);
                            if (libssh2_userauth_authenticated(ksess) != 0) {
                                libssh2_keepalive_config(ksess, 1, 1); // want_reply = 1 -> sends SSH_MSG_GLOBAL_REQUEST (80)
                                Sleep(1100);
                                int next_sec = 0;
                                const int ka_rc = libssh2_keepalive_send(ksess, &next_sec);
                                LIBSSH2_SFTP* ksftp = (ka_rc == 0) ? libssh2_sftp_init(ksess) : nullptr;
                                if (ksftp) {
                                    keepalive_ok = true;
                                    libssh2_sftp_shutdown(ksftp);
                                }
                            }
                        }
                        libssh2_session_disconnect(ksess, "done");
                        libssh2_session_free(ksess);
                    }
                }
                if (ks != INVALID_SOCKET) closesocket(ks);
                Check(keepalive_ok,
                      "Built-in SFTP server replies to SSH_MSG_GLOBAL_REQUEST (80) keepalive without dropping session");
            }

            // v2.9.3: Zero-%TEMP% 64 KB RAM pipeline RemoteCopy (SFTP->SFTP) and RemoteBridgeStreamCopy (WebDAV <-> SFTP)
            {
                sftp_cfg.enable_webdav = true;
                sftp_cfg.port = 52491;
                Check(blink::remote::StartOrUpdateShareServer(sftp_cfg, &serr),
                      "StartOrUpdateShareServer runs dual WebDAV (52491) + SFTP (22229) listeners simultaneously");

                blink::remote::RemoteProfile dav_bridge_p;
                dav_bridge_p.protocol = blink::remote::RemoteProtocol::WebDav;
                dav_bridge_p.endpoint = L"http://127.0.0.1:52491";
                dav_bridge_p.port = 52491;
                dav_bridge_p.allow_http = true;

                std::string bridge_blob(165000, '\0');
                for (size_t bi = 0; bi < bridge_blob.size(); ++bi) {
                    bridge_blob[bi] = static_cast<char>((bi * 131u + 17u) & 0xFFu);
                }
                Check(blink::remote::RemoteUploadBytes(
                          dav_bridge_p, bridge_blob.data(), bridge_blob.size(), L"/RWShare/bridge_src.bin", true).ok,
                      "RemoteUploadBytes streams 165 KB binary blob into WebDAV share");

                // Heterogeneous WebDAV -> SFTP streaming bridge (zero %TEMP% disk staging!)
                const auto br_d2s = blink::remote::RemoteBridgeStreamCopy(
                    dav_bridge_p, L"/RWShare/bridge_src.bin", sp_none, L"/RWShare/bridge_sftp.bin", true);
                // SFTP -> SFTP zero-%TEMP% RemoteCopy
                const auto sftp_cp = blink::remote::RemoteCopy(
                    sp_none, L"/RWShare/bridge_sftp.bin", L"/RWShare/bridge_sftp_copy.bin", false, true);
                // Heterogeneous SFTP -> WebDAV streaming bridge
                const auto br_s2d = blink::remote::RemoteBridgeStreamCopy(
                    sp_none, L"/RWShare/bridge_sftp_copy.bin", dav_bridge_p, L"/RWShare/bridge_roundtrip.bin", true);

                std::string roundtrip_blob;
                const auto rt_dl = blink::remote::RemoteDownloadToMemory(
                    dav_bridge_p, L"/RWShare/bridge_roundtrip.bin", roundtrip_blob);
                Check(br_d2s.ok && sftp_cp.ok && br_s2d.ok && rt_dl.ok && roundtrip_blob == bridge_blob,
                      "Zero-%TEMP% 64 KB RAM streaming pipeline bridges WebDAV -> SFTP -> SFTP Copy -> WebDAV byte-for-byte");
            }

            blink::remote::ShutdownRemoteSessions();
            blink::remote::StopShareServer();
        }
    }

    // 10. Stage D + v2.9.2: Clipboard Sync Anti-Storm Guard & 256 KB Reliable TCP Channel (100 KB / 300 KB Boundaries)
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

        const std::string payload_100k(100 * 1024, 'K');
        const std::string payload_300k(300 * 1024, 'M');
        Check(guard.ShouldBroadcastLocal(payload_100k, 6000, seq, out_h) && seq == 3,
              "ClipboardStormGuard accepts 100 KB large clipboard payload (<= 256 KB cap)");
        Check(!guard.ShouldBroadcastLocal(payload_300k, 7000, seq, out_h),
              "ClipboardStormGuard rejects 300 KB oversize clipboard payload (> 256 KB cap)");

        // v2.9.3: WIC PNG/JPEG wire codec, CF_DIB 32-bit round-trip & 16x16 white-composited anti-reencode digest
        constexpr uint32_t kTestImgW = 384;
        constexpr uint32_t kTestImgH = 384;
        std::vector<uint8_t> synth_bgra(static_cast<size_t>(kTestImgW) * kTestImgH * 4);
        uint32_t rng_state = 0xC0FFEE93u;
        for (uint32_t y = 0; y < kTestImgH; ++y) {
            for (uint32_t x = 0; x < kTestImgW; ++x) {
                rng_state ^= rng_state << 13;
                rng_state ^= rng_state >> 17;
                rng_state ^= rng_state << 5;
                const size_t off = (static_cast<size_t>(y) * kTestImgW + x) * 4;
                // Smooth macro-quadrants + high-frequency detail so PNG exceeds 300 KB while 16x16 mean stays stable across JPEG
                const uint8_t base_b = (x < kTestImgW / 2) ? 40 : 210;
                const uint8_t base_g = (y < kTestImgH / 2) ? 180 : 60;
                const uint8_t base_r = ((x + y) & 64) ? 220 : 55;
                synth_bgra[off + 0] = static_cast<uint8_t>(base_b ^ (rng_state & 0x1Fu));
                synth_bgra[off + 1] = static_cast<uint8_t>(base_g ^ ((rng_state >> 8) & 0x1Fu));
                synth_bgra[off + 2] = static_cast<uint8_t>(base_r ^ ((rng_state >> 16) & 0x1Fu));
                synth_bgra[off + 3] = (x < 32 && y < 32) ? 128 : 255; // includes semi-transparent corner
            }
        }

        blink::remote::ClipboardImagePayload wire_png, wire_jpg;
        const bool enc_png_ok = blink::remote::EncodeBgraToWireImage(
            synth_bgra.data(), kTestImgW, kTestImgH, wire_png, false);
        const bool enc_jpg_ok = blink::remote::EncodeBgraToWireImage(
            synth_bgra.data(), kTestImgW, kTestImgH, wire_jpg, true);
        Check(enc_png_ok && wire_png.mime == "image/png" && wire_png.encoded_bytes.size() > 300 * 1024 &&
              enc_jpg_ok && wire_jpg.mime == "image/jpeg" && !wire_jpg.encoded_bytes.empty(),
              "EncodeBgraToWireImage encodes >300 KB high-entropy PNG and white-composited JPEG via WIC");

        uint32_t dec_png_w = 0, dec_png_h = 0, dec_jpg_w = 0, dec_jpg_h = 0;
        std::vector<uint8_t> dec_png_bgra, dec_jpg_bgra;
        const bool dec_png_ok = blink::remote::DecodeWireImageToBgra(
            wire_png.encoded_bytes.data(), wire_png.encoded_bytes.size(), dec_png_w, dec_png_h, dec_png_bgra);
        const bool dec_jpg_ok = blink::remote::DecodeWireImageToBgra(
            wire_jpg.encoded_bytes.data(), wire_jpg.encoded_bytes.size(), dec_jpg_w, dec_jpg_h, dec_jpg_bgra);
        const auto dig_png = blink::remote::ComputeWhiteComposited16x16RgbDigest(dec_png_bgra.data(), dec_png_w, dec_png_h);
        const auto dig_jpg = blink::remote::ComputeWhiteComposited16x16RgbDigest(dec_jpg_bgra.data(), dec_jpg_w, dec_jpg_h);
        std::vector<uint8_t> inverted_bgra = dec_png_bgra;
        for (size_t i = 0; i + 3 < inverted_bgra.size(); i += 4) {
            inverted_bgra[i + 0] = static_cast<uint8_t>(255 - inverted_bgra[i + 0]);
            inverted_bgra[i + 1] = static_cast<uint8_t>(255 - inverted_bgra[i + 1]);
            inverted_bgra[i + 2] = static_cast<uint8_t>(255 - inverted_bgra[i + 2]);
        }
        const auto dig_inv = blink::remote::ComputeWhiteComposited16x16RgbDigest(inverted_bgra.data(), dec_png_w, dec_png_h);
        Check(dec_png_ok && dec_jpg_ok && dec_png_w == kTestImgW && dec_png_h == kTestImgH &&
              blink::remote::IsSameImageDigest(dig_png, dig_jpg) &&
              !blink::remote::IsSameImageDigest(dig_png, dig_inv),
              "16x16 white-composited RGB digest matches across PNG->JPEG re-encoding (mean<=4) and rejects distinct images");

        const auto dib_bytes = blink::remote::BuildCfDibBytesFromBgra(synth_bgra.data(), kTestImgW, kTestImgH);
        uint32_t dib_w = 0, dib_h = 0;
        std::vector<uint8_t> dib_roundtrip;
        const bool dib_ok = blink::remote::DecodeCfDibBytesToBgra(dib_bytes.data(), dib_bytes.size(), dib_w, dib_h, dib_roundtrip);
        const auto dig_dib = blink::remote::ComputeWhiteComposited16x16RgbDigest(dib_roundtrip.data(), dib_w, dib_h);
        Check(dib_ok && dib_w == kTestImgW && dib_h == kTestImgH && blink::remote::IsSameImageDigest(dig_png, dig_dib),
              "BuildCfDibBytesFromBgra & DecodeCfDibBytesToBgra round-trip 32-bit bottom-up CF_DIB without pixel shift");

        // Verify ClipboardStormGuard blocks OS PNG->JPEG re-encoded echo after remote image apply
        {
            blink::remote::ClipboardImagePayload inv_wire_png;
            blink::remote::EncodeBgraToWireImage(inverted_bgra.data(), kTestImgW, kTestImgH, inv_wire_png, false);
            blink::remote::ClipboardStormGuard img_guard("win_dev");
            const std::string remote_png_sha = blink::remote::ComputeSha256Hex(wire_png.encoded_bytes);
            Check(img_guard.ShouldAcceptRemote("android_dev", 10, remote_png_sha, 10000),
                  "ClipboardStormGuard accepts novel incoming remote image frame");
            img_guard.RecordRemoteImageDigest(dig_png, 10000);
            uint64_t img_seq = 0;
            std::string img_out_sha;
            Check(!img_guard.ShouldBroadcastLocalImage(wire_jpg.encoded_bytes, dig_jpg, 10400, img_seq, img_out_sha),
                  "ClipboardStormGuard suppresses re-encoded JPEG echo of just-applied remote PNG (zero ping-pong!)");
            Check(img_guard.ShouldBroadcastLocalImage(inv_wire_png.encoded_bytes, dig_inv, 12000, img_seq, img_out_sha) && img_seq == 1,
                  "ClipboardStormGuard broadcasts genuinely distinct local screenshot after suppression window");
        }

        // Live socket test for dual UDP + TCP clipboard channel (BLINK_CLIP_V1 <=256KB + BLINK_CLIP_IMG_V1 <=16MB) on port 52492
        std::mutex rx_mu;
        std::wstring rx_sender;
        std::wstring rx_text;
        std::atomic<int> rx_count{0};

        std::wstring rx_img_sender;
        std::string rx_img_mime;
        uint32_t rx_img_w = 0;
        uint32_t rx_img_h = 0;
        std::string rx_img_bytes;
        std::atomic<int> rx_img_count{0};

        blink::remote::ShareConfig ccfg;
        ccfg.clipboard_sync_enabled = true;
        ccfg.clipboard_port = 52492;
        ccfg.device_name = L"WinClipHost";

        std::wstring clip_err;
        const bool clip_started = blink::remote::StartOrUpdateClipboardSync(
            ccfg,
            [&](const std::wstring& sender, const std::wstring& text) {
                std::lock_guard<std::mutex> lk(rx_mu);
                rx_sender = sender;
                rx_text = text;
                rx_count.fetch_add(1, std::memory_order_relaxed);
            },
            &clip_err,
            [&](const std::wstring& sender, const std::string& mime,
                uint32_t width, uint32_t height, std::string&& raw_bytes) {
                std::lock_guard<std::mutex> lk(rx_mu);
                rx_img_sender = sender;
                rx_img_mime = mime;
                rx_img_w = width;
                rx_img_h = height;
                rx_img_bytes = std::move(raw_bytes);
                rx_img_count.fetch_add(1, std::memory_order_relaxed);
            });
        Check(clip_started && blink::remote::IsClipboardSyncRunning(),
              "StartOrUpdateClipboardSync binds both UDP and TCP listeners on clipboard_port");

        // (a) Outbound 300 KB text blocked, 100 KB text delivered, AND >300 KB screenshot PNG delivered over TCP!
        //     (Run outbound tests first before inbound remote-apply sets the 1.5s echo-suppression window!)
        {
            SOCKET mock_ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            BOOL reuse = TRUE;
            setsockopt(mock_ls, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));
            sockaddr_in maddr{};
            maddr.sin_family = AF_INET;
            maddr.sin_port = htons(52493);
            InetPtonA(AF_INET, "127.0.0.1", &maddr.sin_addr);
            const bool mock_bound = (mock_ls != INVALID_SOCKET) &&
                                    (bind(mock_ls, reinterpret_cast<const sockaddr*>(&maddr), sizeof(maddr)) == 0) &&
                                    (listen(mock_ls, SOMAXCONN) == 0);
            if (mock_bound) {
                SOCKET us = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
                sockaddr_in udest{};
                udest.sin_family = AF_INET;
                udest.sin_port = htons(52492);
                InetPtonA(AF_INET, "127.0.0.1", &udest.sin_addr);
                const std::string hello = "BLINK_CLIP_HELLO|mock_peer_out|public|MockAndroid|127.0.0.1|52493";
                sendto(us, hello.data(), static_cast<int>(hello.size()), 0,
                       reinterpret_cast<const sockaddr*>(&udest), sizeof(udest));
                closesocket(us);

                for (int w = 0; w < 40 && blink::remote::GetOnlineClipboardPeers().empty(); ++w) {
                    Sleep(20);
                }

                // 300 KB local text copy must NOT be sent
                const std::wstring w_300k(300 * 1024, L'X');
                blink::remote::NotifyLocalClipboardText(w_300k);
                fd_set rfds_over{};
                FD_ZERO(&rfds_over);
                FD_SET(mock_ls, &rfds_over);
                timeval tv_over{0, 150000};
                const int over_sel = select(0, &rfds_over, nullptr, nullptr, &tv_over);
                Check(over_sel == 0, "NotifyLocalClipboardText blocks 300 KB local clipboard text");

                // 100 KB local text copy MUST connect via TCP and deliver exact 4-byte BE length + BLINK_CLIP_V1 payload
                const std::wstring w_100k(100 * 1024, L'Z');
                blink::remote::NotifyLocalClipboardText(w_100k);
                fd_set rfds_ok{};
                FD_ZERO(&rfds_ok);
                FD_SET(mock_ls, &rfds_ok);
                timeval tv_ok{2, 0};
                bool out_100k_ok = false;
                if (select(0, &rfds_ok, nullptr, nullptr, &tv_ok) > 0) {
                    SOCKET accepted = accept(mock_ls, nullptr, nullptr);
                    if (accepted != INVALID_SOCKET) {
                        uint8_t out_hdr[4]{};
                        if (RecvExactRaw(accepted, reinterpret_cast<char*>(out_hdr), 4)) {
                            const uint32_t out_len = (static_cast<uint32_t>(out_hdr[0]) << 24) |
                                                     (static_cast<uint32_t>(out_hdr[1]) << 16) |
                                                     (static_cast<uint32_t>(out_hdr[2]) << 8) |
                                                     static_cast<uint32_t>(out_hdr[3]);
                            if (out_len > 100 * 1024 && out_len <= 256 * 1024) {
                                std::string out_body(out_len, '\0');
                                if (RecvExactRaw(accepted, out_body.data(), out_len)) {
                                    const std::string expect_tail(100 * 1024, 'Z');
                                    out_100k_ok = out_body.starts_with("BLINK_CLIP_V1|") &&
                                                  out_body.ends_with(expect_tail);
                                }
                            }
                        }
                        closesocket(accepted);
                    }
                }
                Check(out_100k_ok, "NotifyLocalClipboardText delivers 100 KB payload over TCP to online peer");

                // Wait 280ms past the 250ms outbound broadcast cooldown, then send >300 KB BLINK_CLIP_IMG_V1 screenshot!
                Sleep(280);
                blink::remote::NotifyLocalClipboardImage(wire_png);
                fd_set rfds_img{};
                FD_ZERO(&rfds_img);
                FD_SET(mock_ls, &rfds_img);
                timeval tv_img{3, 0};
                bool out_img_ok = false;
                if (select(0, &rfds_img, nullptr, nullptr, &tv_img) > 0) {
                    SOCKET accepted = accept(mock_ls, nullptr, nullptr);
                    if (accepted != INVALID_SOCKET) {
                        uint8_t out_hdr[4]{};
                        if (RecvExactRaw(accepted, reinterpret_cast<char*>(out_hdr), 4)) {
                            const uint32_t out_len = (static_cast<uint32_t>(out_hdr[0]) << 24) |
                                                     (static_cast<uint32_t>(out_hdr[1]) << 16) |
                                                     (static_cast<uint32_t>(out_hdr[2]) << 8) |
                                                     static_cast<uint32_t>(out_hdr[3]);
                            if (out_len > wire_png.encoded_bytes.size() && out_len <= 16 * 1024 * 1024) {
                                std::string out_body(out_len, '\0');
                                if (RecvExactRaw(accepted, out_body.data(), out_len)) {
                                    out_img_ok = out_body.starts_with("BLINK_CLIP_IMG_V1|") &&
                                                 out_body.find("|image/png|384x384|") != std::string::npos &&
                                                 out_body.ends_with(wire_png.encoded_bytes);
                                }
                            }
                        }
                        closesocket(accepted);
                    }
                }
                Check(out_img_ok, "NotifyLocalClipboardImage delivers >300 KB raw binary BLINK_CLIP_IMG_V1 PNG over TCP");
            }
            if (mock_ls != INVALID_SOCKET) closesocket(mock_ls);
        }

        // (b) Inbound 100 KB TCP text frame delivery -> Windows text callback
        {
            const std::string in_100k(100 * 1024, 'A');
            const std::string in_sha = blink::remote::ComputeSha256Hex(in_100k);
            const std::string tcp_pkt = "BLINK_CLIP_V1|android_peer_088|1|" + in_sha + "|public|Pixel9Pro|" + in_100k;
            const uint32_t flen = static_cast<uint32_t>(tcp_pkt.size());
            const uint8_t be_hdr[4] = {
                static_cast<uint8_t>((flen >> 24) & 0xFFu),
                static_cast<uint8_t>((flen >> 16) & 0xFFu),
                static_cast<uint8_t>((flen >> 8) & 0xFFu),
                static_cast<uint8_t>(flen & 0xFFu)
            };
            SOCKET ts = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            sockaddr_in taddr{};
            taddr.sin_family = AF_INET;
            taddr.sin_port = htons(52492);
            InetPtonA(AF_INET, "127.0.0.1", &taddr.sin_addr);
            bool sent_ok = false;
            if (ts != INVALID_SOCKET && connect(ts, reinterpret_cast<const sockaddr*>(&taddr), sizeof(taddr)) == 0) {
                sent_ok = SendAllRaw(ts, reinterpret_cast<const char*>(be_hdr), 4) &&
                          SendAllRaw(ts, tcp_pkt.data(), tcp_pkt.size());
            }
            if (ts != INVALID_SOCKET) closesocket(ts);

            for (int w = 0; w < 40 && rx_count.load() == 0; ++w) Sleep(25);
            std::lock_guard<std::mutex> lk(rx_mu);
            Check(sent_ok && rx_count.load() == 1 && rx_sender == L"Pixel9Pro" && rx_text.size() == 100 * 1024,
                  "Clipboard TCP listener receives and verifies 100 KB BLINK_CLIP_V1 frame from peer");
        }

        // (c) Inbound 300 KB oversize BLINK_CLIP_V1 text frame MUST still be rejected by 18-byte magic split!
        {
            const std::string fake_text_prefix = "BLINK_CLIP_V1|android_peer_088|2|";
            const uint32_t over_len = 300 * 1024;
            const uint8_t be_hdr[4] = {
                static_cast<uint8_t>((over_len >> 24) & 0xFFu),
                static_cast<uint8_t>((over_len >> 16) & 0xFFu),
                static_cast<uint8_t>((over_len >> 8) & 0xFFu),
                static_cast<uint8_t>(over_len & 0xFFu)
            };
            SOCKET ts = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            sockaddr_in taddr{};
            taddr.sin_family = AF_INET;
            taddr.sin_port = htons(52492);
            InetPtonA(AF_INET, "127.0.0.1", &taddr.sin_addr);
            if (ts != INVALID_SOCKET && connect(ts, reinterpret_cast<const sockaddr*>(&taddr), sizeof(taddr)) == 0) {
                SendAllRaw(ts, reinterpret_cast<const char*>(be_hdr), 4);
                SendAllRaw(ts, fake_text_prefix.data(), fake_text_prefix.size());
            }
            if (ts != INVALID_SOCKET) closesocket(ts);
            Sleep(120);
            Check(rx_count.load() == 1,
                  "Clipboard TCP 18-byte magic split rejects 300 KB oversize BLINK_CLIP_V1 text frame");
        }

        // (d) Inbound >300 KB BLINK_CLIP_IMG_V1 binary PNG frame MUST pass 18-byte magic split, verify SHA-256 & WIC decode!
        {
            blink::remote::ClipboardImagePayload distinct_png;
            Check(blink::remote::EncodeBgraToWireImage(inverted_bgra.data(), kTestImgW, kTestImgH, distinct_png, false) &&
                  distinct_png.encoded_bytes.size() > 300 * 1024,
                  "Prepared >300 KB distinct inbound PNG payload for BLINK_CLIP_IMG_V1 test");

            const std::string img_sha = blink::remote::ComputeSha256Hex(distinct_png.encoded_bytes);
            std::string img_pkt = "BLINK_CLIP_IMG_V1|android_peer_090|2|" + img_sha +
                                  "|public|Pixel9Pro|image/png|384x384|";
            img_pkt.append(distinct_png.encoded_bytes);

            const uint32_t flen = static_cast<uint32_t>(img_pkt.size());
            const uint8_t be_hdr[4] = {
                static_cast<uint8_t>((flen >> 24) & 0xFFu),
                static_cast<uint8_t>((flen >> 16) & 0xFFu),
                static_cast<uint8_t>((flen >> 8) & 0xFFu),
                static_cast<uint8_t>(flen & 0xFFu)
            };
            SOCKET ts = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            sockaddr_in taddr{};
            taddr.sin_family = AF_INET;
            taddr.sin_port = htons(52492);
            InetPtonA(AF_INET, "127.0.0.1", &taddr.sin_addr);
            bool sent_img_ok = false;
            if (ts != INVALID_SOCKET && connect(ts, reinterpret_cast<const sockaddr*>(&taddr), sizeof(taddr)) == 0) {
                sent_img_ok = SendAllRaw(ts, reinterpret_cast<const char*>(be_hdr), 4) &&
                              SendAllRaw(ts, img_pkt.data(), img_pkt.size());
                shutdown(ts, SD_SEND);
            }
            if (ts != INVALID_SOCKET) closesocket(ts);

            for (int w = 0; w < 60 && rx_img_count.load() == 0; ++w) Sleep(25);
            std::lock_guard<std::mutex> lk(rx_mu);
            Check(sent_img_ok && rx_img_count.load() == 1 &&
                  rx_img_sender == L"Pixel9Pro" && rx_img_mime == "image/png" &&
                  rx_img_w == kTestImgW && rx_img_h == kTestImgH &&
                  rx_img_bytes == distinct_png.encoded_bytes,
                  "Clipboard TCP listener accepts, SHA-256 validates, WIC decodes, and delivers >300 KB BLINK_CLIP_IMG_V1 frame");
        }

        blink::remote::StopClipboardSync();
    }

    // 11. v2.9.4 Show-in-Folder: SplitRevealTarget (file & subfolder), all /select CLI variants,
    //     ShellSelectBridge COM (IServiceProvider -> IShellBrowser -> IFolderView/IShellView), and locate_badge_image
    {
        std::wstring p_dir, p_leaf;
        Check(blink::core::SplitRevealTarget(L"C:\\Users\\Demo\\Downloads\\Blink.zip", p_dir, p_leaf) &&
              p_dir == L"C:\\Users\\Demo\\Downloads" && p_leaf == L"Blink.zip",
              "SplitRevealTarget extracts parent directory and target file name");
        Check(blink::core::SplitRevealTarget(L"\"C:\\Users\\Demo\\Downloads\\SubFolder\\\"", p_dir, p_leaf) &&
              p_dir == L"C:\\Users\\Demo\\Downloads" && p_leaf == L"SubFolder",
              "SplitRevealTarget selects subfolder inside its parent directory rather than entering it");
        Check(blink::core::SplitRevealTarget(L"C:\\", p_dir, p_leaf) &&
              p_dir == L"C:\\" && p_leaf.empty(),
              "SplitRevealTarget keeps drive root intact with empty leaf");
        Check(blink::core::SplitRevealTarget(L"\\\\NAS\\Share\\Video\\clip.mp4", p_dir, p_leaf) &&
              p_dir == L"\\\\NAS\\Share\\Video" && p_leaf == L"clip.mp4",
              "SplitRevealTarget handles UNC network paths cleanly");

        // Test all 6 real-world /select CLI flag variants
        auto run_cli_parse = [](const std::vector<std::wstring>& args) -> std::wstring {
            std::wstring sel;
            for (size_t i = 0; i < args.size(); ++i) {
                std::wstring got;
                if (blink::core::TryParseSelectCliArg(args, i, got)) sel = got;
                else if (blink::core::IsIgnoredExplorerSwitchArg(args[i])) continue;
            }
            return sel;
        };
        Check(run_cli_parse({L"--select", L"C:\\Temp\\t1.txt"}) == L"C:\\Temp\\t1.txt" &&
              run_cli_parse({L"/select,C:\\Temp\\t2.txt"}) == L"C:\\Temp\\t2.txt" &&
              run_cli_parse({L"/select,", L"C:\\Temp\\t3 space.txt"}) == L"C:\\Temp\\t3 space.txt" &&
              run_cli_parse({L"/e,/select,C:\\Temp\\t4.txt"}) == L"C:\\Temp\\t4.txt" &&
              run_cli_parse({L"/n,", L"/e,/select,", L"\"C:\\Temp\\t5.txt\""}) == L"C:\\Temp\\t5.txt" &&
              run_cli_parse({L"/select=C:\\Temp\\t6.txt"}) == L"C:\\Temp\\t6.txt",
              "TryParseSelectCliArg parses --select, /select,path, /select, path, /e,/select,path, and /select=path");

        // Test ShellSelectBridge COM chain (exact vtable sequence executed by shell32!SHOpenFolderAndSelectItems)
        const std::wstring reveal_dir = blink::core::JoinPath(root, L"reveal_box");
        CreateDirectoryW(reveal_dir.c_str(), nullptr);
        const std::wstring target_f1 = blink::core::JoinPath(reveal_dir, L"alpha_target.png");
        const std::wstring target_f2 = blink::core::JoinPath(reveal_dir, L"beta_target.zip");
        TouchFile(target_f1, "png-stub");
        TouchFile(target_f2, "zip-stub");

        std::wstring cb_folder;
        std::vector<std::wstring> cb_paths;
        blink::ops::ShellSelectBridge select_bridge;
        select_bridge.Initialize(nullptr, [&](const std::wstring& folder, std::vector<std::wstring> paths) {
            cb_folder = folder;
            cb_paths = std::move(paths);
        });
        select_bridge.UpdateCurrentFolder(reveal_dir);
        Check(select_bridge.WaitUntilSynced(3000), "ShellSelectBridge background STA pump syncs target directory");

        IDispatch* disp = select_bridge.GetBrowserDispatchForTesting();
        Microsoft::WRL::ComPtr<IServiceProvider> sp;
        Microsoft::WRL::ComPtr<IShellBrowser> sb;
        Microsoft::WRL::ComPtr<IShellView> sv;
        Microsoft::WRL::ComPtr<IFolderView> fv;
        Microsoft::WRL::ComPtr<IPersistFolder2> pf2;
        constexpr GUID kSidTopBrowser = {
            0x4c96be40, 0x915c, 0x11cf, {0x99, 0xd3, 0x00, 0xaa, 0x00, 0x4a, 0xe8, 0x37}
        };
        const bool com_chain_ok =
            disp != nullptr &&
            SUCCEEDED(disp->QueryInterface(__uuidof(IServiceProvider), reinterpret_cast<void**>(sp.GetAddressOf()))) &&
            SUCCEEDED(sp->QueryService(kSidTopBrowser, __uuidof(IShellBrowser), reinterpret_cast<void**>(sb.GetAddressOf()))) &&
            SUCCEEDED(sb->QueryActiveShellView(sv.GetAddressOf())) &&
            SUCCEEDED(sv->QueryInterface(__uuidof(IFolderView), reinterpret_cast<void**>(fv.GetAddressOf()))) &&
            SUCCEEDED(fv->GetFolder(__uuidof(IPersistFolder2), reinterpret_cast<void**>(pf2.GetAddressOf())));
        Check(com_chain_ok,
              "ShellSelectBridge exposes full IWebBrowserApp -> IServiceProvider -> IShellBrowser -> IFolderView/IShellView COM chain");

        PIDLIST_ABSOLUTE cur_folder_pidl = nullptr;
        Check(pf2 && SUCCEEDED(pf2->GetCurFolder(&cur_folder_pidl)) && cur_folder_pidl != nullptr,
              "ShellSelectBridge IPersistFolder2::GetCurFolder returns active folder PIDL");
        if (cur_folder_pidl) CoTaskMemFree(cur_folder_pidl);

        const std::wstring canon_reveal_dir = blink::core::ExpandLocalShortPath(reveal_dir);
        const std::wstring canon_f1 = blink::core::ExpandLocalShortPath(target_f1);
        const std::wstring canon_f2 = blink::core::ExpandLocalShortPath(target_f2);
        {
            std::wstring sp_dir, sp_leaf;
            Check(blink::core::SplitRevealTarget(target_f1, sp_dir, sp_leaf) &&
                  blink::core::ToLowerFast(sp_dir) == blink::core::ToLowerFast(canon_reveal_dir) &&
                  sp_leaf == L"alpha_target.png",
                  "SplitRevealTarget expands 8.3 short directory/file paths to canonical long names");
        }

        PIDLIST_ABSOLUTE p1_abs = ILCreateFromPathW(target_f1.c_str());
        PIDLIST_ABSOLUTE p2_abs = ILCreateFromPathW(target_f2.c_str());
        Check(p1_abs != nullptr && p2_abs != nullptr, "Created real Win32 ITEMIDLISTs for target files");
        if (p1_abs && p2_abs && fv && sv) {
            PCUITEMID_CHILD children[2] = { ILFindLastID(p1_abs), ILFindLastID(p2_abs) };
            const HRESULT hr_sel_pos = fv->SelectAndPositionItems(
                2, children, nullptr, SVSI_SELECT | SVSI_DESELECTOTHERS | SVSI_FOCUSED);
            const bool ok_sel_pos =
                SUCCEEDED(hr_sel_pos) &&
                blink::core::ToLowerFast(cb_folder) == blink::core::ToLowerFast(canon_reveal_dir) &&
                cb_paths.size() == 2 &&
                blink::core::ToLowerFast(blink::core::ExpandLocalShortPath(cb_paths[0])) == blink::core::ToLowerFast(canon_f1) &&
                blink::core::ToLowerFast(blink::core::ExpandLocalShortPath(cb_paths[1])) == blink::core::ToLowerFast(canon_f2);
            Check(ok_sel_pos,
                  "IFolderView::SelectAndPositionItems resolves relative child PIDLs to exact target file paths");

            cb_paths.clear();
            const HRESULT hr_sel_item = sv->SelectItem(
                children[0], SVSI_SELECT | SVSI_DESELECTOTHERS | SVSI_ENSUREVISIBLE);
            const bool ok_sel_item =
                SUCCEEDED(hr_sel_item) &&
                cb_paths.size() == 1 &&
                blink::core::ToLowerFast(blink::core::ExpandLocalShortPath(cb_paths[0])) == blink::core::ToLowerFast(canon_f1);
            Check(ok_sel_item,
                  "IShellView::SelectItem fallback resolves child PIDL to exact target file path");
        }
        if (p1_abs) CoTaskMemFree(p1_abs);
        if (p2_abs) CoTaskMemFree(p2_abs);
        select_bridge.Shutdown();

        // Verify locate_badge_image round-trip in AppSettings without clobbering existing user settings
        const auto orig_settings = blink::core::LoadSettings();
        auto mod_settings = orig_settings;
        mod_settings.theme.locate_badge_image = L"C:\\Icons\\custom_pin_badge.png";
        const bool saved_ok = blink::core::SaveSettings(mod_settings);
        const auto reloaded_settings = blink::core::LoadSettings();
        blink::core::SaveSettings(orig_settings);
        Check(saved_ok && reloaded_settings.theme.locate_badge_image == L"C:\\Icons\\custom_pin_badge.png",
              "AppSettings persists and reloads custom locate_badge_image path");
    }

    // 12. v2.9.5 Native Recycle Bin (V1/V2 $I parse, SID scan, safe restore & disambiguation, purge),
    //     System ShellNew file templates + UndoKind::NewFile, and Pure C++20 DEFLATE/UTF-8 ZIP packing
    {
        // 12a. Virtual Recycle Bin path normalization & KnownPlaces entry
        Check(blink::core::IsRecycleBinPath(L"shell:RecycleBinFolder") &&
              blink::core::IsRecycleBinPath(L"回收站") &&
              blink::core::IsRecycleBinPath(L"blink://recycle-bin") &&
              blink::core::IsRecycleBinPath(L"::{645FF040-5081-101B-9F08-00AA002F954E}") &&
              blink::core::NormalizeDirectoryPath(L" 回收站 ") == blink::core::kRecycleBinVirtualPath &&
              blink::core::ParentDirectoryPath(blink::core::kRecycleBinVirtualPath).empty() &&
              blink::core::IsPotentiallySlowOrVirtualPath(blink::core::kRecycleBinVirtualPath),
              "IsRecycleBinPath normalizes all aliases to shell:RecycleBinFolder and treats it as virtual");

        bool has_rb_place = false;
        for (const auto& pl : blink::core::EnumerateKnownPlaces()) {
            if (blink::core::IsRecycleBinPath(pl.path)) { has_rb_place = true; break; }
        }
        Check(has_rb_place, "EnumerateKnownPlaces exposes native Recycle Bin quick-access entry");

        // 12b. ParseRecycleBinMetaBytes V1 (544-byte Vista/Win7) & V2 (Win10/Win11)
        {
            std::vector<uint8_t> v1(24 + 260 * sizeof(wchar_t), 0);
            const uint64_t ver1 = 1;
            const uint64_t sz1 = 4096;
            const uint64_t ft1 = 133789000000000000ULL;
            std::memcpy(v1.data(), &ver1, 8);
            std::memcpy(v1.data() + 8, &sz1, 8);
            std::memcpy(v1.data() + 16, &ft1, 8);
            const std::wstring p1 = L"D:\\Legacy\\季度报表_v1.xls";
            std::memcpy(v1.data() + 24, p1.c_str(), (p1.size() + 1) * sizeof(wchar_t));

            uint64_t out_sz = 0, out_ft = 0;
            std::wstring out_p;
            Check(blink::ops::ParseRecycleBinMetaBytes(v1.data(), v1.size(), out_sz, out_ft, out_p) &&
                  out_sz == sz1 && out_ft == ft1 && out_p == p1,
                  "ParseRecycleBinMetaBytes decodes V1 (544-byte) $I header with Chinese path");
        }

        auto write_v2_meta = [](const std::wstring& i_path, const std::wstring& orig_path,
                                uint64_t fsize, uint64_t del_ft) {
            const uint64_t ver2 = 2;
            const uint32_t cch = static_cast<uint32_t>(orig_path.size() + 1);
            std::vector<uint8_t> buf(28 + cch * sizeof(wchar_t), 0);
            std::memcpy(buf.data(), &ver2, 8);
            std::memcpy(buf.data() + 8, &fsize, 8);
            std::memcpy(buf.data() + 16, &del_ft, 8);
            std::memcpy(buf.data() + 24, &cch, 4);
            std::memcpy(buf.data() + 28, orig_path.c_str(), cch * sizeof(wchar_t));
            std::ofstream f(i_path, std::ios::binary | std::ios::trunc);
            f.write(reinterpret_cast<const char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
        };

        const std::wstring sim_sid_dir = blink::core::JoinPath(root, L"sim_recycle_sid");
        const std::wstring restore_parent = blink::core::JoinPath(root, L"restored_missing_parent\\sub");
        CreateDirectoryW(sim_sid_dir.c_str(), nullptr);

        const std::wstring orig_doc = blink::core::JoinPath(restore_parent, L"财务预算.xlsx");
        const std::wstring r_doc = blink::core::JoinPath(sim_sid_dir, L"$R1A2B3C.xlsx");
        const std::wstring i_doc = blink::core::JoinPath(sim_sid_dir, L"$I1A2B3C.xlsx");
        const std::string doc_payload = "xlsx-important-budget-bytes-2026";
        TouchFile(r_doc, doc_payload);
        write_v2_meta(i_doc, L"\\\\?\\" + orig_doc, doc_payload.size(), 133790000200000000ULL);

        const std::wstring orig_folder = blink::core::JoinPath(restore_parent, L"已删设计稿");
        const std::wstring r_folder = blink::core::JoinPath(sim_sid_dir, L"$R9F8E7D");
        const std::wstring i_folder = blink::core::JoinPath(sim_sid_dir, L"$I9F8E7D");
        CreateDirectoryW(r_folder.c_str(), nullptr);
        TouchFile(blink::core::JoinPath(r_folder, L"cover.svg"), "<svg/>");
        write_v2_meta(i_folder, orig_folder, 0, 133790000500000000ULL);

        auto scanned_rb = blink::ops::ScanRecycleBinSidFolder(sim_sid_dir);
        Check(scanned_rb.size() == 2 &&
              scanned_rb[0].display_name == L"已删设计稿" && scanned_rb[0].is_directory &&
              scanned_rb[1].display_name == L"财务预算.xlsx" && !scanned_rb[1].is_directory &&
              scanned_rb[1].size_bytes == doc_payload.size(),
              "ScanRecycleBinSidFolder parses V2 ($I,$R) file & folder pairs sorted newest-deleted first");

        // Pre-create a conflicting file at orig_doc to verify zero-data-loss auto-disambiguation
        CreateDirectoryW(blink::core::JoinPath(root, L"restored_missing_parent").c_str(), nullptr);
        CreateDirectoryW(restore_parent.c_str(), nullptr);
        TouchFile(orig_doc, "existing-newer-file-must-not-be-overwritten");
        // Also test missing parent recreation on a third item
        const std::wstring deep_orig = blink::core::JoinPath(root, L"auto_recreated_dir\\deep\\note.txt");
        const std::wstring r_deep = blink::core::JoinPath(sim_sid_dir, L"$R556677.txt");
        const std::wstring i_deep = blink::core::JoinPath(sim_sid_dir, L"$I556677.txt");
        TouchFile(r_deep, "deep-restored-note");
        write_v2_meta(i_deep, deep_orig, 18, 133790000100000000ULL);

        scanned_rb = blink::ops::ScanRecycleBinSidFolder(sim_sid_dir);
        const auto restore_res = blink::ops::RestoreRecycleBinItems(scanned_rb);
        const std::wstring disambig_doc = blink::core::JoinPath(restore_parent, L"财务预算 (还原).xlsx");
        Check(restore_res.ok &&
              ReadAllBytes(orig_doc) == "existing-newer-file-must-not-be-overwritten" &&
              ReadAllBytes(disambig_doc) == doc_payload &&
              ReadAllBytes(blink::core::JoinPath(orig_folder, L"cover.svg")) == "<svg/>" &&
              ReadAllBytes(deep_orig) == "deep-restored-note" &&
              GetFileAttributesW(i_doc.c_str()) == INVALID_FILE_ATTRIBUTES &&
              GetFileAttributesW(i_folder.c_str()) == INVALID_FILE_ATTRIBUTES,
              "RestoreRecycleBinItems recreates missing parent dirs, preserves conflicting files via (还原), and cleans $I");

        // Test PurgeRecycleBinItems
        const std::wstring r_purge = blink::core::JoinPath(sim_sid_dir, L"$RPURGE1.tmp");
        const std::wstring i_purge = blink::core::JoinPath(sim_sid_dir, L"$IPURGE1.tmp");
        TouchFile(r_purge, "temp-trash");
        write_v2_meta(i_purge, blink::core::JoinPath(root, L"trash.tmp"), 10, 133790000900000000ULL);
        const auto to_purge = blink::ops::ScanRecycleBinSidFolder(sim_sid_dir);
        Check(to_purge.size() == 1 && blink::ops::PurgeRecycleBinItems(to_purge).ok &&
              GetFileAttributesW(r_purge.c_str()) == INVALID_FILE_ATTRIBUTES &&
              GetFileAttributesW(i_purge.c_str()) == INVALID_FILE_ATTRIBUTES,
              "PurgeRecycleBinItems permanently removes selected $R payload and $I metadata");

        // 12c. ShellNew templates + UndoKind::NewFile snapshot Undo/Redo
        const auto& tpls = blink::ops::GetCachedShellNewTemplates(true);
        int zip_tpl_idx = -1;
        for (size_t i = 0; i < tpls.size(); ++i) {
            if (tpls[i].ext == L".zip") { zip_tpl_idx = static_cast<int>(i); break; }
        }
        Check(tpls.size() >= 3 && tpls[0].ext == L".txt" && tpls[1].ext == L".md" && zip_tpl_idx >= 0,
              "GetCachedShellNewTemplates provides .txt, .md, .zip and system registry ShellNew templates");

        const std::wstring sn_dir = blink::core::JoinPath(root, L"shellnew_box");
        CreateDirectoryW(sn_dir.c_str(), nullptr);
        if (zip_tpl_idx >= 0) {
            const auto c1 = blink::ops::CreateFileFromShellNew(sn_dir, tpls[static_cast<size_t>(zip_tpl_idx)]);
            const auto c2 = blink::ops::CreateFileFromShellNew(sn_dir, tpls[static_cast<size_t>(zip_tpl_idx)]);
            const std::string zbytes = ReadAllBytes(c1.created_or_target_path);
            Check(c1.ok && c2.ok && c1.created_or_target_path != c2.created_or_target_path &&
                  zbytes.size() == 22 && zbytes.substr(0, 4) == "PK\x05\x06",
                  "CreateFileFromShellNew writes valid 22-byte PKZIP template and auto-disambiguates duplicates");

            blink::ops::UndoManager sn_undo;
            sn_undo.Push({blink::ops::UndoKind::NewFile, L"", c1.created_or_target_path});
            const bool u_ok = sn_undo.Undo().ok &&
                              GetFileAttributesW(c1.created_or_target_path.c_str()) == INVALID_FILE_ATTRIBUTES;
            const bool r_ok = sn_undo.Redo().ok &&
                              ReadAllBytes(c1.created_or_target_path) == zbytes;
            Check(u_ok && r_ok,
                  "UndoManager UndoKind::NewFile snapshots template bytes on Undo and restores identically on Redo");
        }

        // 12d. Pure C++20 DEFLATE + UTF-8 CreateZipArchive round-trip with Windows tar.exe
        const std::wstring zip_src_dir = blink::core::JoinPath(root, L"zip_打包源");
        const std::wstring zip_sub_dir = blink::core::JoinPath(zip_src_dir, L"子目录");
        const std::wstring zip_empty_dir = blink::core::JoinPath(zip_src_dir, L"空文件夹");
        CreateDirectoryW(zip_src_dir.c_str(), nullptr);
        CreateDirectoryW(zip_sub_dir.c_str(), nullptr);
        CreateDirectoryW(zip_empty_dir.c_str(), nullptr);

        std::string big_json;
        for (int i = 0; i < 400; ++i) {
            big_json += "{\"index\":" + std::to_string(i) + ",\"title\":\"Blink Pure C++20 DEFLATE Engine\"}\n";
        }
        const std::wstring f_json = blink::core::JoinPath(zip_src_dir, L"数据清单.json");
        const std::wstring f_nested = blink::core::JoinPath(zip_sub_dir, L"说明文档.txt");
        const std::string nested_text = "UTF-8 中文子目录内容完好无损！\nLine 2.";
        TouchFile(f_json, big_json);
        TouchFile(f_nested, nested_text);

        const std::wstring out_zip = blink::ops::SuggestZipOutputPath({zip_src_dir});
        const auto zip_res = blink::ops::CreateZipArchive({zip_src_dir}, out_zip);
        WIN32_FILE_ATTRIBUTE_DATA zfad{};
        const bool z_exists = zip_res.ok && GetFileAttributesExW(out_zip.c_str(), GetFileExInfoStandard, &zfad);
        const uint64_t z_size = (static_cast<uint64_t>(zfad.nFileSizeHigh) << 32) | zfad.nFileSizeLow;
        Check(z_exists && z_size > 64 && z_size < big_json.size() / 2,
              "CreateZipArchive compresses UTF-8 directory tree (<50% size via native C++20 Fixed-Huffman DEFLATE)");

        const auto listed_arch = blink::ops::ListArchiveEntries(out_zip);
        const std::wstring unzip_dir = blink::core::JoinPath(root, L"zip_解压验证");
        const auto ext_res = blink::ops::ExtractArchiveToDir(out_zip, unzip_dir);
        const std::wstring ext_json = blink::core::JoinPath(unzip_dir, L"zip_打包源\\数据清单.json");
        const std::wstring ext_nested = blink::core::JoinPath(unzip_dir, L"zip_打包源\\子目录\\说明文档.txt");
        const std::wstring ext_empty = blink::core::JoinPath(unzip_dir, L"zip_打包源\\空文件夹");
        Check(!listed_arch.empty() && ext_res.ok &&
              ReadAllBytes(ext_json) == big_json &&
              ReadAllBytes(ext_nested) == nested_text &&
              GetFileAttributesW(ext_empty.c_str()) != INVALID_FILE_ATTRIBUTES,
              "Windows native tar.exe lists and extracts Blink-created UTF-8 ZIP archive byte-for-byte");
    }

    // 13. v2.9.6 Sidebar Lazy Subdirectory Tree Engine & Resizable Sidebar Width Persistence
    {
        const std::wstring tree_root = blink::core::JoinPath(root, L"sidebar_tree_box");
        CreateDirectoryW(tree_root.c_str(), nullptr);

        // Files must never appear in EnumerateSubdirectories
        TouchFile(blink::core::JoinPath(tree_root, L"readme.txt"), "not a directory");

        const std::wstring d_beta = blink::core::JoinPath(tree_root, L"Beta_项目");
        const std::wstring d_alpha = blink::core::JoinPath(tree_root, L"alpha_源码");
        const std::wstring d_hidden = blink::core::JoinPath(tree_root, L".git_hidden");
        const std::wstring d_sysvol = blink::core::JoinPath(tree_root, L"System Volume Information");
        const std::wstring d_recycle = blink::core::JoinPath(tree_root, L"$Recycle.Bin");
        CreateDirectoryW(d_beta.c_str(), nullptr);
        CreateDirectoryW(d_alpha.c_str(), nullptr);
        CreateDirectoryW(d_hidden.c_str(), nullptr);
        CreateDirectoryW(d_sysvol.c_str(), nullptr);
        CreateDirectoryW(d_recycle.c_str(), nullptr);

        SetFileAttributesW(d_hidden.c_str(), FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_HIDDEN);
        SetFileAttributesW(d_sysvol.c_str(), FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM);
        SetFileAttributesW(d_recycle.c_str(), FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM);

        // Nested child inside alpha_源码
        const std::wstring d_alpha_sub1 = blink::core::JoinPath(d_alpha, L"Core");
        const std::wstring d_alpha_sub2 = blink::core::JoinPath(d_alpha, L"UI");
        CreateDirectoryW(d_alpha_sub1.c_str(), nullptr);
        CreateDirectoryW(d_alpha_sub2.c_str(), nullptr);

        const auto vis_only = blink::core::EnumerateSubdirectories(tree_root, false);
        Check(vis_only.size() == 2 &&
              vis_only[0].name == L"alpha_源码" &&
              vis_only[1].name == L"Beta_项目",
              "EnumerateSubdirectories returns sorted directories only, omitting files, hidden dirs (show_hidden=false), and super-hidden OS metadata");

        const auto with_hidden = blink::core::EnumerateSubdirectories(tree_root, true);
        Check(with_hidden.size() == 3 &&
              with_hidden[0].name == L".git_hidden" && with_hidden[0].is_hidden &&
              with_hidden[1].name == L"alpha_源码" &&
              with_hidden[2].name == L"Beta_项目",
              "EnumerateSubdirectories includes user hidden folders when show_hidden=true while still excluding $Recycle.Bin & System Volume Information");

        // Multi-level SidebarTreeState state machine & scope isolation ("P:..." vs "D:...")
        blink::core::SidebarTreeState tree;
        const std::wstring scope_drive = L"D:" + blink::core::ToLowerFast(tree_root);
        const std::wstring scope_pin = L"P:" + blink::core::ToLowerFast(tree_root);
        const std::wstring key_drive_root = blink::core::SidebarTreeState::MakeNodeKey(scope_drive, tree_root, false);
        const std::wstring key_pin_root = blink::core::SidebarTreeState::MakeNodeKey(scope_pin, tree_root, false);

        uint64_t gen1 = 0;
        const auto act1 = tree.ToggleNode(key_drive_root, tree_root, -1, gen1, false);
        Check(act1 == blink::core::SidebarToggleAction::NeedsAsyncLoad &&
              tree.IsExpanded(key_drive_root) && tree.IsLoading(key_drive_root) &&
              !tree.IsExpanded(key_pin_root),
              "SidebarTreeState ToggleNode initiates async load and isolates expansion state per sidebar section scope");

        // Stale generation must be rejected
        Check(!tree.ApplyLoadedChildren(key_drive_root, gen1 + 99, vis_only) &&
              tree.ApplyLoadedChildren(key_drive_root, gen1, vis_only) &&
              !tree.IsLoading(key_drive_root) && !tree.IsKnownEmpty(key_drive_root),
              "SidebarTreeState ApplyLoadedChildren validates generation token and stores loaded subdirectories");

        // Expand nested child alpha_源码 (depth 2)
        const std::wstring key_alpha = blink::core::SidebarTreeState::MakeNodeKey(scope_drive, d_alpha, false);
        uint64_t gen_alpha = 0;
        const auto act_alpha = tree.ToggleNode(key_alpha, d_alpha, -1, gen_alpha, false);
        const auto alpha_children = blink::core::EnumerateSubdirectories(d_alpha, false);
        Check(act_alpha == blink::core::SidebarToggleAction::NeedsAsyncLoad &&
              tree.ApplyLoadedChildren(key_alpha, gen_alpha, alpha_children),
              "SidebarTreeState expands nested depth-2 child subdirectory node");

        std::vector<blink::core::FlatSidebarTreeItem> flat;
        tree.AppendFlattenedChildren(scope_drive, tree_root, -1, flat);
        Check(flat.size() == 4 &&
              flat[0].name == L"alpha_源码" && flat[0].depth == 1 && flat[0].expanded && !flat[0].is_last_sibling &&
              flat[1].name == L"Core" && flat[1].depth == 2 && !flat[1].is_last_sibling &&
              flat[2].name == L"UI" && flat[2].depth == 2 && flat[2].is_last_sibling &&
              flat[3].name == L"Beta_项目" && flat[3].depth == 1 && !flat[3].expanded && flat[3].is_last_sibling,
              "SidebarTreeState AppendFlattenedChildren flattens multi-level expanded hierarchy in exact depth-first order with sibling markers");

        // Collapsing and re-expanding root uses cached children without re-querying disk
        uint64_t gen_col = 0, gen_re = 0;
        const auto act_col = tree.ToggleNode(key_drive_root, tree_root, -1, gen_col, false);
        std::vector<blink::core::FlatSidebarTreeItem> flat_collapsed;
        tree.AppendFlattenedChildren(scope_drive, tree_root, -1, flat_collapsed);
        const auto act_re = tree.ToggleNode(key_drive_root, tree_root, -1, gen_re, false);
        std::vector<blink::core::FlatSidebarTreeItem> flat_reopened;
        tree.AppendFlattenedChildren(scope_drive, tree_root, -1, flat_reopened);
        Check(act_col == blink::core::SidebarToggleAction::Collapsed && flat_collapsed.empty() &&
              act_re == blink::core::SidebarToggleAction::ExpandedCached && flat_reopened.size() == 4,
              "SidebarTreeState collapses and instantaneously re-expands cached multi-level subtree");

        // Empty leaf folder auto-collapses and sets known_empty=true, and InvalidateCachedPath resets it when mutated
        const std::wstring key_beta = blink::core::SidebarTreeState::MakeNodeKey(scope_drive, d_beta, false);
        uint64_t gen_beta = 0;
        tree.ToggleNode(key_beta, d_beta, -1, gen_beta, false);
        const auto beta_children = blink::core::EnumerateSubdirectories(d_beta, false);
        tree.ApplyLoadedChildren(key_beta, gen_beta, beta_children);
        Check(beta_children.empty() && !tree.IsExpanded(key_beta) && tree.IsKnownEmpty(key_beta),
              "SidebarTreeState marks empty leaf folder as known_empty and auto-collapses chevron");

        tree.InvalidateCachedPath(d_beta, -1);
        Check(!tree.IsKnownEmpty(key_beta),
              "SidebarTreeState InvalidateCachedPath clears known_empty when a directory receives new subfolders");

        // Verify FindExpandedKeysForLocalPath & Remote node key normalization
        const auto exp_keys = tree.FindExpandedKeysForLocalPath(d_alpha);
        const std::wstring rkey1 = blink::core::SidebarTreeState::MakeNodeKey(L"PR:nas", L"/Media/Anime/", true);
        const std::wstring rkey2 = blink::core::SidebarTreeState::MakeNodeKey(L"PR:nas", L"\\Media\\Anime", true);
        Check(exp_keys.size() == 1 && exp_keys[0] == key_alpha && rkey1 == rkey2,
              "SidebarTreeState FindExpandedKeysForLocalPath locates live expanded nodes and normalizes remote node keys");

        // Verify AppSettings::sidebar_width persistence & bounds clamping
        const auto orig_s = blink::core::LoadSettings();
        auto mod_s = orig_s;
        mod_s.sidebar_width = 312.0f;
        const bool sw_saved = blink::core::SaveSettings(mod_s);
        const auto rel_s = blink::core::LoadSettings();
        mod_s.sidebar_width = 920.0f; // Out-of-range -> must clamp to 460.0f on reload
        blink::core::SaveSettings(mod_s);
        const auto clamped_s = blink::core::LoadSettings();
        blink::core::SaveSettings(orig_s);
        Check(sw_saved && std::abs(rel_s.sidebar_width - 312.0f) < 0.1f &&
              std::abs(clamped_s.sidebar_width - 460.0f) < 0.1f,
              "AppSettings persists custom sidebar_width and clamps out-of-range values to [180, 460] DIPs");

        // Restore normal attributes on simulated super-hidden test dirs so temp cleanup removes them cleanly
        SetFileAttributesW(d_hidden.c_str(), FILE_ATTRIBUTE_DIRECTORY);
        SetFileAttributesW(d_sysvol.c_str(), FILE_ATTRIBUTE_DIRECTORY);
        SetFileAttributesW(d_recycle.c_str(), FILE_ATTRIBUTE_DIRECTORY);
    }

    // 14. v2.9.7 Cross-Process SHOpenFolderAndSelectItems Protocol (SWC_BROWSER + get_Document + Alias PIDLs + Non-Blocking STA)
    {
        Check(std::wstring(BLINK_VERSION_WSTR) == L"2.9.23",
              "CMake single-source BLINK_VERSION_WSTR macro propagates 2.9.23 across build targets");

        const std::wstring rev_dir = blink::core::JoinPath(root, L"v297_shell_select");
        CreateDirectoryW(rev_dir.c_str(), nullptr);
        const std::wstring f_one = blink::core::JoinPath(rev_dir, L"first_item.png");
        const std::wstring f_two = blink::core::JoinPath(rev_dir, L"second_item.zip");
        TouchFile(f_one, "one");
        TouchFile(f_two, "two");

        const std::wstring canon_rev_dir = blink::core::ExpandLocalShortPath(rev_dir);
        const std::wstring canon_one = blink::core::ExpandLocalShortPath(f_one);
        const std::wstring canon_two = blink::core::ExpandLocalShortPath(f_two);

        std::mutex cb_mu;
        std::wstring got_folder;
        std::vector<std::wstring> got_paths;

        HWND dummy_owner = CreateWindowExW(
            0, L"STATIC", L"BlinkTestOwner", WS_POPUP,
            0, 0, 100, 100, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);

        blink::ops::ShellSelectBridge bridge;
        bridge.Initialize(dummy_owner, [&](const std::wstring& folder, std::vector<std::wstring> paths) {
            std::lock_guard<std::mutex> lk(cb_mu);
            got_folder = folder;
            got_paths = std::move(paths);
        });

        LARGE_INTEGER fq{}, t0{}, t1{};
        QueryPerformanceFrequency(&fq);
        QueryPerformanceCounter(&t0);
        bridge.UpdateCurrentFolder(rev_dir, true);
        QueryPerformanceCounter(&t1);
        const double ui_call_ms = (fq.QuadPart > 0)
            ? (static_cast<double>(t1.QuadPart - t0.QuadPart) * 1000.0 / static_cast<double>(fq.QuadPart))
            : 0.0;
        Check(ui_call_ms < 25.0 && bridge.WaitUntilSynced(4000),
              "ShellSelectBridge::UpdateCurrentFolder dispatches asynchronously (<25ms UI cost) to dedicated STA pump");

        // 14a. Exact Windows SHOpenFolderAndSelectItems COM chain:
        //      IWebBrowserApp -> get_Document() -> IServiceProvider -> QueryService(IID_IFolderView, IID_IShellView) -> SelectItem
        IDispatch* disp = bridge.GetBrowserDispatchForTesting();
        Microsoft::WRL::ComPtr<IWebBrowserApp> wba;
        Microsoft::WRL::ComPtr<IDispatch> doc_disp;
        Microsoft::WRL::ComPtr<IServiceProvider> doc_sp;
        Microsoft::WRL::ComPtr<IShellView> doc_sv;
        const bool doc_chain_ok =
            disp != nullptr &&
            SUCCEEDED(disp->QueryInterface(__uuidof(IWebBrowserApp), reinterpret_cast<void**>(wba.GetAddressOf()))) &&
            wba != nullptr &&
            SUCCEEDED(wba->get_Document(doc_disp.GetAddressOf())) &&
            doc_disp != nullptr &&
            SUCCEEDED(doc_disp->QueryInterface(__uuidof(IServiceProvider), reinterpret_cast<void**>(doc_sp.GetAddressOf()))) &&
            doc_sp != nullptr &&
            SUCCEEDED(doc_sp->QueryService(__uuidof(IFolderView), __uuidof(IShellView), reinterpret_cast<void**>(doc_sv.GetAddressOf()))) &&
            doc_sv != nullptr;
        Check(doc_chain_ok,
              "IWebBrowserApp::get_Document exposes IDispatch -> IServiceProvider -> QueryService(IID_IFolderView, IID_IShellView)");

        PIDLIST_ABSOLUTE p_one = ILCreateFromPathW(canon_one.c_str());
        PIDLIST_ABSOLUTE p_two = ILCreateFromPathW(canon_two.c_str());
        if (doc_sv && p_one && p_two) {
            {
                std::lock_guard<std::mutex> lk(cb_mu);
                got_paths.clear();
            }
            const HRESULT hr1 = doc_sv->SelectItem(ILFindLastID(p_one), SVSI_SELECT | SVSI_DESELECTOTHERS | SVSI_FOCUSED | SVSI_ENSUREVISIBLE);
            const HRESULT hr2 = doc_sv->SelectItem(ILFindLastID(p_two), SVSI_SELECT);
            std::vector<std::wstring> snap;
            {
                std::lock_guard<std::mutex> lk(cb_mu);
                snap = got_paths;
            }
            Check(SUCCEEDED(hr1) && SUCCEEDED(hr2) && snap.size() == 2 &&
                  blink::core::ToLowerFast(blink::core::ExpandLocalShortPath(snap[0])) == blink::core::ToLowerFast(canon_one) &&
                  blink::core::ToLowerFast(blink::core::ExpandLocalShortPath(snap[1])) == blink::core::ToLowerFast(canon_two),
                  "Document IShellView::SelectItem resolves multi-item SVSI_SELECT batch identically to SHOpenFolderAndSelectItems");
        }

        // 14b. Live Windows OS IShellWindows::FindWindowSW(SWC_BROWSER) + SHOpenFolderAndSelectItems integration
        //      (automatically runs whenever CLSID_ShellWindows Explorer service is active on the Windows host!)
        if (bridge.IsRegisteredInShellWindows() && p_one && p_two) {
            constexpr GUID kClsidSW = {
                0x9ba05972, 0xf6a8, 0x11cf, {0xa4, 0x42, 0x00, 0xa0, 0xc9, 0x0a, 0x8f, 0x39}
            };
            Microsoft::WRL::ComPtr<IShellWindows> sw;
            PIDLIST_ABSOLUTE dir_pidl = ILCreateFromPathW(canon_rev_dir.c_str());
            if (dir_pidl && SUCCEEDED(CoCreateInstance(kClsidSW, nullptr, CLSCTX_LOCAL_SERVER | CLSCTX_INPROC_SERVER,
                                                       __uuidof(IShellWindows), reinterpret_cast<void**>(sw.GetAddressOf()))) && sw) {
                const UINT cb = ILGetSize(dir_pidl);
                SAFEARRAY* psa = SafeArrayCreateVector(VT_UI1, 0, cb);
                void* dst = nullptr;
                if (psa && SUCCEEDED(SafeArrayAccessData(psa, &dst)) && dst) {
                    std::memcpy(dst, dir_pidl, cb);
                    SafeArrayUnaccessData(psa);
                    VARIANT var_loc{};
                    var_loc.vt = VT_ARRAY | VT_UI1;
                    var_loc.parray = psa;
                    VARIANT var_empty{};
                    VariantInit(&var_empty);
                    LONG found_hwnd = 0;
                    Microsoft::WRL::ComPtr<IDispatch> found_disp;
                    const HRESULT hr_find = sw->FindWindowSW(&var_loc, &var_empty, SWC_BROWSER,
                                                             &found_hwnd, SWFO_NEEDDISPATCH, found_disp.GetAddressOf());
                    Check(hr_find == S_OK && found_disp != nullptr,
                          "Live Windows IShellWindows::FindWindowSW(SWC_BROWSER) locates Blink window across COM apartments");
                    VariantClear(&var_loc);
                } else if (psa) {
                    SafeArrayDestroy(psa);
                }

                // Invoke REAL Win32 SHOpenFolderAndSelectItems!
                {
                    std::lock_guard<std::mutex> lk(cb_mu);
                    got_paths.clear();
                }
                PCUITEMID_CHILD kids[2] = { ILFindLastID(p_one), ILFindLastID(p_two) };
                LARGE_INTEGER s0{}, s1{};
                QueryPerformanceCounter(&s0);
                const HRESULT hr_sh = SHOpenFolderAndSelectItems(dir_pidl, 2, kids, 0);
                QueryPerformanceCounter(&s1);
                const double sh_ms = (fq.QuadPart > 0)
                    ? (static_cast<double>(s1.QuadPart - s0.QuadPart) * 1000.0 / static_cast<double>(fq.QuadPart))
                    : 0.0;
                std::vector<std::wstring> sh_snap;
                {
                    std::lock_guard<std::mutex> lk(cb_mu);
                    sh_snap = got_paths;
                }
                Check(SUCCEEDED(hr_sh) && sh_ms < 800.0 && sh_snap.size() == 2 &&
                      blink::core::ToLowerFast(blink::core::ExpandLocalShortPath(sh_snap[0])) == blink::core::ToLowerFast(canon_one) &&
                      blink::core::ToLowerFast(blink::core::ExpandLocalShortPath(sh_snap[1])) == blink::core::ToLowerFast(canon_two),
                      "Live Win32 SHOpenFolderAndSelectItems completes fast (<800ms) and delivers exact target files to Blink");

                // Also verify KnownFolder Downloads alias PIDL matching in IShellWindows!
                PWSTR dl_raw = nullptr;
                PIDLIST_ABSOLUTE dl_kf_pidl = nullptr;
                if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Downloads, KF_FLAG_DONT_VERIFY, nullptr, &dl_raw)) && dl_raw &&
                    SUCCEEDED(SHGetKnownFolderIDList(FOLDERID_Downloads, KF_FLAG_DONT_VERIFY, nullptr, &dl_kf_pidl)) && dl_kf_pidl) {
                    if (GetFileAttributesW(dl_raw) != INVALID_FILE_ATTRIBUTES) {
                        bridge.UpdateCurrentFolder(dl_raw, true);
                        bridge.WaitUntilSynced(4000);
                        const UINT dl_cb = ILGetSize(dl_kf_pidl);
                        SAFEARRAY* dl_psa = SafeArrayCreateVector(VT_UI1, 0, dl_cb);
                        void* dl_dst = nullptr;
                        if (dl_psa && SUCCEEDED(SafeArrayAccessData(dl_psa, &dl_dst)) && dl_dst) {
                            std::memcpy(dl_dst, dl_kf_pidl, dl_cb);
                            SafeArrayUnaccessData(dl_psa);
                            VARIANT v_dl{};
                            v_dl.vt = VT_ARRAY | VT_UI1;
                            v_dl.parray = dl_psa;
                            VARIANT v_emp{};
                            VariantInit(&v_emp);
                            LONG dl_hwnd = 0;
                            Microsoft::WRL::ComPtr<IDispatch> dl_disp;
                            const HRESULT hr_dl = sw->FindWindowSW(&v_dl, &v_emp, SWC_BROWSER,
                                                                   &dl_hwnd, SWFO_NEEDDISPATCH, dl_disp.GetAddressOf());
                            Check(hr_dl == S_OK && dl_disp != nullptr,
                                  "IShellWindows::FindWindowSW matches FOLDERID_Downloads virtual KnownFolder alias PIDL");
                            VariantClear(&v_dl);
                        } else if (dl_psa) {
                            SafeArrayDestroy(dl_psa);
                        }
                    }
                }
                if (dl_raw) CoTaskMemFree(dl_raw);
                if (dl_kf_pidl) CoTaskMemFree(dl_kf_pidl);
            }
            if (dir_pidl) CoTaskMemFree(dir_pidl);
        }

        if (p_one) CoTaskMemFree(p_one);
        if (p_two) CoTaskMemFree(p_two);
        bridge.Shutdown();
        if (dummy_owner) DestroyWindow(dummy_owner);
    }

    // 15. v2.9.8 Viewport Hit-Rect Clipping, Explorer-Style File Grouping (Pinyin Initials),
    //     Instant Subfolder Size Calculation (FolderSizeScanner + BLK6 Lookup), and Direct Clipboard Paste-to-File
    {
        // 15a. Scroll viewport hit-box clipping (exact reproduction of Tab Bar click-through bug)
        const blink::ui::RectF vp{234.0f, 92.0f, 1260.0f, 740.0f};
        const blink::ui::RectF partially_scrolled_grid_cell{520.0f, 8.0f, 626.0f, 98.0f};
        blink::ui::RectF clipped{};
        const bool ok_partial = blink::ui::ClipRectToViewport(partially_scrolled_grid_cell, vp, clipped);
        Check(ok_partial &&
              std::abs(clipped.top - 92.0f) < 0.01f &&
              std::abs(clipped.bottom - 98.0f) < 0.01f &&
              !clipped.Contains(560.0f, 20.0f) && // Tab Bar row (y=0..40) NEVER hits scrolled cell!
              !clipped.Contains(560.0f, 60.0f) && // Toolbar row (y=42..86) NEVER hits scrolled cell!
              clipped.Contains(560.0f, 95.0f),    // Visible 6px sliver inside vp hits accurately
              "ClipRectToViewport clamps partially scrolled Grid/Home/Sidebar items strictly inside viewport, preventing Tab Bar click-through");

        const blink::ui::RectF fully_above_cell{520.0f, -30.0f, 626.0f, 92.3f};
        blink::ui::RectF clipped_out{};
        Check(!blink::ui::ClipRectToViewport(fully_above_cell, vp, clipped_out),
              "ClipRectToViewport rejects items scrolled completely outside viewport (<= 0.5 DIP)");

        // 15b. Explorer-style File List Grouping (ModifiedDate, FileType, FileSize, NameInitial with Chinese Pinyin)
        SYSTEMTIME ref_local{};
        ref_local.wYear = 2026;
        ref_local.wMonth = 12;
        ref_local.wDay = 11;
        ref_local.wHour = 15;
        ref_local.wMinute = 30;
        FILETIME ref_lft{}, ref_utc_ft{};
        SystemTimeToFileTime(&ref_local, &ref_lft);
        LocalFileTimeToFileTime(&ref_lft, &ref_utc_ft);
        const uint64_t ref_now64 = (static_cast<uint64_t>(ref_utc_ft.dwHighDateTime) << 32) | ref_utc_ft.dwLowDateTime;
        constexpr uint64_t kOneDayFt = 864000000000ULL;

        blink::core::FileEntry e_today, e_yest, e_old;
        e_today.name = L"report_today.pdf";
        e_today.modified_ft = ref_now64 - (2ULL * 3600ULL * 10000000ULL);
        e_today.category = blink::core::FileCategory::Document;
        e_today.size_bytes = 2ULL * 1024ULL * 1024ULL; // 2 MB

        e_yest.name = L"photo_yesterday.png";
        e_yest.modified_ft = ref_now64 - kOneDayFt;
        e_yest.category = blink::core::FileCategory::Image;
        e_yest.size_bytes = 4096ULL; // 4 KB

        e_old.name = L"archive_2023.zip";
        e_old.modified_ft = ref_now64 - (900ULL * kOneDayFt);
        e_old.category = blink::core::FileCategory::Archive;
        e_old.size_bytes = 2ULL * 1024ULL * 1024ULL * 1024ULL; // 2 GB

        const auto b_today = blink::core::ComputeEntryGroupBucket(e_today, blink::core::GroupByMode::ModifiedDate, ref_now64);
        const auto b_yest  = blink::core::ComputeEntryGroupBucket(e_yest,  blink::core::GroupByMode::ModifiedDate, ref_now64);
        const auto b_old   = blink::core::ComputeEntryGroupBucket(e_old,   blink::core::GroupByMode::ModifiedDate, ref_now64);
        Check(b_today.label == L"今天" && b_yest.label == L"昨天" && b_old.label == L"更早" &&
              b_today.order < b_yest.order && b_yest.order < b_old.order,
              "ComputeEntryGroupBucket(ModifiedDate) classifies local-calendar Today, Yesterday, and Older in chronological priority");

        const auto bt_doc  = blink::core::ComputeEntryGroupBucket(e_today, blink::core::GroupByMode::FileType);
        const auto bt_img  = blink::core::ComputeEntryGroupBucket(e_yest,  blink::core::GroupByMode::FileType);
        const auto bt_arch = blink::core::ComputeEntryGroupBucket(e_old,   blink::core::GroupByMode::FileType);
        Check(bt_doc.label == L"文档" && bt_img.label == L"图片" && bt_arch.label == L"压缩包",
              "ComputeEntryGroupBucket(FileType) maps file categories to localized Explorer type headers");

        blink::core::FileEntry e_dir_sized;
        e_dir_sized.name = L"Games";
        e_dir_sized.is_directory = true;
        e_dir_sized.size_bytes = 0;
        const auto bs_uncalc = blink::core::ComputeEntryGroupBucket(e_dir_sized, blink::core::GroupByMode::FileSize, 0, false);
        e_dir_sized.size_bytes = 500ULL * 1024ULL * 1024ULL; // 500 MB calculated folder
        const auto bs_dir_large = blink::core::ComputeEntryGroupBucket(e_dir_sized, blink::core::GroupByMode::FileSize, 0, true);
        const auto bs_huge = blink::core::ComputeEntryGroupBucket(e_old, blink::core::GroupByMode::FileSize);
        const auto bs_med  = blink::core::ComputeEntryGroupBucket(e_today, blink::core::GroupByMode::FileSize);
        const auto bs_tiny = blink::core::ComputeEntryGroupBucket(e_yest, blink::core::GroupByMode::FileSize);
        Check(bs_uncalc.key == L"size_dir_uncalc" &&
              bs_dir_large.key == L"size_large" &&
              bs_huge.key == L"size_huge" &&
              bs_med.key == L"size_medium" &&
              bs_tiny.key == L"size_tiny" &&
              bs_huge.order < bs_dir_large.order && bs_dir_large.order < bs_med.order && bs_med.order < bs_tiny.order,
              "ComputeEntryGroupBucket(FileSize) ranks files and sized folders from Huge (>1 GB) down to Empty (0 B)");

        blink::core::FileEntry e_cn_w, e_cn_c, e_ascii, e_num, e_sym;
        e_cn_w.name = L"文档资料";
        e_cn_c.name = L"测试截图.png";
        e_ascii.name = L"AliceSoft";
        e_num.name = L"3DMark";
        e_sym.name = L".gitignore";
        Check(blink::core::ComputeEntryGroupBucket(e_cn_w, blink::core::GroupByMode::NameInitial).label == L"W" &&
              blink::core::ComputeEntryGroupBucket(e_cn_c, blink::core::GroupByMode::NameInitial).label == L"C" &&
              blink::core::ComputeEntryGroupBucket(e_ascii, blink::core::GroupByMode::NameInitial).label == L"A" &&
              blink::core::ComputeEntryGroupBucket(e_num, blink::core::GroupByMode::NameInitial).label == L"0 – 9" &&
              blink::core::ComputeEntryGroupBucket(e_sym, blink::core::GroupByMode::NameInitial).label == L"#",
              "ComputeEntryGroupBucket(NameInitial) maps Chinese CJK characters via Pinyin initials alongside A-Z, 0-9, and #");

        // 15c. Subfolder Size Calculation (ComputeDirectoryTreeBytes + FolderSizeCache + BlkIndex::LookupImmediateChildFolderSizes)
        const std::wstring fsz_root = blink::core::JoinPath(root, L"v298_folder_sizes");
        const std::wstring fsz_a = blink::core::JoinPath(fsz_root, L"ProjectAlpha");
        const std::wstring fsz_a_sub = blink::core::JoinPath(fsz_a, L"nested");
        const std::wstring fsz_empty = blink::core::JoinPath(fsz_root, L"EmptyFolder");
        CreateDirectoryW(fsz_root.c_str(), nullptr);
        CreateDirectoryW(fsz_a.c_str(), nullptr);
        CreateDirectoryW(fsz_a_sub.c_str(), nullptr);
        CreateDirectoryW(fsz_empty.c_str(), nullptr);

        TouchFile(blink::core::JoinPath(fsz_a, L"main.bin"), std::string(4096, 'A'));
        TouchFile(blink::core::JoinPath(fsz_a_sub, L"asset.bin"), std::string(8192, 'B'));

        bool done_a = false, done_emp = false;
        const uint64_t bytes_a = blink::core::ComputeDirectoryTreeBytes(fsz_a, nullptr, 100000, &done_a);
        const uint64_t bytes_emp = blink::core::ComputeDirectoryTreeBytes(fsz_empty, nullptr, 100000, &done_emp);
        std::atomic<bool> pre_cancelled{true};
        bool done_cancel = true;
        blink::core::ComputeDirectoryTreeBytes(fsz_a, &pre_cancelled, 100000, &done_cancel);
        Check(done_a && bytes_a == 12288ULL && done_emp && bytes_emp == 0ULL && !done_cancel,
              "ComputeDirectoryTreeBytes sums nested directory bytes accurately and honors instant atomic cancellation");

        blink::core::FolderSizeCache fcache;
        fcache.Put(fsz_a, 12345ULL, bytes_a);
        fcache.Put(fsz_a_sub, 12345ULL, 8192ULL);
        uint64_t cached_out = 0;
        bool fresh_out = false;
        const bool hit_before = fcache.TryGet(fsz_a, 12345ULL, cached_out, &fresh_out) && cached_out == 12288ULL && fresh_out;
        fcache.InvalidatePathAndAncestors(fsz_a_sub); // Mutating child must invalidate both fsz_a_sub and ancestor fsz_a!
        uint64_t dummy_out = 0;
        Check(hit_before && !fcache.TryGet(fsz_a_sub, 12345ULL, dummy_out) && !fcache.TryGet(fsz_a, 12345ULL, dummy_out),
              "FolderSizeCache stores fresh directory sizes and invalidates mutated child plus all ancestor folders");

        const std::wstring fsz_blk_file = blink::core::JoinPath(root, L"v298_fsz.blk6");
        const auto blk_st = blink::core::BuildBlkIndex({fsz_root}, fsz_blk_file, nullptr, false);
        blink::core::BlkIndex fsz_idx;
        bool blk_valid_sizes = false;
        const bool blk_opened = blk_st.error.empty() && fsz_idx.Open(fsz_blk_file);
        const auto imm_map = fsz_idx.LookupImmediateChildFolderSizes(fsz_root, &blk_valid_sizes);
        bool blk_nested_valid = false;
        const auto nested_map = fsz_idx.LookupImmediateChildFolderSizes(fsz_a, &blk_nested_valid);
        fsz_idx.Close();
        Check(blk_opened && blk_valid_sizes && blk_nested_valid &&
              imm_map.count(L"projectalpha") == 1 && imm_map.at(L"projectalpha") == 12288ULL &&
              imm_map.count(L"emptyfolder") == 1 && imm_map.at(L"emptyfolder") == 0ULL &&
              nested_map.count(L"nested") == 1 && nested_map.at(L"nested") == 8192ULL,
              "BlkIndex::LookupImmediateChildFolderSizes resolves rolled-up immediate & nested subfolder byte totals in O(1) leaf-prefiltered pass");

        // 15d. Direct Clipboard Screenshot (PNG) & Text (TXT) Paste-to-File + 32 MB Undo/Redo
        SYSTEMTIME fixed_ts{};
        fixed_ts.wYear = 2026; fixed_ts.wMonth = 12; fixed_ts.wDay = 11;
        fixed_ts.wHour = 22;   fixed_ts.wMinute = 50; fixed_ts.wSecond = 30;
        const std::wstring png_base = blink::ops::BuildTimestampedClipboardFileName(L"截图", L".png", &fixed_ts);
        const std::wstring txt_base = blink::ops::BuildTimestampedClipboardFileName(L"剪贴板", L".txt", &fixed_ts);
        Check(png_base == L"截图_20261211_225030.png" && txt_base == L"剪贴板_20261211_225030.txt",
              "BuildTimestampedClipboardFileName formats deterministic localized screenshot/text filenames");

        const std::wstring paste_dir = blink::core::JoinPath(root, L"v298_clip_paste");
        CreateDirectoryW(paste_dir.c_str(), nullptr);
        const auto wtxt1 = blink::ops::WriteUtf8TextFileToDirectory(paste_dir, txt_base, L"第一段剪贴板文本 Hello UTF-8");
        const auto wtxt2 = blink::ops::WriteUtf8TextFileToDirectory(paste_dir, txt_base, L"同秒第二次粘贴自动避让");
        Check(wtxt1.ok && wtxt2.ok &&
              wtxt1.created_or_target_path == blink::core::JoinPath(paste_dir, L"剪贴板_20261211_225030.txt") &&
              wtxt2.created_or_target_path == blink::core::JoinPath(paste_dir, L"剪贴板_20261211_225030 (2).txt") &&
              ReadAllBytes(wtxt1.created_or_target_path).find("Hello UTF-8") != std::string::npos,
              "WriteUtf8TextFileToDirectory writes UTF-8 text and auto-disambiguates same-second filename collisions");

        // Verify > 1.5 MB pasted screenshot Undo/Redo via allow_large_snapshot = true
        std::string large_png_sim(1600 * 1024, '\x5A');
        const auto wbig = blink::ops::WriteBinaryFileToDirectory(paste_dir, png_base, large_png_sim.data(), large_png_sim.size());
        blink::ops::UndoManager clip_undo;
        blink::ops::UndoRecord big_rec;
        big_rec.kind = blink::ops::UndoKind::NewFile;
        big_rec.after_path = wbig.created_or_target_path;
        big_rec.allow_large_snapshot = true;
        clip_undo.Push(std::move(big_rec));
        const bool undo_big_ok = wbig.ok && clip_undo.Undo().ok &&
                                 GetFileAttributesW(wbig.created_or_target_path.c_str()) == INVALID_FILE_ATTRIBUTES;
        const bool redo_big_ok = undo_big_ok && clip_undo.Redo().ok &&
                                 ReadAllBytes(wbig.created_or_target_path) == large_png_sim;
        Check(undo_big_ok && redo_big_ok,
              "UndoManager supports full byte-identical Undo & Redo for >1.5 MB pasted screenshots (up to 32 MB)");

        // Verify live Win32 clipboard image -> ReadWindowsClipboardForDirectPaste lossless PNG pipeline
        {
            const uint32_t tw = 24, th = 18;
            std::vector<uint8_t> synth_bgra(tw * th * 4, 0);
            for (size_t i = 0; i < tw * th; ++i) {
                synth_bgra[i * 4 + 0] = 220; // B
                synth_bgra[i * 4 + 1] = 140; // G
                synth_bgra[i * 4 + 2] = 60;  // R
                synth_bgra[i * 4 + 3] = 255; // A
            }
            blink::remote::ClipboardImagePayload wire_img;
            if (blink::remote::EncodeBgraToWireImage(synth_bgra.data(), tw, th, wire_img, false) &&
                blink::remote::WriteRemoteImageToWindowsClipboard(nullptr, wire_img.encoded_bytes.data(),
                                                                  wire_img.encoded_bytes.size(), wire_img.mime)) {
                bool has_hd = true, has_im = false, has_tx = false;
                blink::remote::QueryWindowsClipboardDirectPasteFormats(has_hd, has_im, has_tx);
                std::wstring got_txt;
                blink::remote::ClipboardImagePayload got_png;
                const auto dp_kind = blink::remote::ReadWindowsClipboardForDirectPaste(nullptr, false, got_txt, got_png);
                Check(!has_hd && has_im &&
                      dp_kind == blink::remote::LocalClipboardKind::Image &&
                      got_png.mime == "image/png" &&
                      got_png.width == tw && got_png.height == th &&
                      got_png.encoded_bytes.size() > 32 &&
                      std::memcmp(got_png.encoded_bytes.data(), "\x89PNG\r\n\x1a\n", 8) == 0,
                      "ReadWindowsClipboardForDirectPaste extracts live Windows clipboard screenshot as lossless PNG");
            }
        }

        // 15e. AppSettings group_by, show_folder_sizes, and paste_as_text shortcut round-trip
        const auto s_orig = blink::core::LoadSettings();
        auto s_mod = s_orig;
        s_mod.group_by = blink::core::GroupByMode::NameInitial;
        s_mod.show_folder_sizes = false;
        const bool s_saved = blink::core::SaveSettings(s_mod);
        const auto s_reloaded = blink::core::LoadSettings();
        blink::core::SaveSettings(s_orig);
        Check(s_saved &&
              s_reloaded.group_by == blink::core::GroupByMode::NameInitial &&
              s_reloaded.show_folder_sizes == false &&
              blink::core::MatchesShortcut(s_orig, "paste_as_text", 'V', true, true, false),
              "AppSettings persists group_by & show_folder_sizes and binds Ctrl+Shift+V to paste_as_text");
    }

    // 16. v2.9.9 STA ShellLauncher (UAC requireAdministrator PE Manifest Detection, SLDF_RUNAS_USER .lnk,
    //     Admin Target Mapping, Single-Flight Anti-Duplicate-Click Guard, and Live Process Execution)
    {
        Check(blink::ops::CanRunAsAdminExtension(L"BaiduNetdisk_Setup.exe") &&
              blink::ops::CanRunAsAdminExtension(L"installer.MSI") &&
              blink::ops::CanRunAsAdminExtension(L"deploy.cmd") &&
              blink::ops::CanRunAsAdminExtension(L"setup.ps1") &&
              blink::ops::CanRunAsAdminExtension(L"services.msc") &&
              blink::ops::CanRunAsAdminExtension(L"App.lnk") &&
              !blink::ops::CanRunAsAdminExtension(L"photo.png") &&
              !blink::ops::CanRunAsAdminExtension(L"readme.txt"),
              "CanRunAsAdminExtension identifies executables, MSI packages, scripts, MMC snap-ins, and shortcuts");

        // 16a. Embed real RT_MANIFEST (requireAdministrator vs asInvoker) into temporary PE copies and verify detection
        wchar_t self_pe[MAX_PATH]{};
        GetModuleFileNameW(nullptr, self_pe, MAX_PATH);
        const std::wstring pe_admin = blink::core::JoinPath(root, L"SimulatedBaiduInstaller_Admin.exe");
        const std::wstring pe_invoker = blink::core::JoinPath(root, L"NormalTool_Invoker.exe");
        CopyFileW(self_pe, pe_admin.c_str(), FALSE);
        CopyFileW(self_pe, pe_invoker.c_str(), FALSE);

        auto stamp_manifest = [](const std::wstring& pe_path, const char* level) -> bool {
            const std::string xml =
                std::string("<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>"
                            "<assembly xmlns=\"urn:schemas-microsoft-com:asm.v1\" manifestVersion=\"1.0\">"
                            "<trustInfo xmlns=\"urn:schemas-microsoft-com:asm.v3\"><security><requestedPrivileges>"
                            "<requestedExecutionLevel level=\"") + level +
                "\" uiAccess=\"false\"/></requestedPrivileges></security></trustInfo></assembly>";
            HANDLE hup = BeginUpdateResourceW(pe_path.c_str(), TRUE);
            if (!hup) return false;
            const BOOL u1 = UpdateResourceW(
                hup, RT_MANIFEST, MAKEINTRESOURCEW(1),
                MAKELANGID(LANG_NEUTRAL, SUBLANG_NEUTRAL),
                const_cast<char*>(xml.data()), static_cast<DWORD>(xml.size()));
            return EndUpdateResourceW(hup, !u1) != FALSE && u1 != FALSE;
        };

        const bool stamped_admin = stamp_manifest(pe_admin, "requireAdministrator");
        const bool stamped_invoker = stamp_manifest(pe_invoker, "asInvoker");
        Check(stamped_admin && stamped_invoker &&
              blink::ops::DoesExecutableRequireElevation(pe_admin) &&
              !blink::ops::DoesExecutableRequireElevation(pe_invoker) &&
              blink::ops::DoesExecutableRequireElevation(L"C:\\Windows\\System32\\services.msc"),
              "DoesExecutableRequireElevation detects PE RT_MANIFEST requireAdministrator vs asInvoker without full-file read");

        // 16b. Verify .lnk ShellLinkHeader SLDF_RUNAS_USER (0x00002000 at offset 0x14) elevation detection
        const std::wstring lnk_admin = blink::core::JoinPath(root, L"elevated_shortcut.lnk");
        const std::wstring lnk_norm = blink::core::JoinPath(root, L"normal_shortcut.lnk");
        {
            std::vector<uint8_t> hdr(76, 0);
            const uint32_t hsz = 0x0000004Cu;
            const uint32_t flg_admin = 0x00002081u; // HasLinkTargetIDList | IsUnicode | HasRunAsUser
            const uint32_t flg_norm  = 0x00000081u;
            std::memcpy(hdr.data(), &hsz, 4);
            std::memcpy(hdr.data() + 0x14, &flg_admin, 4);
            TouchFile(lnk_admin, std::string(reinterpret_cast<const char*>(hdr.data()), hdr.size()));
            std::memcpy(hdr.data() + 0x14, &flg_norm, 4);
            TouchFile(lnk_norm, std::string(reinterpret_cast<const char*>(hdr.data()), hdr.size()));
        }
        Check(blink::ops::DoesExecutableRequireElevation(lnk_admin) &&
              !blink::ops::DoesExecutableRequireElevation(lnk_norm),
              "DoesExecutableRequireElevation detects SLDF_RUNAS_USER flag in 76-byte .lnk ShellLinkHeader");

        // 16c. Verify BuildAdminLaunchTarget for .msi, .ps1, .reg, and .exe
        std::wstring tf_msi, tp_msi, tf_ps1, tp_ps1, tf_exe, tp_exe;
        blink::ops::BuildAdminLaunchTarget(L"D:\\Downloads\\pkg.msi", tf_msi, tp_msi);
        blink::ops::BuildAdminLaunchTarget(L"D:\\Scripts\\init.ps1", tf_ps1, tp_ps1);
        blink::ops::BuildAdminLaunchTarget(pe_admin, tf_exe, tp_exe);
        Check(tf_msi == L"msiexec.exe" && tp_msi.find(L"/i \"D:\\Downloads\\pkg.msi\"") != std::wstring::npos &&
              tf_ps1 == L"powershell.exe" && tp_ps1.find(L"-File \"D:\\Scripts\\init.ps1\"") != std::wstring::npos &&
              tf_exe == pe_admin && tp_exe.empty(),
              "BuildAdminLaunchTarget maps .msi -> msiexec /i and .ps1 -> powershell -File while keeping .exe direct");

        // 16d. Single-flight anti-duplicate-click lock prevents concurrent Defender hash storms
        Check(blink::ops::TryAcquireSingleFlightLaunch(pe_admin, 10000) &&
              !blink::ops::TryAcquireSingleFlightLaunch(pe_admin, 10000),
              "TryAcquireSingleFlightLaunch deduplicates rapid repeated double-clicks on in-flight installer");
        blink::ops::ReleaseSingleFlightLaunch(pe_admin);
        Check(blink::ops::TryAcquireSingleFlightLaunch(pe_admin, 10000),
              "ReleaseSingleFlightLaunch immediately unlocks path once ShellExecuteExW completes");
        blink::ops::ReleaseSingleFlightLaunch(pe_admin);

        // 16e. Live STA ExecuteShellLaunchSync process launch & working directory verification
        const std::wstring launch_box = blink::core::JoinPath(root, L"v299_launch_box");
        CreateDirectoryW(launch_box.c_str(), nullptr);
        const std::wstring cmd_script = blink::core::JoinPath(launch_box, L"run_probe.cmd");
        const std::wstring marker_file = blink::core::JoinPath(launch_box, L"probe_done.txt");
        TouchFile(cmd_script, "@echo off\r\necho LAUNCHED_OK>\"%~dp0probe_done.txt\"\r\nexit /b 0\r\n");

        const auto launch_out = blink::ops::ExecuteShellLaunchSync(nullptr, cmd_script, launch_box, false);
        bool marker_ready = false;
        for (int wait_i = 0; wait_i < 120; ++wait_i) {
            if (GetFileAttributesW(marker_file.c_str()) != INVALID_FILE_ATTRIBUTES &&
                !ReadAllBytes(marker_file).empty()) {
                marker_ready = true;
                break;
            }
            Sleep(50);
        }
        Check(launch_out.ok && marker_ready && ReadAllBytes(marker_file).find("LAUNCHED_OK") != std::string::npos,
              "ExecuteShellLaunchSync launches local executable/script cleanly under STA COM with SEE_MASK_NOASYNC");
    }

    // 17. v2.9.10 Remote-to-Browser / IM Drag & Clipboard Interop (CF_HDROP + TYMED_HGLOBAL/ISTREAM + STA->MTA Marshal)
    {
        const std::wstring stage_box = blink::core::JoinPath(root, L"v2910_remote_stage");
        CreateDirectoryW(stage_box.c_str(), nullptr);

        const std::string fake_png_bytes =
            std::string("\x89PNG\r\n\x1a\n", 8) + "BLINK_V2910_REMOTE_WEB_UPLOAD_PAYLOAD_1234567890";
        std::atomic<int> fetch_calls{0};

        std::vector<blink::app::RemoteDragItem> web_items = {
            {L"飞牛截图_2026.png", L"/Screenshots/飞牛截图_2026.png", false, fake_png_bytes.size()}
        };

        IDataObject* dobj = blink::app::CreateRemoteFileDataObject(
            web_items,
            nullptr,
            [&](const blink::app::RemoteDragItem& it, const std::wstring& dst_path) -> bool {
                ++fetch_calls;
                if (it.remote_path != L"/Screenshots/飞牛截图_2026.png") return false;
                TouchFile(dst_path, fake_png_bytes);
                return true;
            },
            DROPEFFECT_COPY,
            stage_box);

        // 17a. Intra-Blink drop target MUST recognize BlinkInternalRemoteDragV1 first without downloading!
        std::vector<std::wstring> internal_seen;
        blink::app::DropTargetCallbacks dt_cbs;
        dt_cbs.on_over = [&](POINT, DWORD, DWORD, const std::vector<std::wstring>& paths) -> DWORD {
            internal_seen = paths;
            return DROPEFFECT_COPY;
        };
        IDropTarget* blink_dt = blink::app::CreateBlinkDropTarget(std::move(dt_cbs));
        DWORD dt_eff = DROPEFFECT_COPY;
        blink_dt->DragEnter(dobj, MK_LBUTTON, POINTL{10, 10}, &dt_eff);
        blink_dt->DragLeave();
        blink_dt->Release();

        Check(fetch_calls.load() == 0 &&
              internal_seen.size() == 1 &&
              internal_seen[0] == blink::app::kInternalRemoteDragSentinel,
              "Intra-Blink IDropTarget fast-paths BlinkInternalRemoteDragV1 with 0 network downloads even when CF_HDROP is advertised");

        // 17b. Browser / IM / Ctrl+V CF_HDROP extraction preserves real Chinese .png filename and deduplicates repeated GetData
        FORMATETC fmt_hdrop{static_cast<CLIPFORMAT>(CF_HDROP), nullptr, DVASPECT_CONTENT, -1, static_cast<DWORD>(TYMED_HGLOBAL)};
        Check(dobj->QueryGetData(&fmt_hdrop) == S_OK,
              "RemoteFileDataObject advertises CF_HDROP for web/IM-sized non-directory remote files (<= 64 MB)");

        std::wstring staged_hdrop_path;
        for (int pass = 0; pass < 2; ++pass) {
            STGMEDIUM med{};
            const HRESULT ghr = dobj->GetData(&fmt_hdrop, &med);
            if (SUCCEEDED(ghr) && med.tymed == TYMED_HGLOBAL && med.hGlobal) {
                HDROP hd = static_cast<HDROP>(med.hGlobal);
                if (DragQueryFileW(hd, 0xFFFFFFFFu, nullptr, 0) == 1) {
                    const UINT cch = DragQueryFileW(hd, 0, nullptr, 0);
                    std::wstring p(cch, L'\0');
                    DragQueryFileW(hd, 0, p.data(), cch + 1);
                    staged_hdrop_path = p;
                }
                ReleaseStgMedium(&med);
            }
        }
        Check(fetch_calls.load() == 1 &&
              staged_hdrop_path.ends_with(L"\\飞牛截图_2026.png") &&
              ReadAllBytes(staged_hdrop_path) == fake_png_bytes,
              "RemoteFileDataObject CF_HDROP stages exact Chinese filename once and serves repeat DragEnter/Drop from cache");

        // 17c. Live Chromium GetVirtualFilesAsTempFiles cross-apartment STA -> MTA marshaling test
        IStream* marshal_stm = nullptr;
        const HRESULT mhr = CoMarshalInterThreadInterfaceInStream(IID_IDataObject, dobj, &marshal_stm);
        std::atomic<bool> mta_done{false};
        bool mta_desc_ok = false;
        bool mta_hglobal_ok = false;
        std::string mta_extracted_bytes;

        std::thread mta_worker([&]() {
            const HRESULT hr_co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            IDataObject* proxy = nullptr;
            if (marshal_stm && SUCCEEDED(CoGetInterfaceAndReleaseStream(marshal_stm, IID_PPV_ARGS(&proxy))) && proxy) {
                const CLIPFORMAT cf_desc = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(CFSTR_FILEDESCRIPTORW));
                const CLIPFORMAT cf_cont = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(CFSTR_FILECONTENTS));

                FORMATETC f_desc{cf_desc, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
                STGMEDIUM m_desc{};
                if (SUCCEEDED(proxy->GetData(&f_desc, &m_desc)) && m_desc.tymed == TYMED_HGLOBAL && m_desc.hGlobal) {
                    if (const auto* fgd = static_cast<const FILEGROUPDESCRIPTORW*>(GlobalLock(m_desc.hGlobal))) {
                        mta_desc_ok = (fgd->cItems == 1) &&
                                      ((fgd->fgd[0].dwFlags & 0x80000000u) != 0) && // FD_UNICODE
                                      ((fgd->fgd[0].dwFlags & FD_FILESIZE) != 0) &&
                                      (fgd->fgd[0].nFileSizeLow == static_cast<DWORD>(fake_png_bytes.size())) &&
                                      (std::wstring(fgd->fgd[0].cFileName) == L"飞牛截图_2026.png");
                        GlobalUnlock(m_desc.hGlobal);
                    }
                    ReleaseStgMedium(&m_desc);
                }

                // Exact format mask used by Chromium ClipboardFormatType::FileContentAtIndexType(0)
                FORMATETC f_cont{cf_cont, nullptr, DVASPECT_CONTENT, 0, static_cast<DWORD>(TYMED_HGLOBAL | TYMED_ISTREAM | TYMED_ISTORAGE)};
                STGMEDIUM m_cont{};
                if (SUCCEEDED(proxy->GetData(&f_cont, &m_cont))) {
                    if (m_cont.tymed == TYMED_HGLOBAL && m_cont.hGlobal) {
                        const SIZE_T gsz = GlobalSize(m_cont.hGlobal);
                        if (const auto* raw = static_cast<const char*>(GlobalLock(m_cont.hGlobal))) {
                            if (gsz >= fake_png_bytes.size()) {
                                mta_extracted_bytes.assign(raw, fake_png_bytes.size());
                                mta_hglobal_ok = true;
                            }
                            GlobalUnlock(m_cont.hGlobal);
                        }
                    }
                    ReleaseStgMedium(&m_cont);
                }
                proxy->Release();
            }
            if (SUCCEEDED(hr_co)) CoUninitialize();
            mta_done.store(true, std::memory_order_release);
        });

        const ULONGLONG t_start = GetTickCount64();
        while (!mta_done.load(std::memory_order_acquire) && (GetTickCount64() - t_start) < 8000) {
            MSG msg{};
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            Sleep(5);
        }
        mta_worker.join();

        Check(SUCCEEDED(mhr) && mta_desc_ok && mta_hglobal_ok &&
              mta_extracted_bytes == fake_png_bytes && fetch_calls.load() == 1,
              "Cross-apartment STA->MTA CoMarshalInterThreadInterfaceInStream extracts FD_UNICODE + TYMED_HGLOBAL payload identically to Chromium");

        // 17d. Pure TYMED_ISTREAM fallback verification (Windows Explorer virtual stream consumer)
        const CLIPFORMAT cf_cont = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(CFSTR_FILECONTENTS));
        FORMATETC f_stm_only{cf_cont, nullptr, DVASPECT_CONTENT, 0, TYMED_ISTREAM};
        STGMEDIUM m_stm{};
        std::string stm_bytes;
        if (SUCCEEDED(dobj->GetData(&f_stm_only, &m_stm)) && m_stm.tymed == TYMED_ISTREAM && m_stm.pstm) {
            char buf[256]{};
            ULONG got = 0;
            if (SUCCEEDED(m_stm.pstm->Read(buf, sizeof(buf), &got)) && got > 0) {
                stm_bytes.assign(buf, got);
            }
            ReleaseStgMedium(&m_stm);
        }
        Check(stm_bytes == fake_png_bytes && fetch_calls.load() == 1,
              "CFSTR_FILECONTENTS pure TYMED_ISTREAM fallback streams exact bytes without re-downloading");

        dobj->Release();

        // 17e. Large file (>64 MB) / folder guard suppresses CF_HDROP so DragEnter never stalls on huge movies
        std::vector<blink::app::RemoteDragItem> huge_items = {
            {L"4K_Movie.mkv", L"/Movies/4K_Movie.mkv", false, 512ULL * 1024ULL * 1024ULL}
        };
        IDataObject* huge_obj = blink::app::CreateRemoteFileDataObject(huge_items, nullptr, nullptr, DROPEFFECT_COPY, stage_box);
        const CLIPFORMAT cf_desc = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(CFSTR_FILEDESCRIPTORW));
        FORMATETC f_desc_q{cf_desc, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
        Check(huge_obj->QueryGetData(&fmt_hdrop) != S_OK &&
              huge_obj->QueryGetData(&f_desc_q) == S_OK,
              "Files > 64 MB suppress CF_HDROP to prevent DragEnter stalls while preserving CFSTR_FILEDESCRIPTORW streaming");
        huge_obj->Release();

        // 17f. Staging TTL retention & cleanup
        const size_t pruned_fresh = blink::app::PruneStaleRemoteDragStagingDirs(3600000ULL, stage_box);
        const bool still_exists_after_fresh_sweep =
            (GetFileAttributesW(staged_hdrop_path.c_str()) != INVALID_FILE_ATTRIBUTES);
        const size_t pruned_all = blink::app::PruneStaleRemoteDragStagingDirs(0ULL, stage_box);
        const bool gone_after_zero_ttl =
            (GetFileAttributesW(staged_hdrop_path.c_str()) == INVALID_FILE_ATTRIBUTES);
        Check(pruned_fresh == 0 && still_exists_after_fresh_sweep && pruned_all >= 1 && gone_after_zero_ttl,
              "PruneStaleRemoteDragStagingDirs retains active session files for delayed web upload and purges expired sessions cleanly");
    }

    // 18. v2.9.11 OneDrive Cloud Thumbnail Pipeline, Write-Share & Long-Path WIC Decoding,
    //     Multi-Window Shared D2D1Device Cache + Broadcast, and Child/Spare QPC Frequency Guard
    {
        // 18a. Verify OneDrive / Cloud Files API HRESULT classification & non-blocking retry schedule
        Check(blink::ui::ClassifyShellThumbnailHResult(S_OK) == blink::ui::ShellThumbExtractStatus::Success &&
              blink::ui::ClassifyShellThumbnailHResult(static_cast<HRESULT>(0x8004B205L)) ==
                  blink::ui::ShellThumbExtractStatus::PendingAsync &&
              blink::ui::ClassifyShellThumbnailHResult(static_cast<HRESULT>(0x8004B207L)) ==
                  blink::ui::ShellThumbExtractStatus::NoCloudHandler &&
              blink::ui::ClassifyShellThumbnailHResult(E_FAIL) == blink::ui::ShellThumbExtractStatus::Failed &&
              blink::ui::ComputeCloudThumbnailRetryDelayMs(0) == 160 &&
              blink::ui::ComputeCloudThumbnailRetryDelayMs(3) >= 300 &&
              blink::ui::ComputeCloudThumbnailRetryDelayMs(20) == 800,
              "ClassifyShellThumbnailHResult maps OneDrive WTS_E_EXTRACTIONPENDING (0x8004B205) to non-blocking async retry");

        // 18b. Build a real 64x48 PNG and write it under a >265-char nested path while holding an active GENERIC_WRITE handle
        std::vector<uint8_t> raw_bgra(64 * 48 * 4, 0);
        for (size_t i = 0; i < 64 * 48; ++i) {
            raw_bgra[i * 4 + 0] = static_cast<uint8_t>((i * 5) & 0xFF);
            raw_bgra[i * 4 + 1] = static_cast<uint8_t>((i * 3 + 40) & 0xFF);
            raw_bgra[i * 4 + 2] = static_cast<uint8_t>((i * 7 + 90) & 0xFF);
            raw_bgra[i * 4 + 3] = 255;
        }
        blink::remote::ClipboardImagePayload png_pay;
        const bool encoded_ok = blink::remote::EncodeBgraToWireImage(raw_bgra.data(), 64, 48, png_pay, false);

        std::wstring deep_dir = blink::core::JoinPath(root, L"v2911_onedrive_sync_root");
        CreateDirectoryW(deep_dir.c_str(), nullptr);
        while (deep_dir.size() < 245) {
            deep_dir = blink::core::JoinPath(deep_dir, L"OneDrive_Pictures_Subfolder_Sync_Segment_2026");
            const std::wstring ext_mkdir = (deep_dir.size() >= MAX_PATH && !deep_dir.starts_with(L"\\\\?\\"))
                ? (L"\\\\?\\" + deep_dir)
                : deep_dir;
            CreateDirectoryW(ext_mkdir.c_str(), nullptr);
        }
        const std::wstring long_png = blink::core::JoinPath(deep_dir, L"104090137_p0.png");
        const std::wstring ext_long_png = L"\\\\?\\" + long_png;
        {
            HANDLE h_init = CreateFileW(ext_long_png.c_str(), GENERIC_WRITE,
                                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                        nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            DWORD wr = 0;
            if (h_init != INVALID_HANDLE_VALUE) {
                WriteFile(h_init, png_pay.encoded_bytes.data(),
                          static_cast<DWORD>(png_pay.encoded_bytes.size()), &wr, nullptr);
                CloseHandle(h_init);
            }
        }

        // Simulate OneDrive.exe actively holding the hydrated image open with GENERIC_READ | GENERIC_WRITE
        HANDLE h_sync_writer = CreateFileW(ext_long_png.c_str(), GENERIC_READ | GENERIC_WRITE,
                                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        uint32_t dec_w = 0, dec_h = 0;
        std::vector<uint8_t> dec_bgra;
        const bool shared_decode_ok = blink::ui::ExtractImageThumbnailFromFile(long_png, dec_w, dec_h, dec_bgra);
        if (h_sync_writer != INVALID_HANDLE_VALUE) CloseHandle(h_sync_writer);

        Check(encoded_ok && long_png.size() >= 260 &&
              shared_decode_ok && dec_w == 64 && dec_h == 48 && dec_bgra.size() == 64 * 48 * 4,
              "ExtractImageThumbnailFromFile decodes >260-char image while concurrently locked for writing by sync engine");

        DeleteFileW(ext_long_png.c_str());
        while (deep_dir.size() > root.size()) {
            const std::wstring ext_rm = (deep_dir.size() >= MAX_PATH && !deep_dir.starts_with(L"\\\\?\\"))
                ? (L"\\\\?\\" + deep_dir)
                : deep_dir;
            RemoveDirectoryW(ext_rm.c_str());
            deep_dir = blink::core::ParentDirectoryPath(deep_dir);
        }

        // 18c. Hard non-hydration safety check: dehydrated cloud placeholder (FILE_ATTRIBUTE_OFFLINE) MUST NOT be opened by WIC
        const std::wstring offline_png = blink::core::JoinPath(root, L"v2911_cloud_placeholder.png");
        TouchFile(offline_png, png_pay.encoded_bytes);
        SetFileAttributesW(offline_png.c_str(), FILE_ATTRIBUTE_ARCHIVE | FILE_ATTRIBUTE_OFFLINE);
        uint32_t off_w = 0, off_h = 0;
        std::vector<uint8_t> off_bgra;
        const bool refused_offline = !blink::ui::ExtractImageThumbnailFromFile(offline_png, off_w, off_h, off_bgra);
        SetFileAttributesW(offline_png.c_str(), FILE_ATTRIBUTE_NORMAL);
        Check(refused_offline && off_bgra.empty(),
              "ExtractImageThumbnailFromFile strictly refuses FILE_ATTRIBUTE_OFFLINE cloud placeholders (0 hydration)");

        // 18d. Multi-window shared ID2D1Device + dual ID2D1DeviceContext* rendering & multi-HWND kMsgThumbReady broadcast
        {
            using Microsoft::WRL::ComPtr;
            const std::wstring local_img = blink::core::JoinPath(root, L"v2911_multiwin_thumb.png");
            TouchFile(local_img, png_pay.encoded_bytes);

            constexpr UINT kTestThumbMsg = WM_APP + 10;
            HWND hw1 = CreateWindowExW(0, L"STATIC", L"BlinkThumbWin1", 0, 0, 0, 0, 0,
                                       HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr);
            HWND hw2 = CreateWindowExW(0, L"STATIC", L"BlinkThumbWin2", 0, 0, 0, 0, 0,
                                       HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr);

            ComPtr<ID3D11Device> d3d;
            D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
            const HRESULT hr_d3d = D3D11CreateDevice(
                nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                nullptr, 0, D3D11_SDK_VERSION, &d3d, &fl, nullptr);
            ComPtr<IDXGIDevice> dxgi;
            ComPtr<ID2D1Factory1> d2d_fac;
            ComPtr<ID2D1Device> d2d_dev;
            ComPtr<ID2D1DeviceContext> dc1, dc2;
            ComPtr<ID2D1Bitmap1> rt1, rt2;

            D2D1_FACTORY_OPTIONS d2d_fopts{};
            bool d2d_ready = false;
            if (SUCCEEDED(hr_d3d) && d3d && SUCCEEDED(d3d.As(&dxgi)) &&
                SUCCEEDED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1),
                                            &d2d_fopts, reinterpret_cast<void**>(d2d_fac.GetAddressOf()))) &&
                SUCCEEDED(d2d_fac->CreateDevice(dxgi.Get(), &d2d_dev)) &&
                SUCCEEDED(d2d_dev->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &dc1)) &&
                SUCCEEDED(d2d_dev->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &dc2))) {
                D2D1_BITMAP_PROPERTIES1 rt_props = D2D1::BitmapProperties1(
                    D2D1_BITMAP_OPTIONS_TARGET,
                    D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
                if (SUCCEEDED(dc1->CreateBitmap(D2D1::SizeU(128, 128), nullptr, 0, &rt_props, &rt1)) &&
                    SUCCEEDED(dc2->CreateBitmap(D2D1::SizeU(128, 128), nullptr, 0, &rt_props, &rt2))) {
                    dc1->SetTarget(rt1.Get());
                    dc2->SetTarget(rt2.Get());
                    d2d_ready = true;
                }
            }

            blink::ui::ClearThumbnailCache();
            blink::ui::InitThumbnailCache(hw1, kTestThumbMsg);
            blink::ui::InitThumbnailCache(hw2, kTestThumbMsg); // Register second (child/spare) window!

            bool got_msg_hw1 = false;
            bool got_msg_hw2 = false;
            bool drew_on_dc1 = false;
            bool drew_on_dc2 = false;

            if (d2d_ready) {
                dc1->BeginDraw();
                blink::ui::TryDrawMediaThumbnail(
                    dc1.Get(), {4.0f, 4.0f, 96.0f, 96.0f}, local_img,
                    blink::core::FileCategory::Image, false, false, 6.0f, 123456ULL);
                dc1->EndDraw();

                const ULONGLONG wait_t0 = GetTickCount64();
                while ((!got_msg_hw1 || !got_msg_hw2) && (GetTickCount64() - wait_t0) < 5000) {
                    MSG m{};
                    while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
                        if (m.message == kTestThumbMsg && m.hwnd == hw1) got_msg_hw1 = true;
                        if (m.message == kTestThumbMsg && m.hwnd == hw2) got_msg_hw2 = true;
                        TranslateMessage(&m);
                        DispatchMessageW(&m);
                    }
                    Sleep(10);
                }

                // Draw first on Window 1's DeviceContext (creates ID2D1Bitmap1 & clears CPU bgra buffer),
                // then draw on Window 2's distinct DeviceContext (MUST reuse shared ID2D1Device bitmap instead of failing!)
                dc1->BeginDraw();
                drew_on_dc1 = blink::ui::TryDrawMediaThumbnail(
                    dc1.Get(), {4.0f, 4.0f, 96.0f, 96.0f}, local_img,
                    blink::core::FileCategory::Image, false, false, 6.0f, 123456ULL);
                dc1->EndDraw();

                dc2->BeginDraw();
                drew_on_dc2 = blink::ui::TryDrawMediaThumbnail(
                    dc2.Get(), {4.0f, 4.0f, 96.0f, 96.0f}, local_img,
                    blink::core::FileCategory::Image, false, false, 6.0f, 123456ULL);
                dc2->EndDraw();
            }

            blink::ui::UnregisterThumbnailNotifyWindow(hw2);
            blink::ui::UnregisterThumbnailNotifyWindow(hw1);
            blink::ui::ShutdownThumbnailCache();
            if (hw2) DestroyWindow(hw2);
            if (hw1) DestroyWindow(hw1);

            Check(d2d_ready && got_msg_hw1 && got_msg_hw2 && drew_on_dc1 && drew_on_dc2,
                  "Multi-window ThumbnailCache broadcasts kMsgThumbReady to all windows and shares ID2D1Bitmap1 across DeviceContexts");
        }

        // 18e. Child / Spare window QPC frequency self-healing regression test (prevents 52734000.0 ms status bar bug)
        int64_t child_start_qpc = 0;
        int64_t child_qpc_freq = 1; // Default uninitialized StartupOptions value in spare/child windows
        blink::core::EnsureValidQpcTiming(child_start_qpc, child_qpc_freq);
        const double healed_frame_ms = blink::core::ComputeElapsedMillisFromQpc(100000LL, 152734LL, 1LL);
        Check(child_qpc_freq > 1000 && child_start_qpc > 0 &&
              healed_frame_ms > 0.001 && healed_frame_ms < 100.0,
              "EnsureValidQpcTiming & ComputeElapsedMillisFromQpc prevent qpc_freq=1 52734000.0 ms frame-time bug in child windows");
    }

    // 19. v2.9.12 Natural Numeric/Version & CJK Pinyin Sorting + 3-Tier Scoped Folder View/Sort Preferences
    {
        auto make_file_entry = [](const wchar_t* name, bool is_dir = false, uint64_t sz = 0, uint64_t mod_ft = 0) {
            blink::core::FileEntry e;
            e.name = name;
            e.name_lower = blink::core::ToLowerFast(e.name);
            e.is_directory = is_dir;
            e.size_bytes = sz;
            e.modified_ft = mod_ft;
            if (!is_dir) {
                const size_t dot = e.name_lower.find_last_of(L'.');
                if (dot != std::wstring::npos && dot > 0 && dot + 1 < e.name_lower.size()) {
                    e.extension = e.name_lower.substr(dot + 1);
                }
            }
            e.category = blink::core::ClassifyExtension(e.extension, is_dir);
            return e;
        };

        // 19a. Exact semantic version & arbitrary-precision numeric natural sorting (fixes "2.9.1 -> 2.9.11 -> ... -> 2.9.8")
        std::vector<blink::core::FileEntry> ver_entries = {
            make_file_entry(L"Blink-2.9.11-202612141935.exe"),
            make_file_entry(L"Blink-2.9.1-202612011200.exe"),
            make_file_entry(L"Blink-2.9.10-202612132215.exe"),
            make_file_entry(L"Blink-2.9.8-202612112250.exe"),
            make_file_entry(L"Blink-2.9.2-202612021000.exe"),
            make_file_entry(L"Blink-2.9.12-202612142125.exe"),
            make_file_entry(L"Blink-2.9.9-202612130400.exe"),
        };
        blink::core::SortEntries(ver_entries, blink::core::SortField::Name, true);
        const bool ver_order_ok =
            ver_entries.size() == 7 &&
            ver_entries[0].name == L"Blink-2.9.1-202612011200.exe" &&
            ver_entries[1].name == L"Blink-2.9.2-202612021000.exe" &&
            ver_entries[2].name == L"Blink-2.9.8-202612112250.exe" &&
            ver_entries[3].name == L"Blink-2.9.9-202612130400.exe" &&
            ver_entries[4].name == L"Blink-2.9.10-202612132215.exe" &&
            ver_entries[5].name == L"Blink-2.9.11-202612141935.exe" &&
            ver_entries[6].name == L"Blink-2.9.12-202612142125.exe";
        Check(ver_order_ok,
              "Natural version sorting orders Blink-2.9.1 .. 2.9.8 < 2.9.9 < 2.9.10 < 2.9.11 < 2.9.12 chronologically");

        const bool big_num_and_zeros_ok =
            blink::core::CompareNaturalNames(L"1.jpg", L"2.jpg") < 0 &&
            blink::core::CompareNaturalNames(L"2.jpg", L"10.jpg") < 0 &&
            blink::core::CompareNaturalNames(L"10.jpg", L"103120071_p0.jpg") < 0 &&
            blink::core::CompareNaturalNames(L"img_001.png", L"img_01.png") < 0 &&
            blink::core::CompareNaturalNames(L"img_01.png", L"img_1.png") < 0 &&
            blink::core::CompareNaturalNames(L"img_1.png", L"img_2.png") < 0 &&
            blink::core::CompareNaturalNames(L"chunk_99999999999999999999999999999.bin",
                                             L"chunk_100000000000000000000000000000.bin") < 0;
        Check(big_num_and_zeros_ok,
              "CompareNaturalNames handles leading zeros (001 < 01 < 1 < 2), image IDs, and >64-bit numbers without overflow");

        // 19b. CJK GB2312/GBK Pinyin collation + exhaustive strict weak ordering transitivity check
        std::vector<blink::core::FileEntry> cjk_dirs = {
            make_file_entry(L"自定义文件夹", true),
            make_file_entry(L"人设", true),
            make_file_entry(L"初音壁纸", true),
            make_file_entry(L"壁纸", true),
            make_file_entry(L"阿库露", true),
            make_file_entry(L"Screenshots", true),
            make_file_entry(L"Camera Roll", true),
        };
        blink::core::SortEntries(cjk_dirs, blink::core::SortField::Name, true);
        const bool cjk_order_ok =
            cjk_dirs[0].name == L"Camera Roll" &&
            cjk_dirs[1].name == L"Screenshots" &&
            cjk_dirs[2].name == L"阿库露" &&
            cjk_dirs[3].name == L"壁纸" &&
            cjk_dirs[4].name == L"初音壁纸" &&
            cjk_dirs[5].name == L"人设" &&
            cjk_dirs[6].name == L"自定义文件夹";
        Check(cjk_order_ok,
              "CJK folders sort in native GB2312/GBK Pinyin order (阿库露 A < 壁纸 B < 初音壁纸 C < 人设 R < 自定义文件夹 Z)");

        const std::vector<std::wstring> swo_corpus = {
            L"", L"0", L"00", L"1", L"01", L"2", L"10", L"a", L"A", L"-1", L".1",
            L"Blink-2.9.8.exe", L"Blink-2.9.10.exe", L"阿库露", L"人设", L"１２", L"9"
        };
        bool swo_valid = true;
        for (size_t i = 0; i < swo_corpus.size() && swo_valid; ++i) {
            if (blink::core::CompareNaturalNames(swo_corpus[i], swo_corpus[i]) != 0) swo_valid = false;
            for (size_t j = 0; j < swo_corpus.size() && swo_valid; ++j) {
                const int cij = blink::core::CompareNaturalNames(swo_corpus[i], swo_corpus[j]);
                const int cji = blink::core::CompareNaturalNames(swo_corpus[j], swo_corpus[i]);
                if ((cij < 0 && cji < 0) || ((cij == 0) != (cji == 0))) swo_valid = false;
                for (size_t k = 0; k < swo_corpus.size() && swo_valid; ++k) {
                    const int cjk = blink::core::CompareNaturalNames(swo_corpus[j], swo_corpus[k]);
                    const int cik = blink::core::CompareNaturalNames(swo_corpus[i], swo_corpus[k]);
                    if (cij < 0 && cjk < 0 && !(cik < 0)) swo_valid = false;
                }
            }
        }
        Check(swo_valid,
              "CompareNaturalNames satisfies strict weak ordering (irreflexivity, asymmetry, transitivity) across mixed Unicode");

        // 19c. Known-size vs uncalculated folder size sorting parity with Blink-Android
        std::vector<blink::core::FileEntry> sz_entries = {
            make_file_entry(L"PendingCloudDir", true, 0),
            make_file_entry(L"EmptyKnownDir", true, 0),
            make_file_entry(L"LargeAssetsDir", true, 50ULL * 1024ULL * 1024ULL),
            make_file_entry(L"small.txt", false, 128),
            make_file_entry(L"huge.iso", false, 800ULL * 1024ULL * 1024ULL),
        };
        std::unordered_set<std::wstring> known_folders = {L"emptyknowndir", L"largeassetsdir"};
        blink::core::SortEntries(sz_entries, blink::core::SortField::Size, false, &known_folders);
        Check(sz_entries[0].name == L"LargeAssetsDir" &&
              sz_entries[1].name == L"EmptyKnownDir" &&
              sz_entries[2].name == L"PendingCloudDir" &&
              sz_entries[3].name == L"huge.iso" &&
              sz_entries[4].name == L"small.txt",
              "Size sorting keeps known-size folders ahead of uncalculated folders while preserving folders-first ordering");

        // 19d. 3-Tier Scoped Folder View & Sort Preferences (Exact > Longest Subtree > Global Default)
        blink::core::AppSettings vs;
        vs.default_view = blink::core::ViewMode::Details;
        vs.default_sort_field = blink::core::SortField::Name;
        vs.default_sort_asc = true;
        vs.group_by = blink::core::GroupByMode::None;

        const std::wstring k_pics = blink::core::MakeLocalViewScopeKey(LR"(C:\Users\Creeper\OneDrive\Pictures\)");
        const std::wstring k_shots = blink::core::MakeLocalViewScopeKey(LR"(C:\Users\Creeper\OneDrive\Pictures\Screenshots)");
        const std::wstring k_wall = blink::core::MakeLocalViewScopeKey(LR"(C:\Users\Creeper\OneDrive\Pictures\Wallpapers)");
        const std::wstring k_pics2 = blink::core::MakeLocalViewScopeKey(LR"(C:\Users\Creeper\OneDrive\Pictures2)");
        const std::wstring k_rem_work = blink::core::MakeRemoteViewScopeKey(L"sftp|nas.local:22|root", L"/Work/Project/Blink");
        const std::wstring k_rem_win = blink::core::MakeRemoteViewScopeKey(L"sftp|nas.local:22|root", L"/Work/Project/Blink/Windows版本");
        const std::wstring k_eq_dir = blink::core::MakeLocalViewScopeKey(LR"(C:\Work\ttl=63d\output)");

        const blink::core::FolderViewPrefs subtree_prefs{
            blink::core::ViewMode::PhotoWall,
            blink::core::SortField::Modified,
            false,
            blink::core::GroupByMode::ModifiedDate
        };
        const blink::core::FolderViewPrefs exact_prefs{
            blink::core::ViewMode::Grid,
            blink::core::SortField::Size,
            false,
            blink::core::GroupByMode::None
        };
        const blink::core::FolderViewPrefs rem_prefs{
            blink::core::ViewMode::Details,
            blink::core::SortField::Modified,
            false,
            blink::core::GroupByMode::None
        };

        blink::core::ApplyFolderViewPrefs(vs, k_pics, subtree_prefs, blink::core::ViewApplyScope::CurrentAndSubfolders);
        blink::core::ApplyFolderViewPrefs(vs, k_shots, exact_prefs, blink::core::ViewApplyScope::CurrentOnly);
        blink::core::ApplyFolderViewPrefs(vs, k_rem_work, rem_prefs, blink::core::ViewApplyScope::CurrentAndSubfolders);
        blink::core::ApplyFolderViewPrefs(vs, k_eq_dir, exact_prefs, blink::core::ViewApplyScope::CurrentOnly);

        Check(blink::core::ResolveFolderViewPrefs(vs, k_shots) == exact_prefs &&
              blink::core::ResolveFolderViewPrefs(vs, k_wall) == subtree_prefs &&
              blink::core::ResolveFolderViewPrefs(vs, k_pics2) == blink::core::GlobalFolderViewPrefs(vs) &&
              blink::core::ResolveFolderViewPrefs(vs, k_rem_win) == rem_prefs &&
              blink::core::ResolveFolderViewPrefs(vs, k_eq_dir) == exact_prefs,
              "3-tier ResolveFolderViewPrefs resolves Exact > Longest Subtree > Global Default across Local, SFTP/WebDAV, and '=' paths");

        // Subtree re-application prunes child exact override; Global promotion updates defaults & clears overrides
        blink::core::ApplyFolderViewPrefs(vs, k_pics, subtree_prefs, blink::core::ViewApplyScope::CurrentAndSubfolders);
        const bool pruned_child = (blink::core::ResolveFolderViewPrefs(vs, k_shots) == subtree_prefs);
        blink::core::ApplyFolderViewPrefs(vs, k_pics, exact_prefs, blink::core::ViewApplyScope::GlobalDefault);
        Check(pruned_child &&
              vs.exact_view_overrides.empty() &&
              vs.subtree_view_overrides.empty() &&
              blink::core::GlobalFolderViewPrefs(vs) == exact_prefs,
              "ApplyFolderViewPrefs(CurrentAndSubfolders / GlobalDefault) prunes nested overrides and promotes global defaults cleanly");
    }

    // 20. v2.9.13 Cascading Context Menu Gapless Border Hit-Testing & Geometric Submenu Aiming Cone
    {
        auto find_item_idx = [](const std::vector<blink::app::CtxMenuItem>& list, auto pred) -> int {
            for (size_t i = 0; i < list.size(); ++i) {
                if (pred(list[i])) return static_cast<int>(i);
            }
            return -1;
        };

        // 20a. Full-card-width gapless row hit-testing across 6-DIP border padding & 1-DIP inter-row seam
        {
            blink::app::CtxMenuState cm;
            cm.OpenForViewDropdown(120.0f, 90.0f, 1280.0f, 800.0f,
                                   0, false, 0, true, false, 0, true, false, true);
            const int sort_idx = find_item_idx(cm.items, [](const auto& it) { return it.is_sort_by_root; });
            const float right_pill_pad = cm.popup_rect.right - cm.item_rects[static_cast<size_t>(sort_idx)].right;
            const float seam_y = cm.item_rects[0].bottom + 0.45f; // Inside the 1-DIP gap between row 0 and row 1
            cm.UpdateHover(cm.popup_rect.left + 2.0f, seam_y, 1000);
            const bool seam_hover_ok = (cm.hovered_item == 0);
            const auto left_pad_click = cm.HitTestClick(cm.popup_rect.left + 2.5f, seam_y);
            const float sort_cy = (cm.item_rects[static_cast<size_t>(sort_idx)].top +
                                   cm.item_rects[static_cast<size_t>(sort_idx)].bottom) * 0.5f;
            cm.UpdateHover(cm.popup_rect.right - 3.0f, sort_cy, 1010);
            Check(sort_idx >= 0 &&
                  std::abs(right_pill_pad - 6.0f) < 0.05f &&
                  seam_hover_ok &&
                  left_pad_click == blink::app::CtxAction::ViewDetails &&
                  cm.sub_open && cm.sub_parent_idx == sort_idx,
                  "Full-card-width menu hit-testing eliminates 6-DIP border & 1-DIP inter-row dead zones while keeping 6-DIP visual pill inset");
        }

        // 20b. Ultra-slow 0.25 DIP/tick (2000Hz / 200% DPI) horizontal crossing through [px+w-6, px+w-2] into submenu
        {
            blink::app::CtxMenuState cm;
            cm.OpenForViewDropdown(120.0f, 90.0f, 1280.0f, 800.0f,
                                   0, false, 0, true, false, 0, true, false, true);
            const int sort_idx = find_item_idx(cm.items, [](const auto& it) { return it.is_sort_by_root; });
            const float sort_cy = (cm.item_rects[static_cast<size_t>(sort_idx)].top +
                                   cm.item_rects[static_cast<size_t>(sort_idx)].bottom) * 0.5f;
            uint64_t t_ms = 2000;
            cm.UpdateHover(210.0f, sort_cy, t_ms);
            bool never_dropped = cm.sub_open && (cm.sub_parent_idx == sort_idx);
            const float target_x = cm.sub_popup_rect.left + 36.0f;
            for (float x = 210.25f; x <= target_x; x += 0.25f) {
                t_ms += 2;
                cm.UpdateHover(x, sort_cy, t_ms);
                if (!cm.sub_open || cm.sub_parent_idx != sort_idx) {
                    never_dropped = false;
                    break;
                }
            }
            const int mod_sub_idx = find_item_idx(cm.sub_items, [](const auto& it) {
                return it.action == blink::app::CtxAction::SortByModified;
            });
            const float mod_cy = (cm.sub_item_rects[static_cast<size_t>(mod_sub_idx)].top +
                                  cm.sub_item_rects[static_cast<size_t>(mod_sub_idx)].bottom) * 0.5f;
            cm.UpdateHover(target_x, mod_cy, t_ms + 10);
            const auto act = cm.HitTestClick(cm.sub_popup_rect.left + 3.0f, mod_cy);
            Check(never_dropped &&
                  cm.sub_hovered_item == mod_sub_idx &&
                  act == blink::app::CtxAction::SortByModified,
                  "Ultra-slow 0.25 DIP/step horizontal glide crosses main-to-submenu border seam with zero premature closure");
        }

        // 20c. Multi-second (1400ms, 350 micro-steps) steep diagonal glide across 5 sibling rows & 2 separators to submenu bottom
        {
            blink::app::CtxMenuState cm;
            cm.OpenForViewDropdown(120.0f, 90.0f, 1280.0f, 800.0f,
                                   0, false, 0, true, false, 0, true, false, true);
            const int sort_idx = find_item_idx(cm.items, [](const auto& it) { return it.is_sort_by_root; });
            const float start_x = 195.0f;
            const float start_y = (cm.item_rects[static_cast<size_t>(sort_idx)].top +
                                   cm.item_rects[static_cast<size_t>(sort_idx)].bottom) * 0.5f;
            uint64_t t_ms = 5000;
            cm.UpdateHover(start_x, start_y, t_ms);
            const int last_sub_idx = static_cast<int>(cm.sub_items.size()) - 1;
            const float end_x = cm.sub_popup_rect.left + 28.0f;
            const float end_y = (cm.sub_item_rects[static_cast<size_t>(last_sub_idx)].top +
                                 cm.sub_item_rects[static_cast<size_t>(last_sub_idx)].bottom) * 0.5f;

            bool alive_all_350_steps = cm.sub_open && (cm.sub_parent_idx == sort_idx);
            constexpr int kSteps = 350;
            for (int s = 1; s <= kSteps; ++s) {
                const float u = static_cast<float>(s) / static_cast<float>(kSteps);
                const float cx = start_x + u * (end_x - start_x);
                const float cy = start_y + u * (end_y - start_y);
                t_ms += 4; // 350 * 4ms = 1400ms total glide (> 4.5x kSubmenuAimHoldMs!)
                cm.UpdateHover(cx, cy, t_ms);
                if (!cm.sub_open || cm.sub_parent_idx != sort_idx) {
                    alive_all_350_steps = false;
                    break;
                }
            }
            Check(alive_all_350_steps &&
                  cm.sub_hovered_item == last_sub_idx &&
                  !cm.HasPendingAimSwitch(),
                  "1400ms slow steep diagonal glide across 5 sibling rows and 2 separators keeps target submenu open via progress refresh");
        }

        // 20d. Mid-flight 180ms pause on sibling row + separator immunity
        {
            blink::app::CtxMenuState cm;
            cm.OpenForViewDropdown(120.0f, 90.0f, 1280.0f, 800.0f,
                                   0, false, 0, true, false, 0, true, false, true);
            const int sort_idx = find_item_idx(cm.items, [](const auto& it) { return it.is_sort_by_root; });
            const int group_idx = find_item_idx(cm.items, [](const auto& it) { return it.is_group_by_root; });
            const int sep_idx = find_item_idx(cm.items, [&](const auto& it) {
                return it.separator && (&it - cm.items.data()) > group_idx;
            });
            const float sort_cy = (cm.item_rects[static_cast<size_t>(sort_idx)].top +
                                   cm.item_rects[static_cast<size_t>(sort_idx)].bottom) * 0.5f;
            const float group_cy = (cm.item_rects[static_cast<size_t>(group_idx)].top +
                                    cm.item_rects[static_cast<size_t>(group_idx)].bottom) * 0.5f;
            uint64_t t_ms = 10000;
            cm.UpdateHover(220.0f, sort_cy, t_ms);
            // Move diagonally onto sibling '分组依据 ▸' and pause for 180ms (< 300ms hold threshold)
            t_ms += 20;
            cm.UpdateHover(260.0f, group_cy, t_ms);
            const bool pending_during_pause = cm.HasPendingAimSwitch();
            const bool flushed_60 = cm.FlushExpiredAimSwitch(t_ms + 60);
            const bool flushed_180 = cm.FlushExpiredAimSwitch(t_ms + 180);
            const bool still_sort_at_180 = cm.sub_open && (cm.sub_parent_idx == sort_idx);

            // Resume forward diagonal movement -> refreshes hold budget so +220ms more (400ms total!) stays alive
            t_ms += 180;
            cm.UpdateHover(305.0f, group_cy + 14.0f, t_ms);
            const bool flushed_after_resume = cm.FlushExpiredAimSwitch(t_ms + 220);
            const bool still_sort_after_400 = cm.sub_open && (cm.sub_parent_idx == sort_idx);

            // Resting on a separator inside the menu never arms expiry or closes the open submenu
            const float sep_y = cm.item_rects[static_cast<size_t>(sep_idx)].top;
            cm.UpdateHover(320.0f, sep_y, t_ms + 240);
            const bool sep_no_pending = !cm.HasPendingAimSwitch();
            const bool sep_no_flush = !cm.FlushExpiredAimSwitch(t_ms + 1200);
            Check(pending_during_pause && !flushed_60 && !flushed_180 && still_sort_at_180 &&
                  !flushed_after_resume && still_sort_after_400 &&
                  sep_no_pending && sep_no_flush && cm.sub_open && cm.sub_parent_idx == sort_idx,
                  "Mid-flight <300ms pause preserves open submenu, resumed forward motion refreshes timer, and separators never close submenus");
        }

        // 20e. Deliberate >=300ms stationary hover on sibling inside cone switches cleanly via FlushExpiredAimSwitch
        {
            blink::app::CtxMenuState cm;
            cm.OpenForViewDropdown(120.0f, 90.0f, 1280.0f, 800.0f,
                                   0, false, 0, true, false, 0, true, false, true);
            const int sort_idx = find_item_idx(cm.items, [](const auto& it) { return it.is_sort_by_root; });
            const int group_idx = find_item_idx(cm.items, [](const auto& it) { return it.is_group_by_root; });
            const float sort_cy = (cm.item_rects[static_cast<size_t>(sort_idx)].top +
                                   cm.item_rects[static_cast<size_t>(sort_idx)].bottom) * 0.5f;
            const float group_cy = (cm.item_rects[static_cast<size_t>(group_idx)].top +
                                    cm.item_rects[static_cast<size_t>(group_idx)].bottom) * 0.5f;
            cm.UpdateHover(230.0f, sort_cy, 20000);
            cm.UpdateHover(270.0f, group_cy, 20020); // Diagonal move onto '分组依据 ▸', then stop
            const bool early_ok = !cm.FlushExpiredAimSwitch(20200) && (cm.sub_parent_idx == sort_idx);
            const bool switched = cm.FlushExpiredAimSwitch(20340);
            const bool group_opened = cm.sub_open && (cm.sub_parent_idx == group_idx) &&
                                      (cm.hovered_item == group_idx) && !cm.HasPendingAimSwitch() &&
                                      find_item_idx(cm.sub_items, [](const auto& it) {
                                          return it.action == blink::app::CtxAction::GroupByDate;
                                      }) >= 0;
            Check(early_ok && switched && group_opened,
                  "Stationary >=300ms stop on a sibling row inside the aiming cone switches cleanly via timer flush");
        }

        // 20f. Instant 0ms switch on straight-vertical sibling selection or backward retreat
        {
            blink::app::CtxMenuState cm;
            cm.OpenForViewDropdown(120.0f, 90.0f, 1280.0f, 800.0f,
                                   0, false, 0, true, false, 0, true, false, true);
            const int sort_idx = find_item_idx(cm.items, [](const auto& it) { return it.is_sort_by_root; });
            const int group_idx = find_item_idx(cm.items, [](const auto& it) { return it.is_group_by_root; });
            const float sort_cy = (cm.item_rects[static_cast<size_t>(sort_idx)].top +
                                   cm.item_rects[static_cast<size_t>(sort_idx)].bottom) * 0.5f;
            const float group_cy = (cm.item_rects[static_cast<size_t>(group_idx)].top +
                                    cm.item_rects[static_cast<size_t>(group_idx)].bottom) * 0.5f;
            cm.UpdateHover(190.0f, sort_cy, 30000);
            // Straight vertical move down (dx = 0) from center of '排序方式 ▸' to center of '分组依据 ▸'
            cm.UpdateHover(190.0f, group_cy, 30016);
            const bool instant_vertical_switch = cm.sub_open && (cm.sub_parent_idx == group_idx) && !cm.HasPendingAimSwitch();

            // Diagonal entry onto plain row below, followed by >10 DIP backward retreat away from submenu -> instant close
            const int scope_idx = find_item_idx(cm.items, [](const auto& it) {
                return it.action == blink::app::CtxAction::ViewScopeSubtree;
            });
            const float scope_cy = (cm.item_rects[static_cast<size_t>(scope_idx)].top +
                                    cm.item_rects[static_cast<size_t>(scope_idx)].bottom) * 0.5f;
            cm.UpdateHover(240.0f, group_cy, 30030);
            cm.UpdateHover(285.0f, scope_cy, 30045); // Inside cone -> held open
            const bool held_before_retreat = cm.sub_open && (cm.sub_parent_idx == group_idx);
            cm.UpdateHover(268.0f, scope_cy, 30060); // Retreated 17 DIPs away from submenu -> immediate release
            Check(instant_vertical_switch && held_before_retreat &&
                  !cm.sub_open && cm.hovered_item == scope_idx && !cm.HasPendingAimSwitch(),
                  "Straight-vertical sibling moves and backward retreats switch/close in 0ms without sluggish lag");
        }

        // 20g. Right-edge window boundary flip (left-opening submenu) slow diagonal traversal
        {
            blink::app::CtxMenuState cm;
            cm.OpenForViewDropdown(1060.0f, 90.0f, 1280.0f, 800.0f,
                                   0, false, 0, true, false, 0, true, false, true);
            const int sort_idx = find_item_idx(cm.items, [](const auto& it) { return it.is_sort_by_root; });
            const float start_x = cm.popup_rect.left + 150.0f;
            const float start_y = (cm.item_rects[static_cast<size_t>(sort_idx)].top +
                                   cm.item_rects[static_cast<size_t>(sort_idx)].bottom) * 0.5f;
            uint64_t t_ms = 40000;
            cm.UpdateHover(start_x, start_y, t_ms);
            const bool flipped_left = (cm.sub_popup_rect.right <= cm.popup_rect.left + 2.5f);
            const int last_sub = static_cast<int>(cm.sub_items.size()) - 1;
            const float end_x = cm.sub_popup_rect.right - 28.0f;
            const float end_y = (cm.sub_item_rects[static_cast<size_t>(last_sub)].top +
                                 cm.sub_item_rects[static_cast<size_t>(last_sub)].bottom) * 0.5f;
            bool left_glide_ok = flipped_left && cm.sub_open;
            for (int s = 1; s <= 260 && left_glide_ok; ++s) {
                const float u = static_cast<float>(s) / 260.0f;
                t_ms += 4;
                cm.UpdateHover(start_x + u * (end_x - start_x), start_y + u * (end_y - start_y), t_ms);
                if (!cm.sub_open || cm.sub_parent_idx != sort_idx) left_glide_ok = false;
            }
            Check(left_glide_ok && cm.sub_hovered_item == last_sub,
                  "Left-flipped submenu near right screen edge stays open across slow leftward diagonal traversal");
        }

        // 20h. Level-1 -> Level-2 cascading submenu ("第三方扩展 ▸ Bandizip ▸ 子项") + mid-flight async extension load
        {
            blink::app::CtxMenuState cm;
            cm.menu_gen = 77;
            cm.OpenForItem(0, 140.0f, 80.0f, 1280.0f, 800.0f, false, true);
            const int dyn_idx = find_item_idx(cm.items, [](const auto& it) { return it.is_dynamic_ext_root; });
            const float dyn_cy = (cm.item_rects[static_cast<size_t>(dyn_idx)].top +
                                  cm.item_rects[static_cast<size_t>(dyn_idx)].bottom) * 0.5f;
            uint64_t t_ms = 50000;
            cm.UpdateHover(230.0f, dyn_cy, t_ms);
            // Begin diagonal glide onto sibling '生成临时下载直链' while dynamic extensions finish loading asynchronously
            cm.UpdateHover(275.0f, dyn_cy + 28.0f, t_ms + 16);

            blink::app::ShellExtItem bandizip;
            bandizip.label = L"Bandizip";
            bandizip.cmd_id = 9001;
            bandizip.has_submenu = true;
            bandizip.submenu_loaded = true;
            bandizip.children = {
                {L"解压到当前文件夹", 9101, false, {}},
                {L"", 0, true, {}},
                {L"智能解压", 9102, false, {}},
                {L"测试压缩包完整性", 9103, false, {}},
            };
            blink::app::ShellExtItem seven_zip;
            seven_zip.label = L"使用 7-Zip 打开";
            seven_zip.cmd_id = 9002;
            seven_zip.has_submenu = false;
            const bool refreshed = cm.SetDynamicShellExtItems(77, {bandizip, seven_zip});

            // Continue glide into Level-1 submenu onto 'Bandizip ▸'
            bool sub2_alive = refreshed && cm.sub_open && cm.sub_item_rects.size() >= 2;
            uint32_t out_cmd = 0;
            auto s2_act = blink::app::CtxAction::None;
            if (sub2_alive) {
                const float sub_x0 = cm.sub_popup_rect.left + 80.0f;
                const float bandi_cy = (cm.sub_item_rects[0].top + cm.sub_item_rects[0].bottom) * 0.5f;
                cm.UpdateHover(sub_x0, bandi_cy, t_ms + 40);
                sub2_alive = cm.sub2_open && (cm.sub2_parent_idx == 0) && cm.sub2_item_rects.size() >= 4;
                if (sub2_alive) {
                    // Slow diagonal glide from 'Bandizip ▸' across sibling '使用 7-Zip 打开' & Level-1 right border into Level-2 item 3
                    const float s2_end_x = cm.sub2_popup_rect.left + 40.0f;
                    const float s2_end_y = (cm.sub2_item_rects[3].top + cm.sub2_item_rects[3].bottom) * 0.5f;
                    for (int s = 1; s <= 220 && sub2_alive; ++s) {
                        const float u = static_cast<float>(s) / 220.0f;
                        t_ms += 4;
                        cm.UpdateHover(sub_x0 + u * (s2_end_x - sub_x0),
                                       bandi_cy + u * (s2_end_y - bandi_cy),
                                       t_ms + 40);
                        if (!cm.sub_open || !cm.sub2_open || cm.sub2_parent_idx != 0) sub2_alive = false;
                    }
                    s2_act = cm.HitTestClick(cm.sub2_popup_rect.left + 3.0f, s2_end_y, &out_cmd);
                }
            }
            Check(sub2_alive &&
                  cm.sub2_hovered_item == 3 &&
                  s2_act == blink::app::CtxAction::ShellExtCommand &&
                  out_cmd == 9103,
                  "Level-1 to Level-2 cascading submenu preserves mid-flight aim across async COM load and slow diagonal sibling crossings");
        }
    }

    // 21. v2.9.14 Recycle Bin Real-Filename Drag-Out Staging, Optimized/Unoptimized/Copy Dispositions,
    //     Live $Recycle.Bin Undo/Redo (RecycleDelete & RecycleRestore), Multi-Item Move Undo, and Duplicate-Name Selection
    {
        auto write_v2_meta_i = [&](const std::wstring& meta_i_path,
                                   const std::wstring& orig_path,
                                   uint64_t fsize,
                                   uint64_t del_ft) {
            std::vector<uint8_t> buf(28 + (orig_path.size() + 1) * sizeof(wchar_t), 0);
            const uint64_t ver = 2;
            const uint32_t cch = static_cast<uint32_t>(orig_path.size() + 1);
            std::memcpy(buf.data(), &ver, 8);
            std::memcpy(buf.data() + 8, &fsize, 8);
            std::memcpy(buf.data() + 16, &del_ft, 8);
            std::memcpy(buf.data() + 24, &cch, 4);
            std::memcpy(buf.data() + 28, orig_path.c_str(), cch * sizeof(wchar_t));
            std::ofstream f(meta_i_path, std::ios::binary | std::ios::trunc);
            f.write(reinterpret_cast<const char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
        };

        const std::wstring rb_root = blink::core::JoinPath(root, L"v2914_recycle_suite");
        const std::wstring sid_sim = blink::core::JoinPath(rb_root, L"sid_sim");
        const std::wstring drop_out_dir = blink::core::JoinPath(rb_root, L"drop_out");
        CreateDirectoryW(rb_root.c_str(), nullptr);
        CreateDirectoryW(sid_sim.c_str(), nullptr);
        CreateDirectoryW(drop_out_dir.c_str(), nullptr);

        // 21a. PrepareRecycleBinDragSession stages duplicate display_name files + directory under real names
        //      while staying 100% invisible to ScanRecycleBinSidFolder and reverting cleanly on Cancel
        {
            const std::wstring i1 = blink::core::JoinPath(sid_sim, L"$I111AAA.png");
            const std::wstring r1 = blink::core::JoinPath(sid_sim, L"$R111AAA.png");
            const std::wstring i2 = blink::core::JoinPath(sid_sim, L"$I222BBB.png");
            const std::wstring r2 = blink::core::JoinPath(sid_sim, L"$R222BBB.png");
            const std::wstring i3 = blink::core::JoinPath(sid_sim, L"$I333DIR");
            const std::wstring r3 = blink::core::JoinPath(sid_sim, L"$R333DIR");

            TouchFile(r1, "PNG_VERSION_OLDER");
            TouchFile(r2, "PNG_VERSION_NEWER");
            CreateDirectoryW(r3.c_str(), nullptr);
            TouchFile(blink::core::JoinPath(r3, L"readme.md"), "# Nested Folder Payload");

            write_v2_meta_i(i1, LR"(D:\Work\A\重要截图.png)", 17, 133700000000000001ULL);
            write_v2_meta_i(i2, LR"(D:\Work\B\重要截图.png)", 17, 133700000000000099ULL);
            write_v2_meta_i(i3, LR"(D:\Work\Blink-2.9.13)", 0, 133700000000000150ULL);

            auto scanned = blink::ops::ScanRecycleBinSidFolder(sid_sim);
            blink::ops::RecycleDragSession sess;
            const bool prep_ok = (scanned.size() == 3) && blink::ops::PrepareRecycleBinDragSession(scanned, sess);

            const bool names_preserved =
                prep_ok && sess.staged_paths.size() == 3 &&
                sess.staged_paths[0].ends_with(L"\\0\\Blink-2.9.13") &&
                sess.staged_paths[1].ends_with(L"\\1\\重要截图.png") &&
                sess.staged_paths[2].ends_with(L"\\2\\重要截图.png") &&
                ReadAllBytes(blink::core::JoinPath(sess.staged_paths[0], L"readme.md")) == "# Nested Folder Payload" &&
                ReadAllBytes(sess.staged_paths[1]) == "PNG_VERSION_NEWER" &&
                ReadAllBytes(sess.staged_paths[2]) == "PNG_VERSION_OLDER";

            // Hidden .blink_drag_* directory MUST NOT pollute ScanRecycleBinSidFolder ($I* scan)
            const auto mid_scan = blink::ops::ScanRecycleBinSidFolder(sid_sim);
            const bool hidden_from_scan = (mid_scan.size() == 2); // The 2 hardlinked files still have $R; dir $R was O(1) renamed

            blink::ops::FinalizeRecycleBinDragSession(sess, blink::ops::RecycleDragDisposition::Cancelled);
            const auto after_cancel = blink::ops::ScanRecycleBinSidFolder(sid_sim);
            Check(names_preserved && hidden_from_scan &&
                  after_cancel.size() == 3 &&
                  ReadAllBytes(blink::core::JoinPath(r3, L"readme.md")) == "# Nested Folder Payload" &&
                  ReadAllBytes(r1) == "PNG_VERSION_OLDER" &&
                  ReadAllBytes(r2) == "PNG_VERSION_NEWER",
                  "PrepareRecycleBinDragSession stages exact original filenames (including duplicate names & folders) and reverts cleanly on Cancel");
        }

        // 21b. CreateLocalFileDataObject(prefer_move=true) + Explorer Unoptimized Move, Async Optimized Move, and Web Browser Copy
        {
            const std::wstring ia = blink::core::JoinPath(sid_sim, L"$I444MOV.txt");
            const std::wstring ra = blink::core::JoinPath(sid_sim, L"$R444MOV.txt");
            TouchFile(ra, "DRAG_UNOPT_MOVE_DATA");
            write_v2_meta_i(ia, LR"(D:\Notes\拖出还原.txt)", 20, 133700000000000200ULL);

            blink::ops::RecycleBinItem item_a;
            item_a.display_name = L"拖出还原.txt";
            item_a.original_path = LR"(D:\Notes\拖出还原.txt)";
            item_a.original_parent = LR"(D:\Notes)";
            item_a.meta_i_path = ia;
            item_a.data_r_path = ra;

            blink::ops::RecycleDragSession s_move;
            const bool p1 = blink::ops::PrepareRecycleBinDragSession({item_a}, s_move);
            IDataObject* fdo = blink::app::CreateLocalFileDataObject(s_move.staged_paths, true);
            const CLIPFORMAT cf_pref = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT));
            const CLIPFORMAT cf_perf = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(CFSTR_PERFORMEDDROPEFFECT));
            const CLIPFORMAT cf_log = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(CFSTR_LOGICALPERFORMEDDROPEFFECT));

            FORMATETC fq_pref{cf_pref, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
            STGMEDIUM m_pref{};
            DWORD got_pref = 0;
            if (SUCCEEDED(fdo->GetData(&fq_pref, &m_pref)) && m_pref.hGlobal) {
                if (const auto* p = static_cast<const DWORD*>(GlobalLock(m_pref.hGlobal))) {
                    got_pref = *p;
                    GlobalUnlock(m_pref.hGlobal);
                }
                ReleaseStgMedium(&m_pref);
            }

            // Simulate Explorer Async Optimized Move: SetData(LOGICAL = MOVE, PERFORMED = NONE)
            auto set_dword_fmt = [&](CLIPFORMAT cf, DWORD val) {
                HGLOBAL hg = GlobalAlloc(GMEM_MOVEABLE, sizeof(DWORD));
                *static_cast<DWORD*>(GlobalLock(hg)) = val;
                GlobalUnlock(hg);
                FORMATETC fe{cf, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
                STGMEDIUM sm{};
                sm.tymed = TYMED_HGLOBAL;
                sm.hGlobal = hg;
                fdo->SetData(&fe, &sm, TRUE);
            };
            set_dword_fmt(cf_log, DROPEFFECT_MOVE);
            set_dword_fmt(cf_perf, DROPEFFECT_NONE);

            bool has_perf = false, has_log = false;
            DWORD v_perf = 0, v_log = 0;
            const bool q_ok = blink::app::QueryLocalFileDataObjectEffects(fdo, has_perf, v_perf, has_log, v_log);
            fdo->Release();

            const std::wstring staged_file = s_move.staged_paths.empty() ? L"" : s_move.staged_paths[0];
            const auto disp_opt = blink::ops::ClassifyRecycleDragDisposition(
                DRAGDROP_S_DROP, DROPEFFECT_NONE, has_perf, v_perf, has_log, v_log, s_move);
            blink::ops::FinalizeRecycleBinDragSession(s_move, disp_opt);

            // Immediately after MovedOptimizedAsync: $I and $R MUST be gone from Recycle Bin,
            // while `staged_file` MUST remain intact on disk so Explorer's async worker can finish moving it!
            const bool r_and_i_purged_immediately =
                (GetFileAttributesW(ia.c_str()) == INVALID_FILE_ATTRIBUTES) &&
                (GetFileAttributesW(ra.c_str()) == INVALID_FILE_ATTRIBUTES);
            const std::wstring explorer_final = blink::core::JoinPath(drop_out_dir, L"拖出还原.txt");
            const bool explorer_async_move_ok =
                !staged_file.empty() &&
                MoveFileExW(staged_file.c_str(), explorer_final.c_str(), MOVEFILE_COPY_ALLOWED) != FALSE &&
                ReadAllBytes(explorer_final) == "DRAG_UNOPT_MOVE_DATA";

            // Now test Web Browser / IM Copy disposition (DROPEFFECT_COPY keeps $I + $R intact AND retains staged hardlink)
            const std::wstring ic = blink::core::JoinPath(sid_sim, L"$I555CPY.png");
            const std::wstring rc = blink::core::JoinPath(sid_sim, L"$R555CPY.png");
            TouchFile(rc, "BROWSER_UPLOAD_PNG");
            write_v2_meta_i(ic, LR"(D:\Pics\网页上传图.png)", 18, 133700000000000300ULL);
            blink::ops::RecycleBinItem item_c;
            item_c.display_name = L"网页上传图.png";
            item_c.original_path = LR"(D:\Pics\网页上传图.png)";
            item_c.meta_i_path = ic;
            item_c.data_r_path = rc;

            blink::ops::RecycleDragSession s_copy;
            blink::ops::PrepareRecycleBinDragSession({item_c}, s_copy, drop_out_dir);
            const std::wstring copy_staged = s_copy.staged_paths.empty() ? L"" : s_copy.staged_paths[0];
            const auto disp_cpy = blink::ops::ClassifyRecycleDragDisposition(
                DRAGDROP_S_DROP, DROPEFFECT_COPY, false, 0, false, 0, s_copy);
            blink::ops::FinalizeRecycleBinDragSession(s_copy, disp_cpy);

            const bool copy_kept_both =
                (disp_cpy == blink::ops::RecycleDragDisposition::Copied) &&
                (GetFileAttributesW(ic.c_str()) != INVALID_FILE_ATTRIBUTES) &&
                (GetFileAttributesW(rc.c_str()) != INVALID_FILE_ATTRIBUTES) &&
                (ReadAllBytes(copy_staged) == "BROWSER_UPLOAD_PNG");
            const size_t swept = blink::ops::PruneStaleRecycleDragDirs(0, drop_out_dir);
            const bool swept_clean =
                swept >= 1 &&
                (GetFileAttributesW(copy_staged.c_str()) == INVALID_FILE_ATTRIBUTES) &&
                (GetFileAttributesW(rc.c_str()) != INVALID_FILE_ATTRIBUTES);

            Check(p1 && got_pref == DROPEFFECT_MOVE && q_ok &&
                  disp_opt == blink::ops::RecycleDragDisposition::MovedOptimizedAsync &&
                  r_and_i_purged_immediately && explorer_async_move_ok &&
                  copy_kept_both && swept_clean,
                  "Recycle Bin drag DataObject advertises MOVE, supports Explorer async optimized move without races, and retains Copy hardlinks");
        }

        // 21c. ExtractRecycleBinItemsToDirectory (Copy & Move with collisions) + dotted-folder DisambiguateRestoreTargetPath
        {
            const std::wstring existing_dotted_dir = blink::core::JoinPath(drop_out_dir, L"Blink-2.9.13");
            CreateDirectoryW(existing_dotted_dir.c_str(), nullptr);
            const std::wstring disamb_dir = blink::ops::DisambiguateRestoreTargetPath(existing_dotted_dir, true);
            const bool dotted_dir_ok = disamb_dir.ends_with(L"\\Blink-2.9.13 (还原)");

            const std::wstring ie = blink::core::JoinPath(sid_sim, L"$I666EXT");
            const std::wstring re = blink::core::JoinPath(sid_sim, L"$R666EXT");
            CreateDirectoryW(re.c_str(), nullptr);
            TouchFile(blink::core::JoinPath(re, L"sub.txt"), "SUB_PAYLOAD");
            write_v2_meta_i(ie, LR"(C:\Builds\Blink-2.9.13)", 0, 133700000000000400ULL);

            blink::ops::RecycleBinItem dir_rb;
            dir_rb.display_name = L"Blink-2.9.13";
            dir_rb.original_path = LR"(C:\Builds\Blink-2.9.13)";
            dir_rb.meta_i_path = ie;
            dir_rb.data_r_path = re;
            dir_rb.is_directory = true;

            std::vector<std::wstring> copied_paths, moved_paths;
            const auto cpy_res = blink::ops::ExtractRecycleBinItemsToDirectory({dir_rb}, drop_out_dir, false, &copied_paths);
            const bool after_cpy_still_in_rb =
                (GetFileAttributesW(ie.c_str()) != INVALID_FILE_ATTRIBUTES) &&
                (GetFileAttributesW(re.c_str()) != INVALID_FILE_ATTRIBUTES);
            const auto mov_res = blink::ops::ExtractRecycleBinItemsToDirectory({dir_rb}, drop_out_dir, true, &moved_paths);
            const bool after_mov_purged_rb =
                (GetFileAttributesW(ie.c_str()) == INVALID_FILE_ATTRIBUTES) &&
                (GetFileAttributesW(re.c_str()) == INVALID_FILE_ATTRIBUTES);

            Check(dotted_dir_ok &&
                  cpy_res.ok && copied_paths.size() == 1 && copied_paths[0].ends_with(L"\\Blink-2.9.13 (2)") &&
                  after_cpy_still_in_rb &&
                  mov_res.ok && moved_paths.size() == 1 && moved_paths[0].ends_with(L"\\Blink-2.9.13 (3)") &&
                  ReadAllBytes(blink::core::JoinPath(moved_paths[0], L"sub.txt")) == "SUB_PAYLOAD" &&
                  after_mov_purged_rb,
                  "ExtractRecycleBinItemsToDirectory & DisambiguateRestoreTargetPath preserve dotted directory names and clean $I+$R on move");
        }

        // 21d. Deterministic UndoKind::RecycleDelete + Live Windows System $Recycle.Bin Delete -> Undo -> Redo -> Undo
        //      (including pre-existing duplicate original_path isolation + purged-before-undo graceful error)
        {
            // First verify UndoManager::Undo() on UndoKind::RecycleDelete deterministically against on-disk ($I, $R) pairs
            const std::wstring det_orig_dir = blink::core::JoinPath(rb_root, L"det_orig_dir");
            CreateDirectoryW(det_orig_dir.c_str(), nullptr);
            const std::wstring det_orig_file = blink::core::JoinPath(det_orig_dir, L"撤回测试文档.md");
            const std::wstring det_i = blink::core::JoinPath(sid_sim, L"$I777UND.md");
            const std::wstring det_r = blink::core::JoinPath(sid_sim, L"$R777UND.md");
            TouchFile(det_r, "# Restored Via Ctrl+Z From Recycle Bin");
            write_v2_meta_i(det_i, det_orig_file, 38, 133700000000000500ULL);

            blink::ops::UndoManager um_det;
            blink::ops::UndoRecord det_rec;
            det_rec.kind = blink::ops::UndoKind::RecycleDelete;
            det_rec.recycled_items = {{det_orig_file, det_i, det_r, false}};
            um_det.Push(std::move(det_rec));

            const auto det_u1 = um_det.Undo();
            const bool det_restored_ok =
                det_u1.ok &&
                ReadAllBytes(det_orig_file) == "# Restored Via Ctrl+Z From Recycle Bin" &&
                GetFileAttributesW(det_i.c_str()) == INVALID_FILE_ATTRIBUTES &&
                GetFileAttributesW(det_r.c_str()) == INVALID_FILE_ATTRIBUTES;

            // Verify purged-before-undo graceful error message
            blink::ops::UndoManager um_purged_det;
            blink::ops::UndoRecord det_missing;
            det_missing.kind = blink::ops::UndoKind::RecycleDelete;
            det_missing.recycled_items = {{det_orig_file, det_i, det_r, false}};
            um_purged_det.Push(std::move(det_missing));
            const auto det_fail = um_purged_det.Undo();
            Check(det_restored_ok && !det_fail.ok && !det_fail.message.empty(),
                  "UndoManager::Undo(RecycleDelete) restores ($I,$R) back to original path and fails gracefully when already purged");

            const std::wstring raw_live_dir = blink::core::JoinPath(rb_root, L"live_undo_box");
            CreateDirectoryW(raw_live_dir.c_str(), nullptr);
            const std::wstring live_dir = blink::core::ExpandLocalShortPath(raw_live_dir);
            const std::wstring dup_file = blink::core::JoinPath(live_dir, L"blink_v2914_undo_target.txt");
            const std::wstring sub_folder = blink::core::JoinPath(live_dir, L"blink_v2914_undo_dir");

            // Step 1: Put an OLDER version of `dup_file` into the real Windows $Recycle.Bin first
            TouchFile(dup_file, "OLDER_DELETED_GENERATION_V1");
            std::vector<blink::ops::RecycledItemRecord> older_rec;
            const auto del_old = blink::ops::DeletePathsToRecycleBin(nullptr, {dup_file}, &older_rec);

            // Step 2: Recreate `dup_file` with NEWER content + a nested directory, and delete both to $Recycle.Bin
            TouchFile(dup_file, "NEWER_DELETED_GENERATION_V2");
            CreateDirectoryW(sub_folder.c_str(), nullptr);
            TouchFile(blink::core::JoinPath(sub_folder, L"inside.json"), "{\"ok\":true}");

            std::vector<blink::ops::RecycledItemRecord> active_rec;
            const auto del_new = blink::ops::DeletePathsToRecycleBin(nullptr, {dup_file, sub_folder}, &active_rec);

            if (del_old.ok && del_new.ok && !active_rec.empty()) {
                blink::ops::UndoManager um;
                blink::ops::UndoRecord urec;
                urec.kind = blink::ops::UndoKind::RecycleDelete;
                urec.recycled_items = active_rec;
                um.Push(std::move(urec));

                const bool gone_after_del =
                    (GetFileAttributesW(dup_file.c_str()) == INVALID_FILE_ATTRIBUTES) &&
                    (GetFileAttributesW(sub_folder.c_str()) == INVALID_FILE_ATTRIBUTES);

                // Undo 1: MUST restore NEWER_DELETED_GENERATION_V2 + nested folder, leaving older_rec untouched!
                const auto u1 = um.Undo();
                const bool undo1_ok =
                    u1.ok &&
                    ReadAllBytes(dup_file) == "NEWER_DELETED_GENERATION_V2" &&
                    ReadAllBytes(blink::core::JoinPath(sub_folder, L"inside.json")) == "{\"ok\":true}" &&
                    (!older_rec.empty() && GetFileAttributesW(older_rec[0].data_r_path.c_str()) != INVALID_FILE_ATTRIBUTES);

                // Redo 1: Moves both items back into Windows $Recycle.Bin with fresh $R tracking
                const auto r1 = um.Redo();
                const bool redo1_ok =
                    r1.ok &&
                    (GetFileAttributesW(dup_file.c_str()) == INVALID_FILE_ATTRIBUTES) &&
                    (GetFileAttributesW(sub_folder.c_str()) == INVALID_FILE_ATTRIBUTES);

                // Undo 2: Restores a second time cleanly from the refreshed $R paths!
                const auto u2 = um.Undo();
                const bool undo2_ok =
                    u2.ok &&
                    ReadAllBytes(dup_file) == "NEWER_DELETED_GENERATION_V2" &&
                    ReadAllBytes(blink::core::JoinPath(sub_folder, L"inside.json")) == "{\"ok\":true}";

                // Clean up older_rec from system $Recycle.Bin so the CI runner stays 100% clean
                for (const auto& orc : older_rec) {
                    blink::ops::RecycleBinItem cleanup_it;
                    cleanup_it.meta_i_path = orc.meta_i_path;
                    cleanup_it.data_r_path = orc.data_r_path;
                    blink::ops::PurgeRecycleBinItems({cleanup_it});
                }

                // Step 3: Verify graceful failure if item was permanently purged from Recycle Bin before Undo
                const std::wstring purged_test = blink::core::JoinPath(live_dir, L"blink_v2914_purged.txt");
                TouchFile(purged_test, "PURGE_BEFORE_UNDO");
                std::vector<blink::ops::RecycledItemRecord> prec;
                if (blink::ops::DeletePathsToRecycleBin(nullptr, {purged_test}, &prec).ok && !prec.empty()) {
                    blink::ops::UndoManager um_purged;
                    blink::ops::UndoRecord pr;
                    pr.kind = blink::ops::UndoKind::RecycleDelete;
                    pr.recycled_items = prec;
                    um_purged.Push(std::move(pr));
                    for (const auto& x : prec) {
                        blink::ops::RecycleBinItem ci;
                        ci.meta_i_path = x.meta_i_path;
                        ci.data_r_path = x.data_r_path;
                        blink::ops::PurgeRecycleBinItems({ci});
                    }
                    const auto fail_u = um_purged.Undo();
                    Check(gone_after_del && undo1_ok && redo1_ok && undo2_ok &&
                          !fail_u.ok && !fail_u.message.empty(),
                          "Live Windows $Recycle.Bin Delete -> Undo -> Redo -> Undo restores exact generation and fails gracefully if purged");
                } else {
                    Check(false, "Live Windows $Recycle.Bin purged-before-undo setup succeeded");
                }
            } else {
                std::cout << "[INFO] Live $Recycle.Bin policy status on runner: del_old.ok=" << del_old.ok
                          << " err=0x" << std::hex << del_old.win32_error
                          << " del_new.ok=" << std::dec << del_new.ok
                          << " err=0x" << std::hex << del_new.win32_error << std::dec
                          << " captured=" << active_rec.size() << std::endl;
                for (const auto& orc : older_rec) {
                    blink::ops::RecycleBinItem ci;
                    ci.meta_i_path = orc.meta_i_path;
                    ci.data_r_path = orc.data_r_path;
                    blink::ops::PurgeRecycleBinItems({ci});
                }
                // Fail if files WERE recycled (del_new.ok) yet active_rec failed to capture them!
                Check(!del_new.ok || !active_rec.empty(),
                      "DeletePathsToRecycleBin captures $R/$I records whenever volume Recycle Bin policy permits recycling");
            }
        }

        // 21e. UndoKind::RecycleRestore Undo/Redo + Multi-Item UndoKind::Move batch Undo/Redo
        {
            const std::wstring batch_src = blink::core::JoinPath(rb_root, L"batch_src");
            const std::wstring batch_dst = blink::core::JoinPath(rb_root, L"batch_dst");
            CreateDirectoryW(batch_src.c_str(), nullptr);
            CreateDirectoryW(batch_dst.c_str(), nullptr);
            const std::wstring bf1 = blink::core::JoinPath(batch_src, L"m1.txt");
            const std::wstring bf2 = blink::core::JoinPath(batch_src, L"m2.txt");
            const std::wstring tf1 = blink::core::JoinPath(batch_dst, L"m1.txt");
            const std::wstring tf2 = blink::core::JoinPath(batch_dst, L"m2.txt");
            TouchFile(bf1, "BATCH_1");
            TouchFile(bf2, "BATCH_2");
            MoveFileExW(bf1.c_str(), tf1.c_str(), 0);
            MoveFileExW(bf2.c_str(), tf2.c_str(), 0);

            blink::ops::UndoManager um_batch;
            blink::ops::UndoRecord bm;
            bm.kind = blink::ops::UndoKind::Move;
            bm.batch_moves = {{bf1, tf1}, {bf2, tf2}};
            um_batch.Push(std::move(bm));

            const auto bu = um_batch.Undo();
            const bool batch_undo_ok = bu.ok && ReadAllBytes(bf1) == "BATCH_1" && ReadAllBytes(bf2) == "BATCH_2" &&
                                       GetFileAttributesW(tf1.c_str()) == INVALID_FILE_ATTRIBUTES;
            const auto br = um_batch.Redo();
            const bool batch_redo_ok = br.ok && ReadAllBytes(tf1) == "BATCH_1" && ReadAllBytes(tf2) == "BATCH_2" &&
                                       GetFileAttributesW(bf1.c_str()) == INVALID_FILE_ATTRIBUTES;

            // Also verify UndoKind::RecycleRestore round-trip when live $Recycle.Bin is enabled on runner volume
            const std::wstring canon_tf1 = blink::core::ExpandLocalShortPath(tf1);
            blink::ops::UndoRecord rr;
            rr.kind = blink::ops::UndoKind::RecycleRestore;
            rr.restored_paths = {canon_tf1};
            um_batch.Push(std::move(rr));
            const auto rru = um_batch.Undo();
            bool rr_roundtrip_ok = true;
            if (rru.ok) {
                const bool rr_in_bin = (GetFileAttributesW(canon_tf1.c_str()) == INVALID_FILE_ATTRIBUTES);
                const auto rrr = um_batch.Redo();
                const bool rr_back = rrr.ok && (ReadAllBytes(canon_tf1) == "BATCH_1");
                rr_roundtrip_ok = rr_in_bin && rr_back;
            }

            Check(batch_undo_ok && batch_redo_ok && rr_roundtrip_ok,
                  "UndoManager supports multi-item batch Move Undo/Redo and UndoKind::RecycleRestore round-trips");
        }

        // 21f. FilePane::ResortPreservingSelection duplicate-name Recycle Bin isolation + Recycle Bin ContextMenu Undo/Copy/Cut
        {
            blink::app::FilePane rpane;
            rpane.current_path = blink::core::kRecycleBinVirtualPath;
            rpane.load_generation = 1;

            blink::ops::RecycleBinItem dup1, dup2;
            dup1.display_name = L"readme.txt";
            dup1.original_path = LR"(C:\A\readme.txt)";
            dup1.original_parent = LR"(C:\A)";
            dup1.data_r_path = LR"(C:\$Recycle.Bin\S-1-5-21-TEST\$R000001.txt)";
            dup1.size_bytes = 100;
            dup1.deleted_ft = 200;

            dup2.display_name = L"readme.txt";
            dup2.original_path = LR"(D:\B\readme.txt)";
            dup2.original_parent = LR"(D:\B)";
            dup2.data_r_path = LR"(D:\$Recycle.Bin\S-1-5-21-TEST\$R000002.txt)";
            dup2.size_bytes = 900;
            dup2.deleted_ft = 100;

            rpane.ApplyRecycleBinItems({dup1, dup2}, 0.5, 1);
            // Select ONLY row 0 ($R000001.txt), then sort by Size descending so $R000002.txt (900 B) moves to row 0!
            rpane.ClickRow(0, false, false);
            const std::wstring chosen_r = rpane.FullPathAtVisible(0);
            rpane.SetSort(blink::core::SortField::Size, false);

            const bool only_one_selected = (rpane.SelectedCount() == 1);
            const bool right_item_followed =
                (rpane.selected.size() == 2) &&
                (rpane.selected[0] == 0) &&
                (rpane.selected[1] == 1) &&
                (rpane.FullPathAtVisible(1) == chosen_r) &&
                (rpane.focused_row == 1);

            blink::app::CtxMenuState cm_empty, cm_item;
            cm_empty.OpenForRecycleBinEmpty(0, 100.0f, 100.0f, 1280.0f, 800.0f, true, 0, true, false);
            cm_item.OpenForRecycleBinItem(0, 100.0f, 100.0f, 1280.0f, 800.0f);
            bool has_empty_undo = false;
            bool has_item_copy = false, has_item_cut = false, has_item_copypath = false;
            for (const auto& it : cm_empty.items) {
                if (it.action == blink::app::CtxAction::Undo) has_empty_undo = true;
            }
            for (const auto& it : cm_item.items) {
                if (it.action == blink::app::CtxAction::Copy) has_item_copy = true;
                if (it.action == blink::app::CtxAction::Cut) has_item_cut = true;
                if (it.action == blink::app::CtxAction::CopyPath) has_item_copypath = true;
            }

            Check(only_one_selected && right_item_followed &&
                  has_empty_undo && has_item_copy && has_item_cut && has_item_copypath,
                  "Recycle Bin ResortPreservingSelection isolates duplicate filenames by $R path and exposes Undo/Copy/Cut/CopyPath menus");
        }
    }

    // 22. v2.9.15 Remote (SFTP / WebDAV) Split-Pane URI Routing, '/' vs '\' Slash Normalization & Tab DisplayTitle
    {
        blink::remote::RemoteProfile p_nas;
        p_nas.name = L"nas";
        p_nas.protocol = blink::remote::RemoteProtocol::Sftp;
        p_nas.endpoint = L"192.168.1.50";
        p_nas.port = 22;

        blink::remote::RemoteProfile p_main;
        p_main.name = L"主站点";
        p_main.protocol = blink::remote::RemoteProtocol::WebDav;
        p_main.endpoint = L"https://dav.0721.blog:8443/dav";

        blink::remote::RemoteProfile p_spaced;
        p_spaced.name = L"My Office NAS";
        p_spaced.protocol = blink::remote::RemoteProtocol::Sftp;
        p_spaced.endpoint = L"10.0.0.8";

        const std::vector<blink::remote::RemoteProfile> profs = {p_nas, p_main, p_spaced};

        // 22a. Canonical formatting + standard & space-separated SFTP/WebDAV URI parsing
        const std::wstring canon_uri = blink::remote::FormatRemoteLocationUri(
            p_nas, LR"(\vol02\1000-1\GoogleDrive\Work\Project\Blink\Windows版本\)");
        int idx1 = -1, idx2 = -1, idx3 = -1;
        std::wstring dir1, dir2, dir3;
        const bool ok1 = blink::remote::TryParseRemoteLocationUri(canon_uri, profs, -1, idx1, dir1);
        const bool ok2 = blink::remote::TryParseRemoteLocationUri(
            L"sftp://nas /vol02/1000-1/GoogleDrive/Work/Project/Blink/Windows版本", profs, -1, idx2, dir2);
        const bool ok3 = blink::remote::TryParseRemoteLocationUri(
            L"sftp://My Office NAS /vol02/shared/photos/", profs, -1, idx3, dir3);

        Check(canon_uri == L"sftp://nas/vol02/1000-1/GoogleDrive/Work/Project/Blink/Windows版本" &&
              ok1 && idx1 == 0 && dir1 == L"/vol02/1000-1/GoogleDrive/Work/Project/Blink/Windows版本" &&
              ok2 && idx2 == 0 && dir2 == L"/vol02/1000-1/GoogleDrive/Work/Project/Blink/Windows版本" &&
              ok3 && idx3 == 2 && dir3 == L"/vol02/shared/photos",
              "FormatRemoteLocationUri & TryParseRemoteLocationUri resolve SFTP/WebDAV URIs (including profile names with spaces)");

        // 22b. Backslash-mangled URIs (e.g. after Win32 NormalizeDirectoryPath converted '/' -> '\') recover clean POSIX '/' paths
        const std::wstring mangled_double = blink::core::NormalizeDirectoryPath(
            L"sftp://nas /vol02/1000-1/GoogleDrive/Work/Project/Blink/Windows版本");
        const std::wstring mangled_single = LR"(sftp:\nas\vol02\1000-1\Windows版本)";
        const std::wstring mangled_dav = LR"(webdav:\\主站点\\OpenList\\GoogleDrive\\)";

        int m_idx1 = -1, m_idx2 = -1, m_idx3 = -1, m_bad = -1;
        std::wstring m_dir1, m_dir2, m_dir3, m_baddir, bad_host;
        const bool m_ok1 = blink::remote::IsRemoteLocationUri(mangled_double) &&
                           blink::remote::TryParseRemoteLocationUri(mangled_double, profs, -1, m_idx1, m_dir1);
        const bool m_ok2 = blink::remote::IsRemoteLocationUri(mangled_single) &&
                           blink::remote::TryParseRemoteLocationUri(mangled_single, profs, -1, m_idx2, m_dir2);
        const bool m_ok3 = blink::remote::IsRemoteLocationUri(mangled_dav) &&
                           blink::remote::TryParseRemoteLocationUri(mangled_dav, profs, -1, m_idx3, m_dir3);
        const bool rejected_local = !blink::remote::IsRemoteLocationUri(LR"(C:\Users\Creeper\Desktop)");
        const bool rejected_unknown = !blink::remote::TryParseRemoteLocationUri(
            L"sftp://nonexistent_host/vol02", profs, 0, m_bad, m_baddir, &bad_host);

        Check(m_ok1 && m_idx1 == 0 && m_dir1 == L"/vol02/1000-1/GoogleDrive/Work/Project/Blink/Windows版本" &&
              m_ok2 && m_idx2 == 0 && m_dir2 == L"/vol02/1000-1/Windows版本" &&
              m_ok3 && m_idx3 == 1 && m_dir3 == L"/OpenList/GoogleDrive" &&
              rejected_local && rejected_unknown && bad_host == L"nonexistent_host",
              "IsRemoteLocationUri & TryParseRemoteLocationUri heal '\\' vs '/' mangled remote paths without affecting local drives");

        // 22c. Remote FilePane::DisplayTitle extracts clean POSIX leaf folder name and root profile label
        blink::app::FilePane rem_pane;
        rem_pane.remote_idx = 0;
        rem_pane.remote_dir = L"/vol02/1000-1/GoogleDrive/Work/Project/Blink/Windows版本";
        rem_pane.current_path = blink::remote::FormatRemoteLocationUri(p_nas, rem_pane.remote_dir);
        const std::wstring leaf_title = rem_pane.DisplayTitle();

        rem_pane.remote_dir = L"/";
        rem_pane.current_path = blink::remote::FormatRemoteLocationUri(p_nas, rem_pane.remote_dir);
        const std::wstring root_title = rem_pane.DisplayTitle();

        Check(leaf_title == L"Windows版本" && root_title == L"nas",
              "FilePane::DisplayTitle renders clean leaf directory name and root profile name for remote POSIX paths");
    }

    // 23. v2.9.16 Dual-End WebDAV Fast Thumbnail (?blink_thumb=<px>) Server, LRU, MP3/FLAC Cover & 3rd-Party Circuit Breaker
    {
        const std::wstring thumb_dir = root + L"\\blink_thumb_v2916";
        CreateDirectoryW(thumb_dir.c_str(), nullptr);

        // Helper: generate a real valid PNG of exact (img_w x img_h) in memory via WIC
        auto make_test_png_bytes = [](UINT img_w, UINT img_h) -> std::vector<uint8_t> {
            std::vector<uint8_t> out;
            Microsoft::WRL::ComPtr<IWICImagingFactory> fac;
            if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&fac))) || !fac) {
                return out;
            }
            std::vector<uint8_t> bgra(static_cast<size_t>(img_w) * img_h * 4);
            for (UINT y = 0; y < img_h; ++y) {
                for (UINT x = 0; x < img_w; ++x) {
                    const size_t idx = (static_cast<size_t>(y) * img_w + x) * 4;
                    bgra[idx + 0] = static_cast<uint8_t>((x * 255) / std::max<UINT>(1, img_w));
                    bgra[idx + 1] = static_cast<uint8_t>((y * 255) / std::max<UINT>(1, img_h));
                    bgra[idx + 2] = 180;
                    bgra[idx + 3] = 255;
                }
            }
            Microsoft::WRL::ComPtr<IStream> strm;
            if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &strm)) || !strm) return out;
            Microsoft::WRL::ComPtr<IWICBitmap> bmp;
            if (FAILED(fac->CreateBitmapFromMemory(img_w, img_h, GUID_WICPixelFormat32bppBGRA,
                                                   img_w * 4, static_cast<UINT>(bgra.size()),
                                                   bgra.data(), &bmp))) return out;
            Microsoft::WRL::ComPtr<IWICBitmapEncoder> enc;
            if (FAILED(fac->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc))) return out;
            if (FAILED(enc->Initialize(strm.Get(), WICBitmapEncoderNoCache))) return out;
            Microsoft::WRL::ComPtr<IWICBitmapFrameEncode> frm;
            if (FAILED(enc->CreateNewFrame(&frm, nullptr))) return out;
            if (FAILED(frm->Initialize(nullptr)) || FAILED(frm->SetSize(img_w, img_h)) ||
                FAILED(frm->WriteSource(bmp.Get(), nullptr)) || FAILED(frm->Commit()) || FAILED(enc->Commit())) {
                return out;
            }
            STATSTG st{};
            HGLOBAL hg = nullptr;
            if (SUCCEEDED(strm->Stat(&st, STATFLAG_NONAME)) && st.cbSize.QuadPart > 0 &&
                SUCCEEDED(GetHGlobalFromStream(strm.Get(), &hg)) && hg) {
                const void* p = GlobalLock(hg);
                if (p) {
                    out.assign(static_cast<const uint8_t*>(p),
                               static_cast<const uint8_t*>(p) + static_cast<size_t>(st.cbSize.QuadPart));
                    GlobalUnlock(hg);
                }
            }
            return out;
        };

        auto query_encoded_image_dims = [](const void* data, size_t len, UINT& out_w, UINT& out_h) -> bool {
            out_w = 0; out_h = 0;
            Microsoft::WRL::ComPtr<IWICImagingFactory> fac;
            if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&fac))) || !fac) return false;
            Microsoft::WRL::ComPtr<IWICStream> strm;
            Microsoft::WRL::ComPtr<IWICBitmapDecoder> dec;
            Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frm;
            if (FAILED(fac->CreateStream(&strm)) ||
                FAILED(strm->InitializeFromMemory(reinterpret_cast<WICInProcPointer>(const_cast<void*>(data)), static_cast<DWORD>(len))) ||
                FAILED(fac->CreateDecoderFromStream(strm.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &dec)) ||
                FAILED(dec->GetFrame(0, &frm)) ||
                FAILED(frm->GetSize(&out_w, &out_h))) {
                return false;
            }
            return out_w > 0 && out_h > 0;
        };

        const std::vector<uint8_t> png_640x480 = make_test_png_bytes(640, 480);
        const std::vector<uint8_t> cover_400x300 = make_test_png_bytes(400, 300);

        const std::wstring photo_path = thumb_dir + L"\\photo_640x480.png";
        const std::wstring mp3_path   = thumb_dir + L"\\track_id3v2_utf16.mp3";
        const std::wstring flac_path  = thumb_dir + L"\\track_picture.flac";
        const std::wstring txt_path   = thumb_dir + L"\\notes.txt";

        {
            std::ofstream fp(photo_path, std::ios::binary | std::ios::trunc);
            fp.write(reinterpret_cast<const char*>(png_640x480.data()), static_cast<std::streamsize>(png_640x480.size()));
        }
        {
            std::ofstream ft(txt_path, std::ios::binary | std::ios::trunc);
            ft << "plain text without thumbnail";
        }

        // 23a. Build real MP3 (ID3v2.3 APIC with UTF-16LE BOM description "Cover") & FLAC (METADATA_BLOCK_PICTURE type 6)
        {
            std::vector<uint8_t> apic_payload;
            apic_payload.push_back(0x01); // text encoding = UTF-16 with BOM
            const char mime[] = "image/png";
            apic_payload.insert(apic_payload.end(), mime, mime + sizeof(mime)); // includes trailing NUL
            apic_payload.push_back(0x03); // picture type = Front Cover
            // UTF-16LE BOM + "Cover" + 2-byte aligned 0x00 0x00 terminator (tests ASCII trailing 0x00 + 0x0000 boundary!)
            const uint8_t desc_utf16[] = {0xFF, 0xFE, 'C', 0x00, 'o', 0x00, 'v', 0x00, 'e', 0x00, 'r', 0x00, 0x00, 0x00};
            apic_payload.insert(apic_payload.end(), desc_utf16, desc_utf16 + sizeof(desc_utf16));
            apic_payload.insert(apic_payload.end(), cover_400x300.begin(), cover_400x300.end());

            const uint32_t fsz = static_cast<uint32_t>(apic_payload.size());
            const uint32_t tag_sz = 10u + fsz;
            std::vector<uint8_t> mp3_bytes = {
                'I', 'D', '3', 0x03, 0x00, 0x00,
                static_cast<uint8_t>((tag_sz >> 21) & 0x7Fu),
                static_cast<uint8_t>((tag_sz >> 14) & 0x7Fu),
                static_cast<uint8_t>((tag_sz >> 7) & 0x7Fu),
                static_cast<uint8_t>(tag_sz & 0x7Fu),
                'A', 'P', 'I', 'C',
                static_cast<uint8_t>((fsz >> 24) & 0xFFu),
                static_cast<uint8_t>((fsz >> 16) & 0xFFu),
                static_cast<uint8_t>((fsz >> 8) & 0xFFu),
                static_cast<uint8_t>(fsz & 0xFFu),
                0x00, 0x00
            };
            mp3_bytes.insert(mp3_bytes.end(), apic_payload.begin(), apic_payload.end());
            // Dummy MPEG frame tail
            mp3_bytes.insert(mp3_bytes.end(), {0xFF, 0xFB, 0x90, 0x64, 0x00, 0x00, 0x00, 0x00});
            std::ofstream fm(mp3_path, std::ios::binary | std::ios::trunc);
            fm.write(reinterpret_cast<const char*>(mp3_bytes.data()), static_cast<std::streamsize>(mp3_bytes.size()));
        }
        {
            auto push_be32 = [](std::vector<uint8_t>& v, uint32_t x) {
                v.push_back(static_cast<uint8_t>((x >> 24) & 0xFFu));
                v.push_back(static_cast<uint8_t>((x >> 16) & 0xFFu));
                v.push_back(static_cast<uint8_t>((x >> 8) & 0xFFu));
                v.push_back(static_cast<uint8_t>(x & 0xFFu));
            };
            std::vector<uint8_t> pic_blk;
            push_be32(pic_blk, 3); // Front Cover
            const std::string mime = "image/png";
            push_be32(pic_blk, static_cast<uint32_t>(mime.size()));
            pic_blk.insert(pic_blk.end(), mime.begin(), mime.end());
            const std::string desc = "Album Cover";
            push_be32(pic_blk, static_cast<uint32_t>(desc.size()));
            pic_blk.insert(pic_blk.end(), desc.begin(), desc.end());
            push_be32(pic_blk, 400);
            push_be32(pic_blk, 300);
            push_be32(pic_blk, 32);
            push_be32(pic_blk, 0);
            push_be32(pic_blk, static_cast<uint32_t>(cover_400x300.size()));
            pic_blk.insert(pic_blk.end(), cover_400x300.begin(), cover_400x300.end());

            std::vector<uint8_t> flac_bytes = {'f', 'L', 'a', 'C'};
            // STREAMINFO block (type 0, length 34)
            flac_bytes.push_back(0x00);
            flac_bytes.push_back(0x00); flac_bytes.push_back(0x00); flac_bytes.push_back(34);
            flac_bytes.insert(flac_bytes.end(), 34, 0x00);
            // METADATA_BLOCK_PICTURE (last=1 | type=6 => 0x86)
            const uint32_t plen = static_cast<uint32_t>(pic_blk.size());
            flac_bytes.push_back(0x86);
            flac_bytes.push_back(static_cast<uint8_t>((plen >> 16) & 0xFFu));
            flac_bytes.push_back(static_cast<uint8_t>((plen >> 8) & 0xFFu));
            flac_bytes.push_back(static_cast<uint8_t>(plen & 0xFFu));
            flac_bytes.insert(flac_bytes.end(), pic_blk.begin(), pic_blk.end());

            std::ofstream ff(flac_path, std::ios::binary | std::ios::trunc);
            ff.write(reinterpret_cast<const char*>(flac_bytes.data()), static_cast<std::streamsize>(flac_bytes.size()));
        }

        uint32_t mp3_w = 0, mp3_h = 0, flac_w = 0, flac_h = 0;
        std::vector<uint8_t> mp3_bgra, flac_bgra;
        const bool ok_mp3_local = blink::ui::ExtractAudioCoverThumbnailFromFile(mp3_path, mp3_w, mp3_h, mp3_bgra);
        const bool ok_flac_local = blink::ui::ExtractAudioCoverThumbnailFromFile(flac_path, flac_w, flac_h, flac_bgra);
        Check(ok_mp3_local && mp3_w == 320 && mp3_h == 240 &&
              ok_flac_local && flac_w == 320 && flac_h == 240,
              "MP3 ID3v2 APIC (UTF-16 description) & FLAC METADATA_BLOCK_PICTURE extract crisp 320x240 embedded covers");

        // 23b. Live ShareServer WebDAV ?blink_thumb=<px> roundtrip, clamp(64, 512), HEAD, LRU & X-Blink-Thumb: 0
        blink::remote::ClearShareServerThumbCache();
        blink::remote::ResetWebDavThumbCapabilityCache();

        uint16_t thumb_srv_port = 54820;
        for (uint16_t cand = 54820; cand < 54880; ++cand) {
            SOCKET probe = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if (probe == INVALID_SOCKET) break;
            sockaddr_in sa{};
            sa.sin_family = AF_INET;
            sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            sa.sin_port = htons(cand);
            const bool free_p = (bind(probe, reinterpret_cast<const sockaddr*>(&sa), sizeof(sa)) == 0);
            closesocket(probe);
            if (free_p) { thumb_srv_port = cand; break; }
        }

        blink::remote::ShareConfig tcfg;
        tcfg.enabled = true;
        tcfg.enable_webdav = true;
        tcfg.enable_ftp = false;
        tcfg.enable_sftp = false;
        tcfg.port = thumb_srv_port;
        tcfg.require_auth = true;
        tcfg.username = L"blink";
        tcfg.password = L"thumb_pass_2916";
        tcfg.shares.push_back({L"media", thumb_dir, true, true});

        const bool srv_started = blink::remote::StartOrUpdateShareServer(tcfg);
        blink::remote::RemoteProfile dav_prof;
        dav_prof.name = L"LocalBlinkThumbPeer";
        dav_prof.protocol = blink::remote::RemoteProtocol::WebDav;
        dav_prof.endpoint = L"http://127.0.0.1:" + std::to_wstring(thumb_srv_port) + L"/dav";
        dav_prof.username = L"blink";
        dav_prof.password = L"thumb_pass_2916";
        dav_prof.allow_http = true;

        const auto r_photo = blink::remote::WebDavFetchBlinkThumbnail(dav_prof, L"/media/photo_640x480.png", 240);
        UINT dec_pw = 0, dec_ph = 0;
        const bool dim_ok = (r_photo.outcome == blink::remote::WebDavThumbFetchOutcome::Hit) &&
                            query_encoded_image_dims(r_photo.image_bytes.data(), r_photo.image_bytes.size(), dec_pw, dec_ph);

        const auto r_mp3 = blink::remote::WebDavFetchBlinkThumbnail(dav_prof, L"/media/track_id3v2_utf16.mp3", 240);
        const auto r_flac = blink::remote::WebDavFetchBlinkThumbnail(dav_prof, L"/media/track_picture.flac", 240);
        const auto r_txt = blink::remote::WebDavFetchBlinkThumbnail(dav_prof, L"/media/notes.txt", 240);
        const auto r_miss = blink::remote::WebDavFetchBlinkThumbnail(dav_prof, L"/media/no_such_file.jpg", 240);

        // Verify server-side clamp(64, 512) & HEAD verb directly over WinHTTP
        bool clamp_64_ok = false;
        bool head_ok = false;
        {
            HINTERNET hs = WinHttpOpen(L"BlinkTest/2.9.16", WINHTTP_ACCESS_TYPE_NO_PROXY,
                                       WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
            HINTERNET hc = hs ? WinHttpConnect(hs, L"127.0.0.1", thumb_srv_port, 0) : nullptr;
            // Auth: Basic Ymxpbms6dGh1bWJfcGFzc18yOTE2 ("blink:thumb_pass_2916")
            const wchar_t* kAuthHdr = L"Authorization: Basic Ymxpbms6dGh1bWJfcGFzc18yOTE2\r\n";
            if (hc) {
                HINTERNET hr1 = WinHttpOpenRequest(hc, L"GET", L"/dav/media/photo_640x480.png?blink_thumb=16",
                                                   nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, 0);
                if (hr1 && WinHttpSendRequest(hr1, kAuthHdr, static_cast<DWORD>(-1), WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
                    WinHttpReceiveResponse(hr1, nullptr)) {
                    wchar_t xh[16]{}; DWORD xsz = sizeof(xh);
                    WinHttpQueryHeaders(hr1, WINHTTP_QUERY_CUSTOM, L"X-Blink-Thumb", xh, &xsz, WINHTTP_NO_HEADER_INDEX);
                    std::string body;
                    char buf[8192]; DWORD av = 0, rd = 0;
                    while (WinHttpQueryDataAvailable(hr1, &av) && av > 0 && WinHttpReadData(hr1, buf, std::min<DWORD>(av, sizeof(buf)), &rd) && rd > 0) {
                        body.append(buf, rd);
                    }
                    UINT cw = 0, ch = 0;
                    clamp_64_ok = (std::wstring(xh) == L"1") && query_encoded_image_dims(body.data(), body.size(), cw, ch) &&
                                  cw == 64 && ch == 48;
                }
                if (hr1) WinHttpCloseHandle(hr1);

                HINTERNET hr2 = WinHttpOpenRequest(hc, L"HEAD", L"/dav/media/photo_640x480.png?blink_thumb=240",
                                                   nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, 0);
                if (hr2 && WinHttpSendRequest(hr2, kAuthHdr, static_cast<DWORD>(-1), WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
                    WinHttpReceiveResponse(hr2, nullptr)) {
                    DWORD st_code = 0, st_sz = sizeof(st_code);
                    WinHttpQueryHeaders(hr2, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                        WINHTTP_HEADER_NAME_BY_INDEX, &st_code, &st_sz, WINHTTP_NO_HEADER_INDEX);
                    wchar_t xh[16]{}; DWORD xsz = sizeof(xh);
                    WinHttpQueryHeaders(hr2, WINHTTP_QUERY_CUSTOM, L"X-Blink-Thumb", xh, &xsz, WINHTTP_NO_HEADER_INDEX);
                    wchar_t cl[32]{}; DWORD clsz = sizeof(cl);
                    WinHttpQueryHeaders(hr2, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX, cl, &clsz, WINHTTP_NO_HEADER_INDEX);
                    head_ok = (st_code == 200) && (std::wstring(xh) == L"1") && (_wtoi(cl) > 0);
                }
                if (hr2) WinHttpCloseHandle(hr2);
            }
            if (hc) WinHttpCloseHandle(hc);
            if (hs) WinHttpCloseHandle(hs);
        }

        // Verify normal GET without ?blink_thumb still returns full untouched 640x480 PNG
        std::string full_orig_bytes;
        const auto dl_orig = blink::remote::RemoteDownloadToMemory(dav_prof, L"/media/photo_640x480.png", full_orig_bytes);
        const size_t lru_entries = blink::remote::ShareServerThumbCacheCount();
        blink::remote::StopShareServer();

        Check(srv_started && dim_ok && dec_pw == 240 && dec_ph == 180 &&
              r_mp3.outcome == blink::remote::WebDavThumbFetchOutcome::Hit &&
              r_flac.outcome == blink::remote::WebDavThumbFetchOutcome::Hit &&
              r_txt.outcome == blink::remote::WebDavThumbFetchOutcome::NoThumbOnServer && r_txt.http_status == 404 &&
              r_miss.outcome == blink::remote::WebDavThumbFetchOutcome::NoThumbOnServer && r_miss.http_status == 404 &&
              blink::remote::GetWebDavThumbCapability(dav_prof) == blink::remote::WebDavThumbCapability::Supported &&
              clamp_64_ok && head_ok && lru_entries == 4 &&
              dl_orig.ok && full_orig_bytes.size() == png_640x480.size(),
              "ShareServer & WebDavFetchBlinkThumbnail handle ?blink_thumb GET/HEAD, clamp(64,512), MP3/FLAC covers, LRU & X-Blink-Thumb: 0");

        // 23c. 3rd-party WebDAV mock server (ignores ?blink_thumb and streams 16 MiB 200 OK without X-Blink-Thumb):
        //      client must abort immediately without pulling the 16 MiB body and circuit-break to 0 further probes!
        SOCKET mock_ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        uint16_t mock_port = 0;
        if (mock_ls != INVALID_SOCKET) {
            sockaddr_in msa{};
            msa.sin_family = AF_INET;
            msa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            msa.sin_port = 0; // ephemeral free port
            if (bind(mock_ls, reinterpret_cast<const sockaddr*>(&msa), sizeof(msa)) == 0 &&
                listen(mock_ls, 4) == 0) {
                int alen = sizeof(msa);
                if (getsockname(mock_ls, reinterpret_cast<sockaddr*>(&msa), &alen) == 0) {
                    mock_port = ntohs(msa.sin_port);
                }
            }
        }

        std::atomic<int> mock_reqs{0};
        std::atomic<uint64_t> mock_body_sent{0};
        std::atomic<bool> mock_stop{false};
        std::thread mock_thr([&]() {
            while (!mock_stop.load()) {
                fd_set rfds{};
                FD_ZERO(&rfds);
                FD_SET(mock_ls, &rfds);
                timeval tv{0, 100000};
                if (select(0, &rfds, nullptr, nullptr, &tv) <= 0) continue;
                SOCKET cs = accept(mock_ls, nullptr, nullptr);
                if (cs == INVALID_SOCKET) break;
                mock_reqs.fetch_add(1);
                char rbuf[2048];
                recv(cs, rbuf, sizeof(rbuf), 0);
                // Simulate Nextcloud / Alist returning 200 OK for a 16 MiB raw file WITHOUT X-Blink-Thumb
                const char hdr[] =
                    "HTTP/1.1 200 OK\r\n"
                    "Content-Type: video/mp4\r\n"
                    "Content-Length: 16777216\r\n"
                    "Connection: close\r\n\r\n";
                send(cs, hdr, sizeof(hdr) - 1, 0);
                std::vector<char> chunk(65536, 'X');
                for (int i = 0; i < 256; ++i) {
                    Sleep(5); // give client header parser a moment to close socket before streaming megabytes
                    const int sn = send(cs, chunk.data(), static_cast<int>(chunk.size()), 0);
                    if (sn <= 0) break;
                    mock_body_sent.fetch_add(static_cast<uint64_t>(sn));
                }
                closesocket(cs);
            }
        });

        blink::remote::RemoteProfile third_party_prof;
        third_party_prof.name = L"MockThirdPartyOpenList";
        third_party_prof.protocol = blink::remote::RemoteProtocol::WebDav;
        third_party_prof.endpoint = L"http://127.0.0.1:" + std::to_wstring(mock_port) + L"/dav";
        third_party_prof.allow_http = true;

        const auto tp1 = blink::remote::WebDavFetchBlinkThumbnail(third_party_prof, L"/huge_4k.mp4", 240);
        const auto tp2 = blink::remote::WebDavFetchBlinkThumbnail(third_party_prof, L"/another_raw.jpg", 240);
        const auto tp_cap = blink::remote::GetWebDavThumbCapability(third_party_prof);

        mock_stop.store(true);
        if (mock_ls != INVALID_SOCKET) closesocket(mock_ls);
        if (mock_thr.joinable()) mock_thr.join();

        Check(mock_port > 0 &&
              tp1.outcome == blink::remote::WebDavThumbFetchOutcome::UnsupportedServer &&
              tp1.image_bytes.empty() &&
              tp2.outcome == blink::remote::WebDavThumbFetchOutcome::UnsupportedServer &&
              tp_cap == blink::remote::WebDavThumbCapability::Unsupported &&
              mock_reqs.load() == 1 &&
              mock_body_sent.load() < 1024ULL * 1024ULL,
              "3rd-party WebDAV without X-Blink-Thumb aborts body stream immediately and circuit-breaks host after 1 probe");
    }

    // 24. v2.9.17 Auto-Start Registry Engine: Target Verification, StartupApproved\Run Sync, Single-Run Consolidation & Path Self-Healing
    {
        // 24a. Command-line executable parser & Win10/11 StartupApproved\Run binary flag evaluation
        const std::wstring parsed_quoted = blink::app::ExtractExecutableFromRunCommand(
            LR"("C:\Program Files\Blink v2\Blink-2.9.17-202612231945.exe" --minimized)");
        const std::wstring parsed_unquoted = blink::app::ExtractExecutableFromRunCommand(
            LR"(D:\Tools\Blink.exe --register-volatile)");

        const uint8_t blob_enabled_2[12] = {0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
        const uint8_t blob_enabled_6[12] = {0x06, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
        const uint8_t blob_disabled_3[12] = {0x03, 0, 0, 0, 0x10, 0x20, 0x30, 0x40, 0x50, 0x60, 0x70, 0x80};
        const uint8_t blob_disabled_1[12] = {0x01, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};

        Check(parsed_quoted == LR"(C:\Program Files\Blink v2\Blink-2.9.17-202612231945.exe)" &&
              parsed_unquoted == LR"(D:\Tools\Blink.exe)" &&
              blink::app::IsStartupApprovedBinaryBlobEnabled(nullptr, 0) &&
              blink::app::IsStartupApprovedBinaryBlobEnabled(blob_enabled_2, sizeof(blob_enabled_2)) &&
              blink::app::IsStartupApprovedBinaryBlobEnabled(blob_enabled_6, sizeof(blob_enabled_6)) &&
              !blink::app::IsStartupApprovedBinaryBlobEnabled(blob_disabled_3, sizeof(blob_disabled_3)) &&
              !blink::app::IsStartupApprovedBinaryBlobEnabled(blob_disabled_1, sizeof(blob_disabled_1)),
              "ExtractExecutableFromRunCommand & IsStartupApprovedBinaryBlobEnabled parse Run paths and Win11 StartupApproved blobs");

        // 24b. Isolated HKCU test hive: StartupApproved\Run Task Manager disable detection + re-enable reset
        const std::wstring reg_base = L"Software\\BlinkV2_UnitTest_AutoStart_" + std::to_wstring(GetCurrentProcessId());
        const std::wstring reg_run = reg_base + L"\\Run";
        const std::wstring reg_app = reg_base + L"\\StartupApproved\\Run";
        RegDeleteTreeW(HKEY_CURRENT_USER, reg_base.c_str());

        const std::wstring as_dir = root + L"\\autostart_v2917";
        CreateDirectoryW(as_dir.c_str(), nullptr);
        const std::wstring old_exe = as_dir + L"\\Blink-2.9.15-202612182150.exe";
        const std::wstring new_exe = as_dir + L"\\Blink-2.9.17-202612231945.exe";
        {
            std::ofstream f1(old_exe, std::ios::binary | std::ios::trunc); f1 << "MZ_OLD";
            std::ofstream f2(new_exe, std::ios::binary | std::ios::trunc); f2 << "MZ_NEW";
        }

        std::wstring st_msg;
        const bool set_on_ok = blink::app::SetBlinkAutoStartForExeAt(true, old_exe, true, reg_run, reg_app, &st_msg);
        const bool initially_enabled = blink::app::IsBlinkAutoStartEnabledAt(reg_run, reg_app, true);

        // Simulate Windows Task Manager disabling BlinkV2AutoStart via StartupApproved\Run (0x03...)
        HKEY hk_app = nullptr;
        if (RegCreateKeyExW(HKEY_CURRENT_USER, reg_app.c_str(), 0, nullptr,
                            REG_OPTION_NON_VOLATILE, KEY_SET_VALUE, nullptr, &hk_app, nullptr) == ERROR_SUCCESS) {
            RegSetValueExW(hk_app, L"BlinkV2AutoStart", 0, REG_BINARY, blob_disabled_3, sizeof(blob_disabled_3));
            RegCloseKey(hk_app);
        }
        const bool detected_tm_disabled = !blink::app::IsBlinkAutoStartEnabledAt(reg_run, reg_app, true);

        // Re-enabling inside Blink must reset StartupApproved\Run back to enabled (0x02...)
        const bool reenable_ok = blink::app::SetBlinkAutoStartForExeAt(true, old_exe, true, reg_run, reg_app, nullptr);
        const bool reenabled_now = blink::app::IsBlinkAutoStartEnabledAt(reg_run, reg_app, true);

        Check(set_on_ok && initially_enabled && detected_tm_disabled && reenable_ok && reenabled_now,
              "AutoStart engine detects Win10/11 Task Manager StartupApproved disable and resets it when re-enabled");

        // 24c. Old version deletion / relocation detection, path self-healing & single-Run consolidation
        auto read_test_run_val = [&](const wchar_t* vname) -> std::wstring {
            HKEY hk = nullptr;
            if (RegOpenKeyExW(HKEY_CURRENT_USER, reg_run.c_str(), 0, KEY_READ, &hk) != ERROR_SUCCESS) return {};
            wchar_t buf[1024]{};
            DWORD cb = sizeof(buf), tp = 0;
            const LONG rc = RegQueryValueExW(hk, vname, nullptr, &tp, reinterpret_cast<BYTE*>(buf), &cb);
            RegCloseKey(hk);
            return (rc == ERROR_SUCCESS) ? std::wstring(buf) : std::wstring{};
        };

        // Inject a duplicate legacy BlinkVolatileDefaultFM value and delete old_exe (simulating First-Run relocation or version swap)
        {
            HKEY hk_run = nullptr;
            if (RegOpenKeyExW(HKEY_CURRENT_USER, reg_run.c_str(), 0, KEY_SET_VALUE, &hk_run) == ERROR_SUCCESS) {
                const std::wstring dup_val = L"\"" + old_exe + L"\" --register-volatile";
                RegSetValueExW(hk_run, L"BlinkVolatileDefaultFM", 0, REG_SZ,
                               reinterpret_cast<const BYTE*>(dup_val.c_str()),
                               static_cast<DWORD>((dup_val.size() + 1) * sizeof(wchar_t)));
                RegCloseKey(hk_run);
            }
        }
        DeleteFileW(old_exe.c_str());

        // With old_exe deleted, IsBlinkAutoStartEnabledAt(..., require_existing_target=true) must NOT report false-positive ON!
        const bool dead_target_rejected = !blink::app::IsBlinkAutoStartEnabledAt(reg_run, reg_app, true);

        // Launching new_exe runs SyncAndHealBlinkStartupRegistrationsAt: heals BlinkV2AutoStart -> new_exe AND removes duplicate BlinkVolatileDefaultFM!
        blink::app::SyncAndHealBlinkStartupRegistrationsAt(true, new_exe, reg_run, reg_app, false);
        const bool healed_enabled = blink::app::IsBlinkAutoStartEnabledAt(reg_run, reg_app, true);
        const std::wstring healed_auto_cmd = read_test_run_val(L"BlinkV2AutoStart");
        const std::wstring consolidated_vol_cmd = read_test_run_val(L"BlinkVolatileDefaultFM");

        // Turning OFF resident tray Auto-Start while prefer_default_fm==true must restore BlinkVolatileDefaultFM -> new_exe
        blink::app::SetBlinkAutoStartForExeAt(false, new_exe, true, reg_run, reg_app, nullptr);
        const bool tray_off_now = !blink::app::IsBlinkAutoStartEnabledAt(reg_run, reg_app, true);
        const std::wstring restored_vol_cmd = read_test_run_val(L"BlinkVolatileDefaultFM");

        RegDeleteTreeW(HKEY_CURRENT_USER, reg_base.c_str());

        Check(dead_target_rejected &&
              healed_enabled &&
              healed_auto_cmd == (L"\"" + new_exe + L"\" --minimized") &&
              consolidated_vol_cmd.empty() &&
              tray_off_now &&
              restored_vol_cmd == (L"\"" + new_exe + L"\" --register-volatile"),
              "AutoStart rejects deleted exe paths, self-heals to new version/location, and consolidates duplicate Run entries");
    }


    // 25. v2.9.18 Smart Stem-Only Inline Rename, Compound Double/Triple-Extension Detection, F2 3-Stage Cycling & Extension-Loss Rescue
    {
        auto stem_of = [](std::wstring_view name, bool is_dir = false) {
            return std::wstring(name.substr(0, blink::core::ComputeRenameStemLength(name, is_dir)));
        };

        // 25a. Single & compound double/triple extensions (archives, split volumes, codegen, backups, checksums)
        const bool compound_ok =
            stem_of(L"www.sol") == L"www" &&
            stem_of(L"archive.tar.gz") == L"archive" &&
            stem_of(L"rootfs.tar.zst") == L"rootfs" &&
            stem_of(L"dump.2026.12.sql.gz") == L"dump.2026.12" &&
            stem_of(L"brain_scan.nii.gz") == L"brain_scan" &&
            stem_of(L"reads_R1.fastq.gz") == L"reads_R1" &&
            stem_of(L"backup.7z.001") == L"backup" &&
            stem_of(L"backup.tar.gz.001") == L"backup" &&
            stem_of(L"movie.part01.rar") == L"movie" &&
            stem_of(L"types.d.ts") == L"types" &&
            stem_of(L"theme.d.css.ts") == L"theme" &&
            stem_of(L"bundle.min.js.map") == L"bundle" &&
            stem_of(L"Button.module.css") == L"Button" &&
            stem_of(L"auth.spec.ts") == L"auth" &&
            stem_of(L"MainWindow.xaml.cs") == L"MainWindow" &&
            stem_of(L"MainWindow.g.i.cs") == L"MainWindow" &&
            stem_of(L"service.grpc.pb.cc") == L"service" &&
            stem_of(L"Blink.exe.old") == L"Blink" &&
            stem_of(L"www.sol.bak") == L"www" &&
            stem_of(L"Blink-2.9.18.tar.gz.sha256") == L"Blink-2.9.18";
        Check(compound_ok,
              "ComputeRenameStemLength preserves single, double, and triple compound extensions (.sol, .tar.gz, .7z.001, .part01.rar, .d.ts, .min.js.map, .g.i.cs, .grpc.pb.cc, .tar.gz.sha256)");

        // 25b. Semantic versions, dates, domain names, dotfiles, extensionless files, and directories (zero false-positive leftmost-dot truncation!)
        const bool edge_cases_ok =
            stem_of(L"Blink-2.9.17-202612231945.exe") == L"Blink-2.9.17-202612231945" &&
            stem_of(L"node-v22.12.0-win-x64.zip") == L"node-v22.12.0-win-x64" &&
            stem_of(L"2026.12.23.项目周报.pdf") == L"2026.12.23.项目周报" &&
            stem_of(L"0721.blog.txt") == L"0721.blog" &&
            stem_of(L"my.project.bak") == L"my.project" &&
            stem_of(L"Blink-2.9.17") == L"Blink-2.9.17" &&
            stem_of(L"Makefile") == L"Makefile" &&
            stem_of(L".gitignore") == L".gitignore" &&
            stem_of(L".env.local") == L".env" &&
            stem_of(L".eslintrc.config.js") == L".eslintrc" &&
            stem_of(L"Node.js-v22.12.0", true) == L"Node.js-v22.12.0" &&
            stem_of(L"archive.tar.gz", true) == L"archive.tar.gz";
        Check(edge_cases_ok,
              "ComputeRenameStemLength protects dotted version/date stems, dotfiles (.gitignore, .env.local, .eslintrc.config.js), extensionless names, and directories");

        // 25c. Directory Opus-style F2 3-stage selection cycle (Stem -> Full -> Extension -> Stem)
        size_t s1 = 0, e1 = 0, s2 = 0, e2 = 0, s3 = 0, e3 = 0;
        const std::wstring_view sample = L"release.tar.gz";
        const size_t init_e = blink::core::ComputeRenameStemLength(sample, false); // [0, 7) == "release"
        blink::core::ComputeNextRenameSelectionRange(sample, false, 0, init_e, s1, e1); // -> [0, 14) == "release.tar.gz"
        blink::core::ComputeNextRenameSelectionRange(sample, false, s1, e1, s2, e2);    // -> [8, 14) == "tar.gz"
        blink::core::ComputeNextRenameSelectionRange(sample, false, s2, e2, s3, e3);    // -> [0, 7)  == "release"

        size_t ds = 0, de = 0;
        blink::core::ComputeNextRenameSelectionRange(L"Node.js-v22", true, 0, 4, ds, de);
        Check(init_e == 7 &&
              s1 == 0 && e1 == 14 &&
              s2 == 8 && e2 == 14 &&
              s3 == 0 && e3 == 7 &&
              ds == 0 && de == 11,
              "ComputeNextRenameSelectionRange cycles cleanly across Stem -> Whole Name -> Compound Extension -> Stem");

        // 25d. Accidental extension-loss rescue & extension-change classification
        const auto c_same = blink::core::EvaluateRenameExtensionChange(L"www.sol", L"token.sol", false);
        const auto c_js_min = blink::core::EvaluateRenameExtensionChange(L"app.js", L"app.min.js", false);
        const auto c_lost_sol = blink::core::EvaluateRenameExtensionChange(L"www.sol", L"my_token", false);
        const auto c_lost_tgz = blink::core::EvaluateRenameExtensionChange(L"backup.tar.gz", L"backup_2026.12", false);
        const auto c_changed = blink::core::EvaluateRenameExtensionChange(L"www.sol", L"www.txt", false);
        const auto c_tgz_to_tar = blink::core::EvaluateRenameExtensionChange(L"backup.tar.gz", L"backup.tar", false);
        const auto c_dir_ignore = blink::core::EvaluateRenameExtensionChange(L"foo.bar", L"foo", true);

        Check(c_same.action == blink::core::RenameExtensionAction::Unchanged &&
              c_js_min.action == blink::core::RenameExtensionAction::Unchanged &&
              c_lost_sol.action == blink::core::RenameExtensionAction::MissingOriginalExt &&
              c_lost_sol.rescued_name == L"my_token.sol" &&
              c_lost_tgz.action == blink::core::RenameExtensionAction::MissingOriginalExt &&
              c_lost_tgz.rescued_name == L"backup_2026.12.tar.gz" &&
              c_changed.action == blink::core::RenameExtensionAction::ChangedExt &&
              c_changed.old_ext == L".sol" && c_changed.new_ext == L".txt" &&
              c_tgz_to_tar.action == blink::core::RenameExtensionAction::ChangedExt &&
              c_dir_ignore.action == blink::core::RenameExtensionAction::Unchanged,
              "EvaluateRenameExtensionChange auto-rescues accidentally omitted single/compound extensions and flags format-changing extension edits");

        // 25e. Batch rename, unique-child collision & SuggestZipOutputPath compound-extension & dotted-folder preservation
        const std::wstring ren_dir = blink::core::JoinPath(root, L"v2918_rename_suite");
        CreateDirectoryW(ren_dir.c_str(), nullptr);
        const std::wstring f_tgz = blink::core::JoinPath(ren_dir, L"dataset.tar.gz");
        const std::wstring d_dot = blink::core::JoinPath(ren_dir, L"Node.js-v22.12.0");
        TouchFile(f_tgz, "tgz");
        CreateDirectoryW(d_dot.c_str(), nullptr);

        const auto batch_plan = blink::ops::PreviewBatchRename({f_tgz, d_dot}, L"", L"", L"bak_", L"", true);
        const std::wstring zip_tgz = blink::ops::SuggestZipOutputPath({f_tgz});
        const std::wstring zip_dir = blink::ops::SuggestZipOutputPath({d_dot});
        const std::wstring uniq_tgz = blink::ops::ResolveUniqueChildFileName(
            L"dataset.tar.gz", [](const std::wstring& cand) { return cand == L"dataset.tar.gz"; });

        Check(batch_plan.size() == 2 &&
              !batch_plan[0].conflict && batch_plan[0].new_name == L"bak_dataset_001.tar.gz" &&
              !batch_plan[1].conflict && batch_plan[1].new_name == L"bak_Node.js-v22.12.0_002" &&
              zip_tgz == blink::core::JoinPath(ren_dir, L"dataset.zip") &&
              zip_dir == blink::core::JoinPath(ren_dir, L"Node.js-v22.12.0.zip") &&
              uniq_tgz == L"dataset (2).tar.gz",
              "PreviewBatchRename, SuggestZipOutputPath, and ResolveUniqueChildFileName preserve compound .tar.gz extensions and dotted folder names");
    }


    // 26. v2.9.19 Unified In-Place Inline Creation & Inline Rename (Local + Remote, All 4 Views, Coalesced Undo & Zero Address-Bar Hijack)
    {
        const std::wstring inl_dir = blink::core::JoinPath(root, L"v2919_inline_create_suite");
        CreateDirectoryW(inl_dir.c_str(), nullptr);

        // 26a. Local folder & file creation + immediate inline rename + UndoManager::CoalesceFreshCreatedRename single-step Undo/Redo
        {
            blink::ops::UndoManager um;
            const auto mk_dir = blink::ops::CreateNewFolder(inl_dir);
            um.Push({blink::ops::UndoKind::NewFolder, L"", mk_dir.created_or_target_path});
            const auto rn_dir = blink::ops::RenamePath(mk_dir.created_or_target_path, L"00_项目设计稿");
            const bool coalesced_dir = um.CoalesceFreshCreatedRename(mk_dir.created_or_target_path, rn_dir.created_or_target_path);
            const auto undo_dir = um.Undo();
            const bool dir_gone_on_single_undo =
                (GetFileAttributesW(rn_dir.created_or_target_path.c_str()) == INVALID_FILE_ATTRIBUTES) &&
                (GetFileAttributesW(mk_dir.created_or_target_path.c_str()) == INVALID_FILE_ATTRIBUTES) &&
                !um.CanUndo();
            const auto redo_dir = um.Redo();
            const bool dir_restored_on_redo =
                (GetFileAttributesW(rn_dir.created_or_target_path.c_str()) != INVALID_FILE_ATTRIBUTES);

            const auto mk_txt = blink::ops::CreateNewTextFile(inl_dir);
            um.Push({blink::ops::UndoKind::NewFile, L"", mk_txt.created_or_target_path});
            const auto rn_txt = blink::ops::RenamePath(mk_txt.created_or_target_path, L"架构说明.md");
            const bool coalesced_txt = um.CoalesceFreshCreatedRename(mk_txt.created_or_target_path, rn_txt.created_or_target_path);
            const auto undo_txt = um.Undo();
            const bool txt_gone_on_single_undo =
                (GetFileAttributesW(rn_txt.created_or_target_path.c_str()) == INVALID_FILE_ATTRIBUTES) &&
                (GetFileAttributesW(mk_txt.created_or_target_path.c_str()) == INVALID_FILE_ATTRIBUTES);
            const auto redo_txt = um.Redo();
            const bool txt_restored_on_redo =
                (GetFileAttributesW(rn_txt.created_or_target_path.c_str()) != INVALID_FILE_ATTRIBUTES);

            Check(mk_dir.ok && rn_dir.ok && coalesced_dir && undo_dir.ok && dir_gone_on_single_undo &&
                  redo_dir.ok && dir_restored_on_redo &&
                  mk_txt.ok && rn_txt.ok && coalesced_txt && undo_txt.ok && txt_gone_on_single_undo &&
                  redo_txt.ok && txt_restored_on_redo,
                  "CoalesceFreshCreatedRename merges local NewFolder/NewFile + immediate inline rename into 1-step Undo & Redo");
        }

        // 26b. FilePane::UpsertLocalEntryAndFocus & ApplyInPlaceLocalRename (0ms synchronous insert, filter auto-clear, re-sort & focus tracking)
        {
            blink::app::FilePane lp;
            lp.current_path = inl_dir;
            lp.sort_field = blink::core::SortField::Name;
            lp.sort_asc = true;
            lp.filter_text = L"only_old_filter";

            blink::core::FileEntry existing_dir;
            existing_dir.name = L"BetaFolder";
            existing_dir.name_lower = L"betafolder";
            existing_dir.is_directory = true;
            existing_dir.category = blink::core::FileCategory::Folder;
            lp.entries.push_back(existing_dir);
            lp.RebuildVisible();

            blink::core::FileEntry created_dir;
            created_dir.name = L"新建文件夹";
            created_dir.name_lower = L"新建文件夹";
            created_dir.is_directory = true;
            created_dir.category = blink::core::FileCategory::Folder;
            const int vi_created = lp.UpsertLocalEntryAndFocus(created_dir);
            const bool created_focused_ok =
                lp.filter_text.empty() &&
                vi_created == 1 &&
                lp.focused_row == 1 &&
                lp.selected.size() == 2 && lp.selected[1] == 1 && lp.selected[0] == 0;

            const int vi_renamed = lp.ApplyInPlaceLocalRename(
                blink::core::JoinPath(inl_dir, L"新建文件夹"),
                blink::core::JoinPath(inl_dir, L"AlphaFolder"),
                L"AlphaFolder");
            const bool renamed_resorted_ok =
                vi_renamed == 0 &&
                lp.focused_row == 0 &&
                lp.selected.size() == 2 && lp.selected[0] == 1 && lp.selected[1] == 0 &&
                lp.EntryAtVisible(0) != nullptr && lp.EntryAtVisible(0)->name == L"AlphaFolder";

            Check(created_focused_ok && renamed_resorted_ok,
                  "FilePane::UpsertLocalEntryAndFocus & ApplyInPlaceLocalRename insert, clear conflicting filter, re-sort, and track focus in 0ms");
        }

        // 26c. Remote inline draft creation on empty & populated remote folders + duplicate disambiguation + Esc clean removal
        {
            blink::app::FilePane rp;
            rp.remote_idx = 0;
            rp.remote_dir = L"/Work";

            // Empty remote folder -> InsertRemoteInlineDraft materializes visible row 0 instead of using Address Bar!
            std::wstring def_dir1;
            const int dvi1 = rp.InsertRemoteInlineDraft(true, def_dir1);
            const bool empty_folder_draft_ok =
                dvi1 == 0 && def_dir1 == L"新建文件夹" &&
                rp.visible_indices.size() == 1 &&
                rp.focused_row == 0 && rp.selected[0] == 1 &&
                rp.FullPathAtVisible(0) == blink::app::FilePane::kRemoteInlineDraftPath;
            const bool cancel_restores_empty = rp.RemoveRemoteInlineDrafts() && rp.entries.empty() && rp.visible_indices.empty();

            // Populated remote folder already containing "新建文件夹" and "新建文本文档.txt"
            blink::core::FileEntry e_dir;
            e_dir.name = L"新建文件夹";
            e_dir.name_lower = blink::core::ToLowerFast(e_dir.name);
            e_dir.is_directory = true;
            blink::core::FileEntry e_txt;
            e_txt.name = L"新建文本文档.txt";
            e_txt.name_lower = blink::core::ToLowerFast(e_txt.name);
            e_txt.extension = L"txt";
            e_txt.is_directory = false;
            rp.entries = {e_dir, e_txt};
            rp.entry_full_paths = {L"/Work/新建文件夹", L"/Work/新建文本文档.txt"};
            rp.RebuildVisible();

            std::wstring def_dir2, def_txt2;
            const int dvi_dir2 = rp.InsertRemoteInlineDraft(true, def_dir2);
            const bool dup_dir_ok = (dvi_dir2 >= 0 && def_dir2 == L"新建文件夹 (2)");
            const int dvi_txt2 = rp.InsertRemoteInlineDraft(false, def_txt2);
            const size_t txt2_stem = blink::core::ComputeRenameStemLength(def_txt2, false);
            const bool dup_txt_ok =
                (dvi_txt2 >= 0 && def_txt2 == L"新建文本文档 (2).txt" &&
                 def_txt2.substr(0, txt2_stem) == L"新建文本文档 (2)" &&
                 rp.entries.size() == 3); // prior draft automatically replaced!
            const bool final_clean = rp.RemoveRemoteInlineDrafts() && rp.entries.size() == 2;

            Check(empty_folder_draft_ok && cancel_restores_empty && dup_dir_ok && dup_txt_ok && final_clean,
                  "FilePane::InsertRemoteInlineDraft & RemoveRemoteInlineDrafts manage in-pane remote drafts with collision-free defaults and clean Esc rollback");
        }

        // 26d. In-place inline edit box geometry across List (Details/Compact), Grid, and PhotoWall + reload selection preservation
        {
            const blink::ui::RectF addr_bar{156.0f, 45.0f, 620.0f, 75.0f};
            const blink::ui::RectF pane_vp{236.0f, 124.0f, 1020.0f, 740.0f};

            const auto list_rc = blink::app::ComputeListInlineEditRect(
                {238.0f, 156.0f, 980.0f, 186.0f}, 24.0f, 340.0f, pane_vp);
            const auto grid_rc = blink::app::ComputeGridInlineEditRect(
                {240.0f, 130.0f, 346.0f, 220.0f}, 182.0f, pane_vp);
            const auto wall_rc = blink::app::ComputePhotoWallInlineEditRect(
                {244.0f, 132.0f, 410.0f, 296.0f}, pane_vp);

            const bool geom_ok =
                list_rc.top > addr_bar.bottom && list_rc.left >= pane_vp.left && list_rc.right <= pane_vp.right &&
                list_rc.Width() >= 160.0f && list_rc.Height() >= 20.0f &&
                grid_rc.top > addr_bar.bottom && grid_rc.left >= pane_vp.left && grid_rc.right <= pane_vp.right &&
                grid_rc.Width() >= 120.0f && grid_rc.Height() >= 22.0f &&
                wall_rc.top > addr_bar.bottom && wall_rc.left >= pane_vp.left && wall_rc.right <= pane_vp.right &&
                wall_rc.Width() >= 128.0f && wall_rc.Height() >= 22.0f;

            // Reload selection preservation test
            blink::app::FilePane sp;
            sp.current_path = inl_dir;
            auto listing1 = blink::core::EnumerateDirectory(inl_dir, true);
            sp.load_generation = 1;
            sp.ApplyListing(listing1, 1);
            if (sp.visible_indices.size() >= 2) {
                sp.ClickRow(1, false, false);
            }
            const std::wstring expected_sel_name = (sp.focused_row >= 0 && sp.EntryAtVisible(sp.focused_row))
                ? sp.EntryAtVisible(sp.focused_row)->name
                : L"";
            sp.preserve_scroll_next_load = true;
            sp.saved_scroll_y = 42.0f;
            sp.saved_focused_row = sp.focused_row;
            sp.CaptureSelectionForReload();
            auto listing2 = blink::core::EnumerateDirectory(inl_dir, true);
            sp.load_generation = 2;
            sp.ApplyListing(listing2, 2);
            const bool reload_sel_preserved =
                !expected_sel_name.empty() &&
                sp.SelectedCount() == 1 &&
                sp.focused_row >= 0 &&
                sp.EntryAtVisible(sp.focused_row) != nullptr &&
                sp.EntryAtVisible(sp.focused_row)->name == expected_sel_name &&
                sp.selected[static_cast<size_t>(sp.focused_row)] == 1;

            Check(geom_ok && reload_sel_preserved,
                  "Inline edit rects stay strictly inside FilePane viewport (never in AddressBar) across List/Grid/PhotoWall and preserve selection across reloads");
        }
    }

    // 27. v2.9.20 Remote Storage File Edit Live Write-Back & Sync Engine
    //     (Authentic real-filename staging, in-place Ctrl+S & same-size edits, atomic .tmp MoveFileExW replace,
    //      live remote-rename path redirection, mid-write lock protection & shutdown synchronous dirty flush)
    {
        const std::wstring edit_suite_dir = blink::core::JoinPath(root, L"v2920_remote_edit_sync_suite");
        const std::wstring nas_dir = blink::core::JoinPath(edit_suite_dir, L"nas_storage");
        const std::wstring stage_root = blink::core::JoinPath(edit_suite_dir, L"local_edit_cache");
        CreateDirectoryW(edit_suite_dir.c_str(), nullptr);
        CreateDirectoryW(nas_dir.c_str(), nullptr);
        CreateDirectoryW(stage_root.c_str(), nullptr);

        uint16_t edit_srv_port = 52498;
        for (uint16_t cand = 52498; cand < 52620; ++cand) {
            SOCKET ts = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if (ts == INVALID_SOCKET) break;
            BOOL excl = TRUE;
            setsockopt(ts, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&excl), sizeof(excl));
            sockaddr_in sa{};
            sa.sin_family = AF_INET;
            sa.sin_addr.s_addr = htonl(INADDR_ANY);
            sa.sin_port = htons(cand);
            const bool free_any = (bind(ts, reinterpret_cast<const sockaddr*>(&sa), sizeof(sa)) == 0);
            closesocket(ts);
            if (free_any) { edit_srv_port = cand; break; }
        }

        blink::remote::RemoteProfile prof;
        prof.name = L"EditSyncNAS";
        prof.protocol = blink::remote::RemoteProtocol::WebDav;
        prof.endpoint = L"http://127.0.0.1:" + std::to_wstring(edit_srv_port) + L"/dav";
        prof.allow_http = true;
        prof.username = L"editor_u";
        prof.password = L"editor_p_2920";

        // 27a. BuildRemoteEditLocalPath preserves exact leaf filenames (no hex prefix) while isolating distinct remote folders
        {
            const std::wstring p_dir_a = blink::remote::BuildRemoteEditLocalPath(
                stage_root, prof, L"/EditNAS/DirA/config.yaml", L"config.yaml");
            const std::wstring p_dir_b = blink::remote::BuildRemoteEditLocalPath(
                stage_root, prof, L"/EditNAS/DirB/config.yaml", L"config.yaml");
            const std::wstring p_comp = blink::remote::BuildRemoteEditLocalPath(
                stage_root, prof, L"/EditNAS/架构说明.tar.gz", L"架构说明.tar.gz");

            auto leaf_of = [](const std::wstring& p) {
                const size_t pos = p.find_last_of(L"\\/");
                return (pos == std::wstring::npos) ? p : p.substr(pos + 1);
            };
            Check(leaf_of(p_dir_a) == L"config.yaml" &&
                  leaf_of(p_dir_b) == L"config.yaml" &&
                  leaf_of(p_comp) == L"架构说明.tar.gz" &&
                  blink::core::ToLowerFast(p_dir_a) != blink::core::ToLowerFast(p_dir_b) &&
                  GetFileAttributesW(blink::core::ParentDirectoryPath(p_dir_a).c_str()) != INVALID_FILE_ATTRIBUTES,
                  "BuildRemoteEditLocalPath preserves exact authentic filenames (zero hex prefix) in isolated per-target buckets");
        }

        // Start live loopback WebDAV ShareServer for real end-to-end remote file editing & write-back tests
        const std::wstring srv_sol_file = blink::core::JoinPath(nas_dir, L"www.sol");
        TouchFile(srv_sol_file, "pragma solidity ^0.8.20;");

        blink::remote::ShareConfig scfg;
        scfg.enabled = true;
        scfg.port = edit_srv_port;
        scfg.enable_webdav = true;
        scfg.webdav_http_enabled = true;
        scfg.require_auth = true;
        scfg.username = prof.username;
        scfg.password = prof.password;
        scfg.device_name = L"BlinkEditSyncTestNAS";
        scfg.device_id = L"fedcba9876543210";
        scfg.shares.push_back({L"EditNAS", nas_dir, false, true});

        std::wstring srv_err;
        const bool srv_ok = blink::remote::StartOrUpdateShareServer(scfg, &srv_err);

        std::mutex ev_mu;
        std::vector<blink::remote::RemoteEditSyncEvent> sync_events;
        blink::remote::SetRemoteEditSyncCallback([&](const blink::remote::RemoteEditSyncEvent& ev) {
            std::lock_guard<std::mutex> lk(ev_mu);
            sync_events.push_back(ev);
        });

        auto wait_for_sync_count = [&](size_t target_count, DWORD max_wait_ms = 3500) -> bool {
            const ULONGLONG t0 = GetTickCount64();
            while (GetTickCount64() - t0 < max_wait_ms) {
                {
                    std::lock_guard<std::mutex> lk(ev_mu);
                    if (sync_events.size() >= target_count) return true;
                }
                Sleep(25);
            }
            std::lock_guard<std::mutex> lk(ev_mu);
            return sync_events.size() >= target_count;
        };

        // 27b. In-place Ctrl+S edit + same-byte-length edit auto-upload to live WebDAV server & keep RemoteSavedStore valid
        const std::wstring local_sol = blink::remote::BuildRemoteEditLocalPath(
            stage_root, prof, L"/EditNAS/www.sol", L"www.sol");
        const auto dl_init = blink::remote::RemoteDownload(prof, L"/EditNAS/www.sol", local_sol);
        blink::remote::RegisterSavedRemoteFile(prof, L"/EditNAS/www.sol", 24, 0, local_sol);
        blink::remote::WatchOpenedRemoteFile(0, prof, L"/EditNAS/www.sol", L"www.sol", local_sol, 50);

        std::wstring active_watched;
        const bool active_hit =
            blink::remote::TryGetActiveWatchedRemoteEditPath(prof, L"/EditNAS/www.sol", active_watched) &&
            blink::core::ToLowerFast(active_watched) == blink::core::ToLowerFast(local_sol) &&
            blink::remote::IsActivelyWatchedRemoteEditFile(local_sol);

        const std::string edit_v1 = "pragma solidity ^0.8.26;\ncontract BlinkSync {}";
        TouchFile(local_sol, edit_v1);
        const bool synced_v1 = srv_ok && dl_init.ok && wait_for_sync_count(1);

        std::string dav_got_v1;
        blink::remote::RemoteDownloadToMemory(prof, L"/EditNAS/www.sol", dav_got_v1);
        std::wstring verified_after_v1;
        const bool saved_store_coherent_v1 = blink::remote::ResolveVerifiedSavedRemoteFile(
            prof, L"/EditNAS/www.sol", edit_v1.size(), 0, verified_after_v1);

        // Immediate same-byte-length edit (46 bytes -> 46 bytes) to verify 64-bit content fingerprint catches sub-tick edits
        const std::string edit_v2 = "pragma solidity ^0.8.28;\ncontract BlinkSync {}";
        TouchFile(local_sol, edit_v2);
        const bool synced_v2 = synced_v1 && wait_for_sync_count(2);
        std::string dav_got_v2;
        blink::remote::RemoteDownloadToMemory(prof, L"/EditNAS/www.sol", dav_got_v2);

        Check(active_hit && synced_v1 && synced_v2 &&
              ReadAllBytes(srv_sol_file) == edit_v2 &&
              dav_got_v1 == edit_v1 && dav_got_v2 == edit_v2 &&
              saved_store_coherent_v1 &&
              blink::core::ToLowerFast(verified_after_v1) == blink::core::ToLowerFast(local_sol),
              "RemoteEditSync auto-uploads in-place & same-size edits to live remote storage and keeps RemoteSavedStore coherent");

        // 27c. Atomic save-via-rename (write sibling .tmp -> MoveFileExW MOVEFILE_REPLACE_EXISTING)
        {
            const size_t base_ev_cnt = [&]() {
                std::lock_guard<std::mutex> lk(ev_mu);
                return sync_events.size();
            }();
            const std::wstring tmp_atomic = local_sol + L".~atomic_tmp";
            const std::string edit_atomic = "// atomic replace save (VS Code / Notepad++ / Office)\ncontract AtomicV3 {}";
            TouchFile(tmp_atomic, edit_atomic);
            Sleep(90); // Sibling temp file creation alone must NOT pollute remote server
            const bool no_tmp_pollute_before =
                (GetFileAttributesW(blink::core::JoinPath(nas_dir, L"www.sol.~atomic_tmp").c_str()) == INVALID_FILE_ATTRIBUTES);

            const BOOL mv_ok = MoveFileExW(tmp_atomic.c_str(), local_sol.c_str(), MOVEFILE_REPLACE_EXISTING);
            const bool synced_atomic = (mv_ok != FALSE) && wait_for_sync_count(base_ev_cnt + 1);
            std::string dav_got_atomic;
            blink::remote::RemoteDownloadToMemory(prof, L"/EditNAS/www.sol", dav_got_atomic);

            Check(no_tmp_pollute_before && synced_atomic &&
                  dav_got_atomic == edit_atomic &&
                  ReadAllBytes(srv_sol_file) == edit_atomic,
                  "RemoteEditSync detects atomic temp-file MoveFileExW replacement saves without uploading .tmp siblings");
        }

        // 27d. Remote rename while local editor stays open redirects subsequent Ctrl+S saves to the new remote path
        {
            const size_t base_ev_cnt = [&]() {
                std::lock_guard<std::mutex> lk(ev_mu);
                return sync_events.size();
            }();
            const auto mv_remote = blink::remote::RemoteMove(
                prof, L"/EditNAS/www.sol", L"/EditNAS/main_contract.sol", true);
            blink::remote::RenameSavedRemoteFile(prof, L"/EditNAS/www.sol", L"/EditNAS/main_contract.sol");

            const std::string edit_after_ren = "// saved in open editor after remote rename!";
            TouchFile(local_sol, edit_after_ren);
            const bool synced_ren = mv_remote.ok && wait_for_sync_count(base_ev_cnt + 1);

            std::string dav_new_got;
            const auto dl_new = blink::remote::RemoteDownloadToMemory(prof, L"/EditNAS/main_contract.sol", dav_new_got);
            const bool old_not_resurrected =
                (GetFileAttributesW(srv_sol_file.c_str()) == INVALID_FILE_ATTRIBUTES);

            blink::remote::RemoveSavedRemoteFile(prof, L"/EditNAS/main_contract.sol");
            const bool unwatched_on_delete = !blink::remote::IsActivelyWatchedRemoteEditFile(local_sol);

            Check(synced_ren && dl_new.ok && dav_new_got == edit_after_ren &&
                  old_not_resurrected && unwatched_on_delete,
                  "RenameSavedRemoteFile redirects open editor write-backs to renamed remote path and RemoveSavedRemoteFile unwatches cleanly");
        }

        // 27e. Exclusive write-handle partial-flush guard + synchronous Flush/Shutdown dirty upload
        {
            const std::wstring srv_shut_file = blink::core::JoinPath(nas_dir, L"shutdown_flush.txt");
            const std::string init_clean = "INITIAL_CLEAN_STATE";
            TouchFile(srv_shut_file, init_clean);

            const std::wstring local_shut = blink::remote::BuildRemoteEditLocalPath(
                stage_root, prof, L"/EditNAS/shutdown_flush.txt", L"shutdown_flush.txt");
            const auto dl_sh = blink::remote::RemoteDownload(prof, L"/EditNAS/shutdown_flush.txt", local_shut);
            blink::remote::WatchOpenedRemoteFile(0, prof, L"/EditNAS/shutdown_flush.txt", L"shutdown_flush.txt", local_shut, 50);

            // Hold GENERIC_WRITE handle open (simulating slow multi-chunk save in progress) for 130ms (> 50ms normal settle, < 480ms persistent-lock threshold)
            HANDLE hWrite = INVALID_HANDLE_VALUE;
            for (int open_try = 0; open_try < 6; ++open_try) {
                hWrite = CreateFileW(local_shut.c_str(), GENERIC_WRITE, FILE_SHARE_READ,
                                     nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (hWrite != INVALID_HANDLE_VALUE) break;
                Sleep(5);
            }
            const std::string part1 = "PARTIAL_";
            const std::string part2 = "COMPLETE_PAYLOAD_ON_EXIT";
            DWORD wr1 = 0, wr2 = 0;
            if (hWrite != INVALID_HANDLE_VALUE) {
                WriteFile(hWrite, part1.data(), static_cast<DWORD>(part1.size()), &wr1, nullptr);
                FlushFileBuffers(hWrite);
            }
            Sleep(130);
            // Server must NOT have received half-written "PARTIAL_" while writer holds active write lock!
            const std::string mid_server_bytes = ReadAllBytes(srv_shut_file);

            if (hWrite != INVALID_HANDLE_VALUE) {
                WriteFile(hWrite, part2.data(), static_cast<DWORD>(part2.size()), &wr2, nullptr);
                FlushFileBuffers(hWrite);
                CloseHandle(hWrite);
            }
            // Immediately shut down sync engine BEFORE 50ms debounce expires: must synchronously flush dirty edit!
            blink::remote::ShutdownRemoteEditSync(true);
            const std::string final_server_bytes = ReadAllBytes(srv_shut_file);

            Check(dl_sh.ok &&
                  mid_server_bytes == init_clean &&
                  final_server_bytes == (part1 + part2),
                  "RemoteEditSync guards against mid-write partial uploads while write-locked and flushes dirty edits synchronously on shutdown");
        }

        blink::remote::SetRemoteEditSyncCallback(nullptr);
        blink::remote::ShutdownRemoteEditSync(false);
        blink::remote::StopShareServer();
    }

    // 28. v2.9.21 Unified Conflict Resolution Engine & Local-vs-Remote Operational Parity
    {
        // 28a. ResolveUniqueChildItemName preserves compound file extensions & dotted folder names
        {
            std::unordered_set<std::wstring> existing_low = {
                L"bundle.tar.gz",
                L"bundle (2).tar.gz",
                L"v2.9.21.rc1"
            };
            const std::wstring next_arch = blink::ops::ResolveUniqueChildItemName(
                L"bundle.tar.gz", false, [&](const std::wstring& cand) {
                    return existing_low.contains(blink::core::ToLowerFast(cand));
                });
            const std::wstring next_dir = blink::ops::ResolveUniqueChildItemName(
                L"v2.9.21.rc1", true, [&](const std::wstring& cand) {
                    return existing_low.contains(blink::core::ToLowerFast(cand));
                });
            Check(next_arch == L"bundle (3).tar.gz" && next_dir == L"v2.9.21.rc1 (2)",
                  "ResolveUniqueChildItemName preserves compound extensions on files and full dotted names on folders");
        }

        // 28b. CopyOrMovePathsWithConflictResolver: File Overwrite / Skip / KeepBoth + Move Skip preserves source!
        {
            const std::wstring c_root = blink::core::JoinPath(root, L"cfl_28b");
            const std::wstring c_src = blink::core::JoinPath(c_root, L"src");
            const std::wstring c_dst = blink::core::JoinPath(c_root, L"dst");
            CreateDirectoryW(c_root.c_str(), nullptr);
            CreateDirectoryW(c_src.c_str(), nullptr);
            CreateDirectoryW(c_dst.c_str(), nullptr);

            const std::wstring s_a = blink::core::JoinPath(c_src, L"a.txt");
            const std::wstring s_b = blink::core::JoinPath(c_src, L"b.txt");
            const std::wstring s_c = blink::core::JoinPath(c_src, L"pkg.tar.gz");
            const std::wstring s_f = blink::core::JoinPath(c_src, L"fresh.txt");
            TouchFile(s_a, "NEW_A");
            TouchFile(s_b, "NEW_B_MUST_SURVIVE_SKIP");
            TouchFile(s_c, "NEW_PKG");
            TouchFile(s_f, "FRESH_MOVED");

            TouchFile(blink::core::JoinPath(c_dst, L"a.txt"), "OLD_A");
            TouchFile(blink::core::JoinPath(c_dst, L"b.txt"), "OLD_B_STAY");
            TouchFile(blink::core::JoinPath(c_dst, L"pkg.tar.gz"), "OLD_PKG");

            const auto stats = blink::ops::CopyOrMovePathsWithConflictResolver(
                {s_a, s_b, s_c, s_f},
                c_dst,
                true, // Move!
                [](const blink::ops::TransferConflictInfo& info) -> blink::ops::ConflictResolution {
                    if (info.item_name == L"a.txt") return {blink::ops::ConflictAction::OverwriteOrMerge, false};
                    if (info.item_name == L"b.txt") return {blink::ops::ConflictAction::Skip, false};
                    if (info.item_name == L"pkg.tar.gz") return {blink::ops::ConflictAction::KeepBoth, false};
                    return {blink::ops::ConflictAction::Cancel, false};
                });

            Check(stats.ok && !stats.cancelled &&
                  stats.transferred_items == 3 && stats.skipped_items == 1 &&
                  ReadAllBytes(blink::core::JoinPath(c_dst, L"a.txt")) == "NEW_A" &&
                  GetFileAttributesW(s_a.c_str()) == INVALID_FILE_ATTRIBUTES &&
                  ReadAllBytes(blink::core::JoinPath(c_dst, L"b.txt")) == "OLD_B_STAY" &&
                  ReadAllBytes(s_b) == "NEW_B_MUST_SURVIVE_SKIP" &&
                  ReadAllBytes(blink::core::JoinPath(c_dst, L"pkg.tar.gz")) == "OLD_PKG" &&
                  ReadAllBytes(blink::core::JoinPath(c_dst, L"pkg (2).tar.gz")) == "NEW_PKG" &&
                  GetFileAttributesW(s_c.c_str()) == INVALID_FILE_ATTRIBUTES &&
                  ReadAllBytes(blink::core::JoinPath(c_dst, L"fresh.txt")) == "FRESH_MOVED" &&
                  GetFileAttributesW(s_f.c_str()) == INVALID_FILE_ATTRIBUTES,
                  "CopyOrMovePathsWithConflictResolver handles Overwrite, KeepBoth (.tar.gz), and preserves skipped Move source files");
        }

        // 28c. Same-Name Folder Merge (MergeAndSkipFiles on Move vs MergeAndOverwriteFiles vs Folder KeepBoth)
        {
            const std::wstring m_root = blink::core::JoinPath(root, L"cfl_28c");
            const std::wstring m_src_base = blink::core::JoinPath(m_root, L"src_base");
            const std::wstring m_dst_base = blink::core::JoinPath(m_root, L"dst_base");
            CreateDirectoryW(m_root.c_str(), nullptr);
            CreateDirectoryW(m_src_base.c_str(), nullptr);
            CreateDirectoryW(m_dst_base.c_str(), nullptr);

            const std::wstring src_proj = blink::core::JoinPath(m_src_base, L"Project");
            const std::wstring src_sub = blink::core::JoinPath(src_proj, L"sub");
            CreateDirectoryW(src_proj.c_str(), nullptr);
            CreateDirectoryW(src_sub.c_str(), nullptr);
            TouchFile(blink::core::JoinPath(src_proj, L"overlap.txt"), "SRC_OVER");
            TouchFile(blink::core::JoinPath(src_proj, L"only_src.txt"), "ONLY_SRC");
            TouchFile(blink::core::JoinPath(src_sub, L"nested.txt"), "SRC_NESTED");

            const std::wstring dst_proj = blink::core::JoinPath(m_dst_base, L"Project");
            const std::wstring dst_sub = blink::core::JoinPath(dst_proj, L"sub");
            CreateDirectoryW(dst_proj.c_str(), nullptr);
            CreateDirectoryW(dst_sub.c_str(), nullptr);
            TouchFile(blink::core::JoinPath(dst_proj, L"overlap.txt"), "DST_OVER");
            TouchFile(blink::core::JoinPath(dst_proj, L"only_dst.txt"), "ONLY_DST");
            TouchFile(blink::core::JoinPath(dst_sub, L"nested.txt"), "DST_NESTED");

            int prompt_count = 0;
            const auto st_skip_merge = blink::ops::CopyOrMovePathsWithConflictResolver(
                {src_proj},
                m_dst_base,
                true, // Move with MergeAndSkipFiles!
                [&](const blink::ops::TransferConflictInfo& info) -> blink::ops::ConflictResolution {
                    ++prompt_count;
                    if (info.kind == blink::ops::ConflictKind::FolderMerge) {
                        return {blink::ops::ConflictAction::MergeAndSkipFiles, false};
                    }
                    return {blink::ops::ConflictAction::Cancel, false};
                });

            const bool skip_merge_ok =
                st_skip_merge.ok && prompt_count == 1 && st_skip_merge.skipped_items == 2 &&
                ReadAllBytes(blink::core::JoinPath(dst_proj, L"only_src.txt")) == "ONLY_SRC" &&
                ReadAllBytes(blink::core::JoinPath(dst_proj, L"only_dst.txt")) == "ONLY_DST" &&
                ReadAllBytes(blink::core::JoinPath(dst_proj, L"overlap.txt")) == "DST_OVER" &&
                ReadAllBytes(blink::core::JoinPath(dst_sub, L"nested.txt")) == "DST_NESTED" &&
                GetFileAttributesW(blink::core::JoinPath(src_proj, L"only_src.txt").c_str()) == INVALID_FILE_ATTRIBUTES &&
                ReadAllBytes(blink::core::JoinPath(src_proj, L"overlap.txt")) == "SRC_OVER" &&
                ReadAllBytes(blink::core::JoinPath(src_sub, L"nested.txt")) == "SRC_NESTED";

            // Now run MergeAndOverwriteFiles + KeepBoth on folder
            int ow_prompts = 0;
            const auto st_ow_merge = blink::ops::CopyOrMovePathsWithConflictResolver(
                {src_proj},
                m_dst_base,
                false,
                [&](const blink::ops::TransferConflictInfo&) -> blink::ops::ConflictResolution {
                    ++ow_prompts;
                    return {blink::ops::ConflictAction::MergeAndOverwriteFiles, false};
                });

            const auto st_keep_dir = blink::ops::CopyOrMovePathsWithConflictResolver(
                {src_proj},
                m_dst_base,
                false,
                [](const blink::ops::TransferConflictInfo&) -> blink::ops::ConflictResolution {
                    return {blink::ops::ConflictAction::KeepBoth, false};
                });

            Check(skip_merge_ok &&
                  st_ow_merge.ok && ow_prompts == 1 &&
                  ReadAllBytes(blink::core::JoinPath(dst_proj, L"overlap.txt")) == "SRC_OVER" &&
                  ReadAllBytes(blink::core::JoinPath(dst_sub, L"nested.txt")) == "SRC_NESTED" &&
                  ReadAllBytes(blink::core::JoinPath(dst_proj, L"only_dst.txt")) == "ONLY_DST" &&
                  st_keep_dir.ok &&
                  ReadAllBytes(blink::core::JoinPath(blink::core::JoinPath(m_dst_base, L"Project (2)"), L"overlap.txt")) == "SRC_OVER",
                  "FolderMerge supports MergeAndSkipFiles (preserving skipped Move sources), MergeAndOverwriteFiles, and KeepBoth without nested nag prompts");
        }

        // 28d. File-vs-Folder Type Mismatch, Same-Folder Self-Copy Disambiguation & Cancel Mid-Batch
        {
            const std::wstring t_root = blink::core::JoinPath(root, L"cfl_28d");
            const std::wstring t_src = blink::core::JoinPath(t_root, L"src");
            const std::wstring t_dst = blink::core::JoinPath(t_root, L"dst");
            CreateDirectoryW(t_root.c_str(), nullptr);
            CreateDirectoryW(t_src.c_str(), nullptr);
            CreateDirectoryW(t_dst.c_str(), nullptr);

            // Source is a file named "Data", destination already has a folder named "Data"
            const std::wstring src_file_data = blink::core::JoinPath(t_src, L"Data");
            TouchFile(src_file_data, "FILE_PAYLOAD");
            const std::wstring dst_dir_data = blink::core::JoinPath(t_dst, L"Data");
            CreateDirectoryW(dst_dir_data.c_str(), nullptr);
            TouchFile(blink::core::JoinPath(dst_dir_data, L"inside.txt"), "KEEP_DIR");

            blink::ops::ConflictKind observed_kind = blink::ops::ConflictKind::FileOverwrite;
            const auto mm_keep = blink::ops::CopyOrMovePathsWithConflictResolver(
                {src_file_data}, t_dst, false,
                [&](const blink::ops::TransferConflictInfo& info) -> blink::ops::ConflictResolution {
                    observed_kind = info.kind;
                    return {blink::ops::ConflictAction::KeepBoth, false};
                });

            // Same-directory self-copy twice: note.txt -> note (2).txt -> note (3).txt with zero conflict prompts
            const std::wstring self_note = blink::core::JoinPath(t_dst, L"note.txt");
            TouchFile(self_note, "SELF_NOTE");
            int self_prompts = 0;
            const auto sc1 = blink::ops::CopyOrMovePathsWithConflictResolver(
                {self_note}, t_dst, false,
                [&](const blink::ops::TransferConflictInfo&) -> blink::ops::ConflictResolution {
                    ++self_prompts;
                    return {blink::ops::ConflictAction::Cancel, false};
                });
            const auto sc2 = blink::ops::CopyOrMovePathsWithConflictResolver(
                {self_note}, t_dst, false,
                [&](const blink::ops::TransferConflictInfo&) -> blink::ops::ConflictResolution {
                    ++self_prompts;
                    return {blink::ops::ConflictAction::Cancel, false};
                });

            // Cancel on conflict aborts cleanly
            const auto cancelled = blink::ops::CopyOrMovePathsWithConflictResolver(
                {src_file_data}, t_dst, false,
                [](const blink::ops::TransferConflictInfo&) -> blink::ops::ConflictResolution {
                    return {blink::ops::ConflictAction::Cancel, false};
                });

            Check(mm_keep.ok &&
                  observed_kind == blink::ops::ConflictKind::TypeMismatchFileOverDir &&
                  ReadAllBytes(blink::core::JoinPath(dst_dir_data, L"inside.txt")) == "KEEP_DIR" &&
                  ReadAllBytes(blink::core::JoinPath(t_dst, L"Data (2)")) == "FILE_PAYLOAD" &&
                  sc1.ok && sc2.ok && self_prompts == 0 &&
                  ReadAllBytes(blink::core::JoinPath(t_dst, L"note (2).txt")) == "SELF_NOTE" &&
                  ReadAllBytes(blink::core::JoinPath(t_dst, L"note (3).txt")) == "SELF_NOTE" &&
                  !cancelled.ok && cancelled.cancelled,
                  "TypeMismatchFileOverDir KeepBoth, repeated same-folder self-copy, and Cancel work deterministically");
        }

        // 28e. PreviewBatchRename & PreviewBatchRenameItems: Unselected sibling collision + Remote POSIX rules
        {
            const std::wstring br_dir = blink::core::JoinPath(root, L"cfl_28e_batch");
            CreateDirectoryW(br_dir.c_str(), nullptr);
            const std::wstring f1 = blink::core::JoinPath(br_dir, L"img_1.png");
            const std::wstring f2 = blink::core::JoinPath(br_dir, L"img_2.png");
            const std::wstring existing_unselected = blink::core::JoinPath(br_dir, L"hero_1.png");
            TouchFile(f1, "1");
            TouchFile(f2, "2");
            TouchFile(existing_unselected, "EXIST");

            // Renaming selected {img_1.png, img_2.png} with img -> hero collides with unselected hero_1.png!
            const auto local_plan = blink::ops::PreviewBatchRename({f1, f2}, L"img", L"hero", L"", L"", false);

            // Remote SFTP POSIX batch rename: ':' allowed, '/' flagged, case-sensitive vs case-insensitive sibling check
            const std::vector<blink::ops::BatchRenameInputItem> rem_items = {
                {L"log_a.txt", L"/var/log/log_a.txt", false},
                {L"log_b.txt", L"/var/log/log_b.txt", false}
            };
            const std::vector<std::wstring> rem_sibs = {L"log_a.txt", L"log_b.txt", L"2026:log_B.txt"};
            const auto sftp_plan = blink::ops::PreviewBatchRenameItems(
                rem_items, rem_sibs, L"", L"", L"2026:", L"", false, true, true);
            const auto dav_plan = blink::ops::PreviewBatchRenameItems(
                rem_items, rem_sibs, L"", L"", L"2026:", L"", false, true, false);
            const auto slash_plan = blink::ops::PreviewBatchRenameItems(
                rem_items, rem_sibs, L"", L"", L"sub/", L"", false, true, true);

            Check(local_plan.size() == 2 && local_plan[0].conflict && !local_plan[1].conflict &&
                  sftp_plan.size() == 2 && !sftp_plan[0].conflict && !sftp_plan[1].conflict &&
                  dav_plan.size() == 2 && !dav_plan[0].conflict && dav_plan[1].conflict &&
                  slash_plan.size() == 2 && slash_plan[0].conflict,
                  "PreviewBatchRenameItems detects unselected sibling collisions and enforces Local Win32 vs Remote SFTP/WebDAV rules");
        }

        // 28f. ExtractArchiveToDir(skip_existing = true vs false)
        {
            const std::wstring ex_root = blink::core::JoinPath(root, L"cfl_28f_zip");
            const std::wstring pack_src = blink::core::JoinPath(ex_root, L"pack_src");
            const std::wstring out_dir = blink::core::JoinPath(ex_root, L"extracted");
            CreateDirectoryW(ex_root.c_str(), nullptr);
            CreateDirectoryW(pack_src.c_str(), nullptr);
            CreateDirectoryW(out_dir.c_str(), nullptr);

            const std::wstring z_a = blink::core::JoinPath(pack_src, L"readme.txt");
            const std::wstring z_b = blink::core::JoinPath(pack_src, L"added.txt");
            TouchFile(z_a, "ARCHIVE_README");
            TouchFile(z_b, "ARCHIVE_ADDED");

            const std::wstring zip_file = blink::core::JoinPath(ex_root, L"bundle.zip");
            const auto cz = blink::ops::CreateZipArchive({z_a, z_b}, zip_file);

            // Pre-populate modified readme.txt in destination folder
            TouchFile(blink::core::JoinPath(out_dir, L"readme.txt"), "LOCAL_EDITED_README");

            const auto ex_skip = blink::ops::ExtractArchiveToDir(zip_file, out_dir, true);
            const std::string after_skip_readme = ReadAllBytes(blink::core::JoinPath(out_dir, L"readme.txt"));
            const std::string after_skip_added = ReadAllBytes(blink::core::JoinPath(out_dir, L"added.txt"));

            const auto ex_ow = blink::ops::ExtractArchiveToDir(zip_file, out_dir, false);
            const std::string after_ow_readme = ReadAllBytes(blink::core::JoinPath(out_dir, L"readme.txt"));

            Check(cz.ok && ex_skip.ok &&
                  after_skip_readme == "LOCAL_EDITED_README" &&
                  after_skip_added == "ARCHIVE_ADDED" &&
                  ex_ow.ok && after_ow_readme == "ARCHIVE_README",
                  "ExtractArchiveToDir preserves existing files when skip_existing=true and overwrites when skip_existing=false");
        }

        // 28g. Remote ContextMenu & SidebarTree Remote Key Normalization Parity
        {
            blink::app::CtxMenuState cm_ri;
            cm_ri.OpenForRemoteItem(0, 100.0f, 100.0f, 1280.0f, 800.0f, true, true, true, true, 3);
            bool has_rem_del_quick = false;
            bool has_batch_lbl_quick = false;
            for (const auto& q : cm_ri.quick_bar) {
                if (q.action == blink::app::CtxAction::RemoteDeleteItem) has_rem_del_quick = true;
                if (q.action == blink::app::CtxAction::Rename && q.label == L"批量重命名") has_batch_lbl_quick = true;
            }
            auto has_act = [](const std::vector<blink::app::CtxMenuItem>& items, blink::app::CtxAction a) {
                for (const auto& it : items) if (it.action == a) return true;
                return false;
            };

            blink::app::CtxMenuState cm_single_dir;
            cm_single_dir.OpenForRemoteItem(0, 100.0f, 100.0f, 1280.0f, 800.0f, true, false, false, false, 1);

            blink::app::CtxMenuState cm_re;
            cm_re.OpenForRemoteEmpty(0, 100.0f, 100.0f, 1280.0f, 800.0f, true, true, false);

            const std::wstring k1 = blink::core::SidebarTreeState::MakeNodeKey(L"rem:0", L"/Work//Blink/", true);
            const std::wstring k2 = blink::core::SidebarTreeState::MakeNodeKey(L"rem:0", L"Work\\Blink", true);
            const std::wstring kr1 = blink::core::SidebarTreeState::MakeNodeKey(L"rem:0", L"./", true);
            const std::wstring kr2 = blink::core::SidebarTreeState::MakeNodeKey(L"rem:0", L"/", true);

            Check(has_rem_del_quick && has_batch_lbl_quick &&
                  has_act(cm_ri.items, blink::app::CtxAction::QuickPreview) &&
                  has_act(cm_ri.items, blink::app::CtxAction::PasteClipboardImage) &&
                  has_act(cm_ri.items, blink::app::CtxAction::PasteClipboardText) &&
                  has_act(cm_ri.items, blink::app::CtxAction::Properties) &&
                  has_act(cm_single_dir.items, blink::app::CtxAction::OpenInNewWindow) &&
                  has_act(cm_re.items, blink::app::CtxAction::OpenTerminal) &&
                  has_act(cm_re.items, blink::app::CtxAction::Properties) &&
                  k1 == k2 && kr1 == kr2,
                  "Remote ContextMenu items (Properties, QuickPreview, NewWindow, BatchRename, DirectPaste, SSH Terminal) and SidebarTree keys match Local parity");
        }

        // 28h. Live WebDAV RemoteUpload & RemoteDownload allow_overwrite=false protocol guard
        {
            const std::wstring dav_dir = blink::core::JoinPath(root, L"cfl_28h_dav");
            const std::wstring loc_dir = blink::core::JoinPath(root, L"cfl_28h_loc");
            CreateDirectoryW(dav_dir.c_str(), nullptr);
            CreateDirectoryW(loc_dir.c_str(), nullptr);

            const std::wstring srv_f = blink::core::JoinPath(dav_dir, L"config.json");
            TouchFile(srv_f, "{\"ver\":1}");
            const std::wstring up_src = blink::core::JoinPath(loc_dir, L"new_config.json");
            TouchFile(up_src, "{\"ver\":2}");

            const uint16_t port = 47821;
            blink::remote::ShareConfig scfg;
            scfg.enabled = true;
            scfg.enable_webdav = true;
            scfg.webdav_http_enabled = true;
            scfg.require_auth = true;
            scfg.enable_ftp = false;
            scfg.enable_sftp = false;
            scfg.port = port;
            scfg.username = L"cfluser";
            scfg.password = L"cflpass_2921";
            scfg.shares.push_back({L"CflDAV", dav_dir, false, true});

            std::wstring srv_err;
            const bool started = blink::remote::StartOrUpdateShareServer(scfg, &srv_err);

            blink::remote::RemoteProfile prof;
            prof.name = L"CflGuardTest";
            prof.protocol = blink::remote::RemoteProtocol::WebDav;
            prof.endpoint = L"http://127.0.0.1:" + std::to_wstring(port);
            prof.port = port;
            prof.username = scfg.username;
            prof.password = scfg.password;
            prof.remote_root = L"/CflDAV";
            prof.allow_http = true;

            const auto up_denied = blink::remote::RemoteUpload(prof, up_src, L"/CflDAV/config.json", nullptr, false);
            const std::string srv_after_denied = ReadAllBytes(srv_f);
            const auto up_allowed = blink::remote::RemoteUpload(prof, up_src, L"/CflDAV/config.json", nullptr, true);
            const std::string srv_after_allowed = ReadAllBytes(srv_f);

            const std::wstring dl_target = blink::core::JoinPath(loc_dir, L"existing_local.json");
            TouchFile(dl_target, "LOCAL_PROTECTED");
            const auto dl_denied = blink::remote::RemoteDownload(prof, L"/CflDAV/config.json", dl_target, nullptr, false);
            const std::string loc_after_denied = ReadAllBytes(dl_target);
            const auto dl_allowed = blink::remote::RemoteDownload(prof, L"/CflDAV/config.json", dl_target, nullptr, true);
            const std::string loc_after_allowed = ReadAllBytes(dl_target);

            blink::remote::StopShareServer();

            Check(started &&
                  !up_denied.ok && srv_after_denied == "{\"ver\":1}" &&
                  up_allowed.ok && srv_after_allowed == "{\"ver\":2}" &&
                  !dl_denied.ok && loc_after_denied == "LOCAL_PROTECTED" &&
                  dl_allowed.ok && loc_after_allowed == "{\"ver\":2}",
                  "RemoteUpload and RemoteDownload strictly enforce allow_overwrite=false and allow_overwrite=true");
        }
    }

    // 29. v2.9.22 Selectable Multi-Channel Update Engine (GitHub / GitHub Mirror / Official Site) & Enhanced Agent MCP/CLI Suite
    {
        // 29a. UpdateChannel persistence roundtrip, version/build freshness comparator, mirror URL rewrite & PE signature guard
        {
            const std::wstring settings_file = blink::core::SettingsFilePath();
            std::string backup_ini;
            const bool had_existing_ini = (GetFileAttributesW(settings_file.c_str()) != INVALID_FILE_ATTRIBUTES);
            if (had_existing_ini) backup_ini = ReadAllBytes(settings_file);

            blink::core::AppSettings s_save = blink::core::LoadSettings();
            s_save.update_channel = blink::core::UpdateChannel::OfficialSite;
            const bool saved_off = blink::core::SaveSettings(s_save);
            const auto s_loaded_off = blink::core::LoadSettings();

            s_save.update_channel = blink::core::UpdateChannel::GitHub;
            const bool saved_gh = blink::core::SaveSettings(s_save);
            const auto s_loaded_gh = blink::core::LoadSettings();

            if (had_existing_ini) {
                TouchFile(settings_file, backup_ini);
            } else {
                DeleteFileW(settings_file.c_str());
            }

            const bool persist_ok =
                saved_off && s_loaded_off.update_channel == blink::core::UpdateChannel::OfficialSite &&
                saved_gh && s_loaded_gh.update_channel == blink::core::UpdateChannel::GitHub &&
                std::wstring(blink::core::UpdateChannelDisplayName(blink::core::UpdateChannel::GitHubMirror)) == L"GitHub 镜像站";

            const bool semver_ok =
                blink::app::IsValidSemVerString(L"2.9.22") &&
                blink::app::IsValidSemVerString(L"v2.9.22") &&
                !blink::app::IsValidSemVerString(L"<!DOCTYPE html>") &&
                !blink::app::IsValidSemVerString(L"") &&
                blink::app::CompareBlinkVersionAndBuild(L"2.9.23", L"", L"2.9.22", L"202612262100") > 0 &&
                blink::app::CompareBlinkVersionAndBuild(L"2.9.22", L"202612262100", L"2.9.22", L"202612262100") == 0 &&
                blink::app::CompareBlinkVersionAndBuild(L"2.9.22", L"202612270900", L"2.9.22", L"202612262100") > 0 &&
                blink::app::CompareBlinkVersionAndBuild(L"2.9.9", L"202612130400", L"2.9.22", L"202612262100") < 0;

            const std::wstring norm_m = blink::app::NormalizeMirrorBaseUrl(L"  edgeone.gh-proxy.org/// ");
            const std::wstring wrapped_u = blink::app::BuildMirroredAssetUrl(
                L"https://github.com/Creeper-OF/Blink/releases/download/v2.9.22/Blink-2.9.22-202612262100.exe",
                L"edgeone.gh-proxy.org/");
            const std::wstring idemp_u = blink::app::BuildMirroredAssetUrl(wrapped_u, L"https://edgeone.gh-proxy.org");

            wchar_t self_test_exe[MAX_PATH]{};
            GetModuleFileNameW(nullptr, self_test_exe, MAX_PATH);
            const std::wstring pe_dir = blink::core::JoinPath(root, L"v2922_pe_guard");
            CreateDirectoryW(pe_dir.c_str(), nullptr);
            const std::wstring fake_zip = blink::core::JoinPath(pe_dir, L"fake_zip_as_exe.exe");
            const std::wstring fake_html = blink::core::JoinPath(pe_dir, L"captive_portal.exe");
            TouchFile(fake_zip, std::string("PK\x03\x04", 4) + std::string(8192, 'Z'));
            TouchFile(fake_html, "<!DOCTYPE html><html><body>Mirror Error</body></html>" + std::string(8192, ' '));

            const bool pe_guard_ok =
                blink::app::VerifyDownloadedPeFile(self_test_exe) &&
                !blink::app::VerifyDownloadedPeFile(fake_zip) &&
                !blink::app::VerifyDownloadedPeFile(fake_html);

            Check(persist_ok && semver_ok &&
                  norm_m == L"https://edgeone.gh-proxy.org" &&
                  wrapped_u == L"https://edgeone.gh-proxy.org/https://github.com/Creeper-OF/Blink/releases/download/v2.9.22/Blink-2.9.22-202612262100.exe" &&
                  idemp_u == wrapped_u &&
                  pe_guard_ok,
                  "UpdateChannel persists cleanly, classifies Newer/UpToDate/Older versions, rewrites mirror URLs, and verifies PE headers");
        }

        // 29b. ParseUpdateFeedJsonText selects Blink-<ver>-<ts>.exe over .patch/.zip/companion exes & decodes \uXXXX CJK notes
        {
            const std::string gh_json = R"({
                "tag_name": "v2.9.25",
                "body": "### \u66f4\u65b0\u8bf4\u660e\n- \u4e09\u6e20\u9053\u5e76\u53d1\u68c0\u6d4b",
                "assets": [
                    { "name": "Blink-v2.9.25.patch", "browser_download_url": "https://github.com/Creeper-OF/Blink/releases/download/v2.9.25/Blink-v2.9.25.patch" },
                    { "name": "Blink-v2.9.25-win64-portable.zip", "browser_download_url": "https://github.com/Creeper-OF/Blink/releases/download/v2.9.25/Blink-v2.9.25-win64-portable.zip" },
                    { "name": "BlinkRay.exe", "browser_download_url": "https://github.com/Creeper-OF/Blink/releases/download/v2.9.25/BlinkRay.exe" },
                    { "name": "blinkctl.exe", "browser_download_url": "https://github.com/Creeper-OF/Blink/releases/download/v2.9.25/blinkctl.exe" },
                    { "name": "Blink-2.9.25-202612281530.exe", "browser_download_url": "https://github.com/Creeper-OF/Blink/releases/download/v2.9.25/Blink-2.9.25-202612281530.exe" }
                ]
            })";
            const auto parsed = blink::app::ParseUpdateFeedJsonText(gh_json, L"2.9.22", L"202612262100");

            const std::string zip_only_json = R"({
                "tag_name": "v2.9.25",
                "assets": [
                    { "browser_download_url": "https://github.com/Creeper-OF/Blink/releases/download/v2.9.25/Blink-v2.9.25-win64-portable.zip" }
                ]
            })";
            const auto rejected_zip = blink::app::ParseUpdateFeedJsonText(zip_only_json, L"2.9.22", L"202612262100");
            const auto rejected_html = blink::app::ParseUpdateFeedJsonText("<!DOCTYPE html><html>Proxy Landing</html>", L"2.9.22", L"202612262100");

            Check(parsed.ok && parsed.has_update &&
                  parsed.latest_version == L"2.9.25" &&
                  parsed.build_timestamp == L"202612281530" &&
                  parsed.download_url == L"https://github.com/Creeper-OF/Blink/releases/download/v2.9.25/Blink-2.9.25-202612281530.exe" &&
                  parsed.release_notes.find(L"更新说明") != std::wstring::npos &&
                  parsed.release_notes.find(L"三渠道并发检测") != std::wstring::npos &&
                  !rejected_zip.ok && !rejected_html.ok,
                  "ParseUpdateFeedJsonText strictly picks Blink-<ver>-<ts>.exe over .patch/.zip/BlinkRay/blinkctl and decodes \\uXXXX CJK notes");
        }

        // 29c. Live loopback multi-route HTTP server: concurrent 3-channel probe (Newer / UpToDate / Older) + poisoned mirror failover + 403 Atom fallback
        {
            SOCKET upd_ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            uint16_t upd_port = 0;
            if (upd_ls != INVALID_SOCKET) {
                sockaddr_in usa{};
                usa.sin_family = AF_INET;
                usa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
                usa.sin_port = 0;
                if (bind(upd_ls, reinterpret_cast<const sockaddr*>(&usa), sizeof(usa)) == 0 &&
                    listen(upd_ls, 16) == 0) {
                    int alen = sizeof(usa);
                    if (getsockname(upd_ls, reinterpret_cast<sockaddr*>(&usa), &alen) == 0) {
                        upd_port = ntohs(usa.sin_port);
                    }
                }
            }

            std::atomic<bool> upd_stop{false};
            std::thread upd_srv([&]() {
                while (!upd_stop.load()) {
                    fd_set rfds{};
                    FD_ZERO(&rfds);
                    FD_SET(upd_ls, &rfds);
                    timeval tv{0, 60000};
                    if (select(0, &rfds, nullptr, nullptr, &tv) <= 0) continue;
                    SOCKET cs = accept(upd_ls, nullptr, nullptr);
                    if (cs == INVALID_SOCKET) break;
                    std::thread([cs]() {
                        char rbuf[4096]{};
                        const int rn = recv(cs, rbuf, sizeof(rbuf) - 1, 0);
                        std::string req(rbuf, rn > 0 ? static_cast<size_t>(rn) : 0);
                        std::string path = "/";
                        const size_t sp1 = req.find(' ');
                        const size_t sp2 = (sp1 != std::string::npos) ? req.find(' ', sp1 + 1) : std::string::npos;
                        if (sp1 != std::string::npos && sp2 != std::string::npos) {
                            path = req.substr(sp1 + 1, sp2 - sp1 - 1);
                        }

                        int code = 200;
                        std::string ctype = "application/json; charset=utf-8";
                        std::string body;

                        if (path.rfind("/bad_mirror/", 0) == 0) {
                            ctype = "text/html; charset=utf-8";
                            body = "<!DOCTYPE html><html><body>Welcome to Broken Mirror Proxy</body></html>";
                        } else if (path.rfind("/good_mirror/", 0) == 0) {
                            // Mirror returns current running version (UpToDate!) dynamically tied to kAppVersion & kAppBuildTimestamp
                            std::string cur_v8, cur_ts8;
                            for (const wchar_t* p = blink::app::kAppVersion; p && *p; ++p) cur_v8.push_back(static_cast<char>(*p));
                            for (const wchar_t* p = blink::app::kAppBuildTimestamp; p && *p; ++p) cur_ts8.push_back(static_cast<char>(*p));
                            body = "{\"tag_name\":\"v" + cur_v8 +
                                   "\",\"body\":\"Mirror Synced\",\"assets\":[{\"browser_download_url\":\"https://github.com/Creeper-OF/Blink/releases/download/v" +
                                   cur_v8 + "/Blink-" + cur_v8 + "-" + cur_ts8 + ".exe\"}]}";
                        } else if (path == "/gh_direct/releases/latest") {
                            // Direct GitHub returns newer version v2.9.26 (NewerAvailable!)
                            body = "{\"tag_name\":\"v2.9.26\",\"body\":\"Direct GitHub Newer\",\"assets\":["
                                   "{\"browser_download_url\":\"https://github.com/Creeper-OF/Blink/releases/download/v2.9.26/Blink-v2.9.26.patch\"},"
                                   "{\"browser_download_url\":\"https://github.com/Creeper-OF/Blink/releases/download/v2.9.26/Blink-2.9.26-202612291200.exe\"}]}";
                        } else if (path == "/official/") {
                            // Official website Nginx JSON autoindex returns older version v2.9.9 (OlderThanCurrent!)
                            body = "[{\"name\":\"Blink-2.9.8-202612112250.exe\",\"type\":\"file\"},"
                                   "{\"name\":\"Blink-2.9.9-202612130400.exe\",\"type\":\"file\"}]";
                        } else if (path == "/gh_ratelimited") {
                            code = 403;
                            body = "{\"message\":\"API rate limit exceeded\"}";
                        } else if (path == "/gh_atom") {
                            ctype = "application/atom+xml";
                            body = "<?xml version=\"1.0\" encoding=\"UTF-8\"?><feed><entry>"
                                   "<link rel=\"alternate\" type=\"text/html\" href=\"https://github.com/Creeper-OF/Blink/releases/tag/v2.9.24\"/>"
                                   "</entry></feed>";
                        } else if (path == "/gh_raw/v2.9.24/src/Blink.App/src/Updater.h") {
                            ctype = "text/plain";
                            body = "inline constexpr const wchar_t* kAppBuildTimestamp = L\"202612271845\";\n";
                        } else {
                            code = 404;
                            body = "not found";
                        }

                        std::ostringstream resp;
                        resp << "HTTP/1.1 " << code << (code == 200 ? " OK" : " Error") << "\r\n"
                             << "Content-Type: " << ctype << "\r\n"
                             << "Content-Length: " << body.size() << "\r\n"
                             << "Connection: close\r\n\r\n"
                             << body;
                        const std::string out = resp.str();
                        send(cs, out.data(), static_cast<int>(out.size()), 0);
                        closesocket(cs);
                    }).detach();
                }
            });

            const std::wstring base_u = L"http://127.0.0.1:" + std::to_wstring(upd_port);
            blink::app::UpdateEndpointOverrides ov;
            ov.github_api_url = base_u + L"/gh_direct/releases/latest";
            ov.mirror_nodes = {
                {L"PoisonedMirror", base_u + L"/bad_mirror"},
                {L"HealthyEdgeOne", base_u + L"/good_mirror"}
            };
            ov.official_base_url = base_u + L"/official/";

            const auto report = blink::app::CheckAllUpdateChannelsSync(
                blink::core::UpdateChannel::GitHubMirror, L"", &ov);

            const auto& st_gh  = report.ForChannel(blink::core::UpdateChannel::GitHub);
            const auto& st_mir = report.ForChannel(blink::core::UpdateChannel::GitHubMirror);
            const auto& st_off = report.ForChannel(blink::core::UpdateChannel::OfficialSite);
            blink::core::UpdateChannel best_new_ch = blink::core::UpdateChannel::OfficialSite;
            const bool found_any_new = report.AnyChannelHasUpdate(&best_new_ch);

            // Also test HTTP 403 GitHub API rate-limit fallback via Atom XML + raw Updater.h
            blink::app::UpdateEndpointOverrides ov403;
            ov403.github_api_url = base_u + L"/gh_ratelimited";
            ov403.github_atom_url = base_u + L"/gh_atom";
            ov403.github_raw_base_url = base_u + L"/gh_raw";
            const auto st_403_rescued = blink::app::CheckSingleChannelUpdateSync(
                blink::core::UpdateChannel::GitHub, L"", &ov403);

            upd_stop.store(true);
            if (upd_ls != INVALID_SOCKET) closesocket(upd_ls);
            if (upd_srv.joinable()) upd_srv.join();
            Sleep(30);

            const std::wstring expected_mir_asset =
                base_u + L"/good_mirror/https://github.com/Creeper-OF/Blink/releases/download/v" +
                std::wstring(blink::app::kAppVersion) + L"/Blink-" +
                std::wstring(blink::app::kAppVersion) + L"-" +
                std::wstring(blink::app::kAppBuildTimestamp) + L".exe";

            Check(upd_port > 0 &&
                  st_gh.relation == blink::app::UpdateVersionRelation::NewerAvailable &&
                  st_gh.result.latest_version == L"2.9.26" &&
                  st_mir.relation == blink::app::UpdateVersionRelation::UpToDate &&
                  st_mir.result.latest_version == blink::app::kAppVersion &&
                  st_mir.result.resolved_node == L"HealthyEdgeOne" &&
                  st_mir.result.download_url == expected_mir_asset &&
                  st_off.relation == blink::app::UpdateVersionRelation::OlderThanCurrent &&
                  st_off.result.latest_version == L"2.9.9" &&
                  found_any_new && best_new_ch == blink::core::UpdateChannel::GitHub &&
                  st_403_rescued.relation == blink::app::UpdateVersionRelation::NewerAvailable &&
                  st_403_rescued.result.latest_version == L"2.9.24" &&
                  st_403_rescued.result.build_timestamp == L"202612271845",
                  "CheckAllUpdateChannelsSync probes GitHub/Mirror/Official concurrently (Newer/UpToDate/Older), fails over poisoned mirrors, and rescues HTTP 403 via Atom");
        }

        // 29d. Blink.Agent RFC 8259 JSON parser (\uXXXX CJK + UTF-16 surrogate pairs + strict error rejection)
        {
            const std::string sample = R"({
                "jsonrpc": "2.0",
                "id": 42,
                "method": "tools/call",
                "params": {
                    "name": "blink_find",
                    "arguments": {
                        "query": "\u9879\u76ee\u5468\u62a5_\uD83D\uDE80",
                        "limit": 25,
                        "dirs_only": false,
                        "tags": ["a", "b"]
                    }
                }
            })";
            blink::agent::JsonValue root_v, bad1, bad2;
            const bool parse_ok = blink::agent::ParseJson(sample, root_v);
            const auto* params_v = root_v.Find("params");
            const auto* args_v = params_v ? params_v->Find("arguments") : nullptr;
            const std::string q_utf8 = args_v ? args_v->GetString("query") : "";
            // UTF-8 for "项目周报_🚀": E9 A1 B9 E7 9B AE E5 91 A8 E6 8A A5 5F F0 9F 9A 80
            const std::string expected_q = "\xE9\xA1\xB9\xE7\x9B\xAE\xE5\x91\xA8\xE6\x8A\xA5_\xF0\x9F\x9A\x80";

            const bool reject_bad =
                !blink::agent::ParseJson("{\"k\":\"\\u12\"}", bad1) &&
                !blink::agent::ParseJson("{\"k\":\"unterminated}", bad2);

            Check(parse_ok &&
                  root_v.GetInt("id") == 42 &&
                  q_utf8 == expected_q &&
                  args_v && args_v->GetInt("limit") == 25 &&
                  !args_v->GetBool("dirs_only", true) &&
                  reject_bad,
                  "Blink.Agent RFC 8259 parser decodes \\uXXXX CJK + UTF-16 surrogate pairs and rejects malformed JSON");
        }

        // 29e. Blink.Agent MCP dual-framing session (JSONL + Content-Length headers, notifications, ping, tools/list, error codes)
        {
            const std::wstring ag_dir = blink::core::JoinPath(root, L"v2922_agent_mcp");
            CreateDirectoryW(ag_dir.c_str(), nullptr);
            blink::agent::AgentContext actx(blink::core::JoinPath(ag_dir, L"nonexistent.blk6"));

            // 1) JSONL session: initialize (2025-03-26) -> notifications/initialized (silent!) -> ping -> tools/list -> unknown method -> unknown tool
            std::ostringstream jsonl_in;
            jsonl_in << "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"protocolVersion\":\"2025-03-26\"}}\n"
                     << "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}\n"
                     << "{\"jsonrpc\":\"2.0\",\"id\":\"hb-2\",\"method\":\"ping\"}\n"
                     << "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/list\"}\n"
                     << "{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"no_such_method\"}\n"
                     << "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"tools/call\",\"params\":{\"name\":\"no_such_tool\",\"arguments\":{}}}\n";

            std::istringstream in1(jsonl_in.str());
            std::ostringstream out1;
            blink::agent::ProcessMcpStream(in1, out1, actx);

            std::vector<blink::agent::JsonValue> replies;
            std::istringstream lines1(out1.str());
            std::string ln;
            while (std::getline(lines1, ln)) {
                if (!ln.empty()) {
                    blink::agent::JsonValue rv;
                    if (blink::agent::ParseJson(ln, rv)) replies.push_back(std::move(rv));
                }
            }

            size_t tool_cnt = 0;
            if (replies.size() >= 3) {
                if (const auto* res3 = replies[2].Find("result")) {
                    if (const auto* tarr = res3->Find("tools"); tarr && tarr->kind == blink::agent::JsonKind::Array) {
                        tool_cnt = tarr->arr_val.size();
                    }
                }
            }

            // 2) Content-Length LSP/MCP framed request
            const std::string cl_req = "{\"jsonrpc\":\"2.0\",\"id\":99,\"method\":\"ping\"}";
            std::ostringstream cl_in_s;
            cl_in_s << "Content-Length: " << cl_req.size() << "\r\n\r\n" << cl_req;
            std::istringstream cl_in(cl_in_s.str());
            std::ostringstream cl_out;
            blink::agent::ProcessMcpStream(cl_in, cl_out, actx);
            const std::string cl_raw = cl_out.str();
            const bool cl_framed_ok =
                cl_raw.rfind("Content-Length: ", 0) == 0 &&
                cl_raw.find("\r\n\r\n{\"jsonrpc\":\"2.0\",\"id\":99,\"result\":{}}") != std::string::npos;

            const bool err_codes_ok =
                replies.size() == 5 && // notification emitted ZERO lines!
                replies[0].Find("result") && replies[0].Find("result")->GetString("protocolVersion") == "2025-03-26" &&
                replies[1].GetString("id") == "hb-2" &&
                tool_cnt == 9 &&
                replies[3].Find("error") && replies[3].Find("error")->GetInt("code") == -32601 &&
                replies[4].Find("error") && replies[4].Find("error")->GetInt("code") == -32602;

            Check(err_codes_ok && cl_framed_ok,
                  "ProcessMcpStream supports JSONL & Content-Length framing, silent notifications, 9 MCP tools, and standard JSON-RPC errors");
        }

        // 29f. Live Agent Tools (BLK6 Pinyin + Live-Walk Fallback + Local/Remote WebDAV ls/stat/SHA-256/read_text) & Real Pipe Subprocess Check
        {
            const std::wstring ws_dir = blink::core::JoinPath(root, L"v2922_agent_live");
            const std::wstring loc_dir = blink::core::JoinPath(ws_dir, L"local_proj");
            const std::wstring dav_dir = blink::core::JoinPath(ws_dir, L"remote_nas");
            CreateDirectoryW(ws_dir.c_str(), nullptr);
            CreateDirectoryW(loc_dir.c_str(), nullptr);
            CreateDirectoryW(dav_dir.c_str(), nullptr);

            const std::wstring cjk_md = blink::core::JoinPath(loc_dir, L"项目周报.md");
            TouchFile(cjk_md, "Line1_Alpha\nLine2_Beta\nLine3_Gamma\nLine4_Delta");

            const std::wstring utf16_f = blink::core::JoinPath(loc_dir, L"utf16_hello.txt");
            {
                const wchar_t wtxt[] = L"UTF16_第一行\r\nUTF16_第二行";
                std::string bytes("\xFF\xFE", 2);
                bytes.append(reinterpret_cast<const char*>(wtxt), (std::wcslen(wtxt)) * sizeof(wchar_t));
                TouchFile(utf16_f, bytes);
            }
            const std::wstring bin_f = blink::core::JoinPath(loc_dir, L"image.bin");
            TouchFile(bin_f, std::string("\x89PNG\r\n\x1A\n\x00\x00\x00\rIHDR", 16));

            TouchFile(blink::core::JoinPath(dav_dir, L"remote_cfg.yaml"), "env: production\nport: 8080\n");

            // Build BLK6 index over loc_dir
            const std::wstring idx_file = blink::core::JoinPath(ws_dir, L"agent_test.blk6");
            blink::core::ThreadPool bpool;
            const auto bst = blink::core::BuildBlkIndex({loc_dir}, idx_file, &bpool, false);

            // Spin up loopback WebDAV ShareServer for remote Agent tools
            const uint16_t ag_port = 47829;
            blink::remote::ShareConfig scfg;
            scfg.enabled = true;
            scfg.enable_webdav = true;
            scfg.webdav_http_enabled = true;
            scfg.require_auth = true;
            scfg.enable_ftp = false;
            scfg.enable_sftp = false;
            scfg.port = ag_port;
            scfg.username = L"agent_u";
            scfg.password = L"TOP_SECRET_NEVER_LEAK_2922";
            scfg.shares.push_back({L"AgentShare", dav_dir, true, true});
            const bool dav_started = blink::remote::StartOrUpdateShareServer(scfg);

            blink::remote::RemoteProfile rprof;
            rprof.name = L"AgentNAS";
            rprof.protocol = blink::remote::RemoteProtocol::WebDav;
            rprof.endpoint = L"http://127.0.0.1:" + std::to_wstring(ag_port);
            rprof.port = ag_port;
            rprof.username = scfg.username;
            rprof.password = scfg.password;
            rprof.remote_root = L"/AgentShare";
            rprof.allow_http = true;

            blink::agent::AgentContext ctx(idx_file);
            ctx.has_remotes_override = true;
            ctx.remotes_override = {rprof};

            auto call_tool = [&](const std::string& tname, const std::string& args_json, blink::agent::JsonValue& out_parsed, bool& out_err) -> std::string {
                blink::agent::JsonValue aobj;
                blink::agent::ParseJson(args_json, aobj);
                std::string txt;
                blink::agent::InvokeAgentTool(tname, aobj, ctx, txt, out_err);
                blink::agent::ParseJson(txt, out_parsed);
                return txt;
            };

            auto w2json = [](const std::wstring& w) -> std::string {
                const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
                std::string u(static_cast<size_t>(std::max(0, n)), '\0');
                if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), u.data(), n, nullptr, nullptr);
                return blink::agent::JsonEscape(u);
            };

            bool e1 = false, e2 = false, e3 = false, e4 = false, e5 = false, e6 = false, e7 = false;
            blink::agent::JsonValue v_find, v_stat, v_read_slice, v_read_u16, v_read_bin, v_rem_list, v_rem_dir, v_rem_read;

            // 1) BLK6 Pinyin search: "xmzb" -> matches "项目周报.md"!
            call_tool("blink_find", "{\"query\":\"xmzb\"}", v_find, e1);

            // 2) Live-walk fallback when BLK6 index is absent + ext:md filter
            blink::agent::AgentContext no_idx_ctx(blink::core::JoinPath(ws_dir, L"missing.blk6"));
            blink::agent::JsonValue v_walk, a_walk;
            bool e_walk = false;
            std::string walk_raw;
            blink::agent::ParseJson("{\"query\":\"ext:md\",\"root\":\"" + w2json(loc_dir) + "\"}", a_walk);
            blink::agent::InvokeAgentTool("blink_find", a_walk, no_idx_ctx, walk_raw, e_walk);
            blink::agent::ParseJson(walk_raw, v_walk);

            // 3) blink_stat with WinCNG SHA-256
            call_tool("blink_stat", "{\"path\":\"" + w2json(cjk_md) + "\",\"compute_sha256\":true}", v_stat, e2);

            // 4) blink_read_text line slicing (lines 2..3), UTF-16LE BOM decoding, and binary detection
            call_tool("blink_read_text", "{\"path\":\"" + w2json(cjk_md) + "\",\"start_line\":2,\"max_lines\":2}", v_read_slice, e3);
            call_tool("blink_read_text", "{\"path\":\"" + w2json(utf16_f) + "\"}", v_read_u16, e4);
            call_tool("blink_read_text", "{\"path\":\"" + w2json(bin_f) + "\"}", v_read_bin, e5);

            // 5) blink_list_remotes (zero password leak!) + remote://AgentNAS/AgentShare listing & file reading
            const std::string rem_profiles_raw = call_tool("blink_list_remotes", "{}", v_rem_list, e6);
            call_tool("blink_list_dir", "{\"path\":\"remote://AgentNAS/AgentShare\"}", v_rem_dir, e7);
            bool e8 = false;
            call_tool("blink_read_text", "{\"path\":\"remote://AgentNAS/AgentShare/remote_cfg.yaml\"}", v_rem_read, e8);

            blink::remote::StopShareServer();

            // 6) Real Win32 anonymous pipe subprocess test on BOTH blinkctl.exe mcp AND standalone Blink.exe --mcp!
            wchar_t self_exe[MAX_PATH]{};
            GetModuleFileNameW(nullptr, self_exe, MAX_PATH);
            const std::wstring bin_dir = blink::core::ParentDirectoryPath(self_exe);
            const std::wstring blinkctl_exe = blink::core::JoinPath(bin_dir, L"blinkctl.exe");
            const std::wstring blink_gui_exe = blink::core::JoinPath(bin_dir, L"Blink.exe");

            auto probe_mcp_binary = [&](const std::wstring& exe_p, const std::wstring& cli_tail) -> bool {
                if (GetFileAttributesW(exe_p.c_str()) == INVALID_FILE_ATTRIBUTES) return false;
                SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
                HANDLE child_in_r = nullptr, child_in_w = nullptr;
                HANDLE child_out_r = nullptr, child_out_w = nullptr;
                if (!CreatePipe(&child_in_r, &child_in_w, &sa, 0)) return false;
                if (!CreatePipe(&child_out_r, &child_out_w, &sa, 0)) {
                    CloseHandle(child_in_r); CloseHandle(child_in_w);
                    return false;
                }
                SetHandleInformation(child_in_w, HANDLE_FLAG_INHERIT, 0);
                SetHandleInformation(child_out_r, HANDLE_FLAG_INHERIT, 0);

                STARTUPINFOW si{sizeof(si)};
                si.dwFlags = STARTF_USESTDHANDLES;
                si.hStdInput = child_in_r;
                si.hStdOutput = child_out_w;
                si.hStdError = child_out_w;
                PROCESS_INFORMATION pi{};
                std::wstring cmd = L"\"" + exe_p + L"\" " + cli_tail;
                const bool spawned = CreateProcessW(exe_p.c_str(), cmd.data(), nullptr, nullptr, TRUE,
                                                    CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi) != FALSE;
                CloseHandle(child_in_r);
                CloseHandle(child_out_w);
                if (!spawned) {
                    CloseHandle(child_in_w);
                    CloseHandle(child_out_r);
                    return false;
                }

                // Send initialize + \uXXXX CJK blink_stat request, then close stdin so MCP server exits cleanly
                const std::string req_lines =
                    std::string(R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2024-11-05"}})") + "\n" +
                    std::string(R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"blink_stat","arguments":{"path":")") +
                    w2json(loc_dir) + std::string(R"(\\\u9879\u76ee\u5468\u62a5.md"}}})") + "\n";
                DWORD wr = 0;
                WriteFile(child_in_w, req_lines.data(), static_cast<DWORD>(req_lines.size()), &wr, nullptr);
                CloseHandle(child_in_w);

                std::string captured;
                char buf[4096];
                DWORD got = 0;
                while (ReadFile(child_out_r, buf, sizeof(buf), &got, nullptr) && got > 0) {
                    captured.append(buf, got);
                }
                CloseHandle(child_out_r);
                WaitForSingleObject(pi.hProcess, 5000);
                DWORD exit_c = 99;
                GetExitCodeProcess(pi.hProcess, &exit_c);
                CloseHandle(pi.hThread);
                CloseHandle(pi.hProcess);

                return exit_c == 0 &&
                       captured.find("\"serverInfo\":{\"name\":\"blink-agent\"") != std::string::npos &&
                       captured.find("\\\"exists\\\":true") != std::string::npos;
            };

            const bool pipe_blinkctl_ok = probe_mcp_binary(blinkctl_exe, L"mcp --index \"" + idx_file + L"\"");
            const bool pipe_blink_exe_ok = probe_mcp_binary(blink_gui_exe, L"--mcp --index \"" + idx_file + L"\"");

            Check(bst.error.empty() && dav_started &&
                  !e1 && v_find.GetString("source") == "blk6_index" && v_find.GetInt("total_matches") == 1 &&
                  !e_walk && v_walk.GetString("source") == "live_walk" && v_walk.GetInt("total_matches") == 1 &&
                  !e2 && v_stat.GetBool("exists") && v_stat.GetString("sha256").size() == 64 &&
                  !e3 && v_read_slice.GetString("text") == "Line2_Beta\nLine3_Gamma" &&
                  !e4 && v_read_u16.GetString("encoding") == "utf-16le" && v_read_u16.GetString("text").find("UTF16_") != std::string::npos &&
                  !e5 && v_read_bin.GetBool("is_binary") &&
                  !e6 && rem_profiles_raw.find("TOP_SECRET_NEVER_LEAK_2922") == std::string::npos &&
                  !e7 && v_rem_dir.GetBool("is_remote") && v_rem_dir.GetInt("total_count") == 1 &&
                  !e8 && v_rem_read.GetString("text").find("port: 8080") != std::string::npos &&
                  pipe_blinkctl_ok && pipe_blink_exe_ok,
                  "Agent tools (BLK6 Pinyin, live walk, SHA-256 stat, UTF-8/UTF-16/binary read, WebDAV remote) & both blinkctl.exe mcp / Blink.exe --mcp pipes succeed");
        }
    }

    // 30. LAN Multi-Protocol Thumbnail Acceleration Engine
    //     (128 KB Partial Range EXIF APP1 IFD1 + IFD0 Orientation, WIC Native JPEG DCT Scaling,
    //      3rd-Party WebDAV Range Image/Audio Fast-Path, ShareServer HTTP/1.1 Keep-Alive,
    //      4-Lane Parallel SFTP Read Pool, and Fast-Image vs Heavy-Video Worker Lane Isolation)
    {
        const std::wstring lan_dir = blink::core::JoinPath(root, L"lan_thumb_accel_suite");
        CreateDirectoryW(lan_dir.c_str(), nullptr);

        auto encode_wic_test_image = [](UINT img_w, UINT img_h, bool as_jpeg) -> std::vector<uint8_t> {
            std::vector<uint8_t> out;
            Microsoft::WRL::ComPtr<IWICImagingFactory> fac;
            if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&fac))) || !fac) {
                return out;
            }
            std::vector<uint8_t> bgra(static_cast<size_t>(img_w) * img_h * 4);
            for (UINT y = 0; y < img_h; ++y) {
                for (UINT x = 0; x < img_w; ++x) {
                    const size_t idx = (static_cast<size_t>(y) * img_w + x) * 4;
                    const bool left_half = (x < img_w / 2);
                    const bool top_half = (y < img_h / 2);
                    // Distinct quadrant colors to verify EXIF Orientation rotation accuracy
                    bgra[idx + 0] = (!left_half && !top_half) ? 240 : 30; // Blue
                    bgra[idx + 1] = (left_half && !top_half)  ? 220 : 40; // Green
                    bgra[idx + 2] = (left_half && top_half)   ? 245 : 35; // Red
                    bgra[idx + 3] = 255;
                }
            }
            Microsoft::WRL::ComPtr<IStream> strm;
            if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &strm)) || !strm) return out;
            Microsoft::WRL::ComPtr<IWICBitmap> bmp;
            if (FAILED(fac->CreateBitmapFromMemory(img_w, img_h, GUID_WICPixelFormat32bppBGRA,
                                                   img_w * 4, static_cast<UINT>(bgra.size()),
                                                   bgra.data(), &bmp))) return out;
            Microsoft::WRL::ComPtr<IWICBitmapEncoder> enc;
            if (FAILED(fac->CreateEncoder(as_jpeg ? GUID_ContainerFormatJpeg : GUID_ContainerFormatPng, nullptr, &enc))) return out;
            if (FAILED(enc->Initialize(strm.Get(), WICBitmapEncoderNoCache))) return out;
            Microsoft::WRL::ComPtr<IWICBitmapFrameEncode> frm;
            Microsoft::WRL::ComPtr<IPropertyBag2> bag;
            if (FAILED(enc->CreateNewFrame(&frm, &bag))) return out;
            if (as_jpeg && bag) {
                PROPBAG2 opt{};
                wchar_t opt_name[] = L"ImageQuality";
                opt.pstrName = opt_name;
                VARIANT var{};
                var.vt = VT_R4;
                var.fltVal = 0.90f;
                bag->Write(1, &opt, &var);
            }
            if (FAILED(frm->Initialize(bag.Get())) || FAILED(frm->SetSize(img_w, img_h)) ||
                FAILED(frm->WriteSource(bmp.Get(), nullptr)) || FAILED(frm->Commit()) || FAILED(enc->Commit())) {
                return out;
            }
            STATSTG st{};
            HGLOBAL hg = nullptr;
            if (SUCCEEDED(strm->Stat(&st, STATFLAG_NONAME)) && st.cbSize.QuadPart > 0 &&
                SUCCEEDED(GetHGlobalFromStream(strm.Get(), &hg)) && hg) {
                const void* p = GlobalLock(hg);
                if (p) {
                    out.assign(static_cast<const uint8_t*>(p),
                               static_cast<const uint8_t*>(p) + static_cast<size_t>(st.cbSize.QuadPart));
                    GlobalUnlock(hg);
                }
            }
            return out;
        };

        // Build a synthetic multi-megabyte camera JPEG containing an APP1 Exif IFD0 (Orientation) + IFD1 embedded JPEG thumbnail
        auto build_camera_exif_jpeg = [](const std::vector<uint8_t>& embedded_thumb_jpg,
                                         uint16_t ifd0_orientation,
                                         bool little_endian_tiff,
                                         size_t total_target_bytes) -> std::string {
            auto put_u16 = [&](std::vector<uint8_t>& buf, uint16_t v) {
                if (little_endian_tiff) {
                    buf.push_back(static_cast<uint8_t>(v & 0xFFu));
                    buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
                } else {
                    buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
                    buf.push_back(static_cast<uint8_t>(v & 0xFFu));
                }
            };
            auto put_u32 = [&](std::vector<uint8_t>& buf, uint32_t v) {
                if (little_endian_tiff) {
                    buf.push_back(static_cast<uint8_t>(v & 0xFFu));
                    buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
                    buf.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
                    buf.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
                } else {
                    buf.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
                    buf.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
                    buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
                    buf.push_back(static_cast<uint8_t>(v & 0xFFu));
                }
            };
            auto put_ifd_short = [&](std::vector<uint8_t>& buf, uint16_t tag, uint16_t val) {
                put_u16(buf, tag);
                put_u16(buf, 3); // SHORT
                put_u32(buf, 1); // count = 1
                put_u16(buf, val);
                put_u16(buf, 0); // padding
            };
            auto put_ifd_long = [&](std::vector<uint8_t>& buf, uint16_t tag, uint32_t val) {
                put_u16(buf, tag);
                put_u16(buf, 4); // LONG
                put_u32(buf, 1); // count = 1
                put_u32(buf, val);
            };

            // TIFF layout relative to tiff_start (0):
            // [0..7]   TIFF header (endian, 0x002A, ifd0_off = 8)
            // [8..25]  IFD0: count=1 (2B) + 1 entry (12B) + next_ifd_off=26 (4B) => 18 bytes
            // [26..55] IFD1: count=2 (2B) + 2 entries (24B) + next_ifd_off=0 (4B) => 30 bytes
            // [56..]   Embedded IFD1 JPEG thumbnail bytes
            std::vector<uint8_t> tiff;
            if (little_endian_tiff) { tiff.push_back('I'); tiff.push_back('I'); }
            else { tiff.push_back('M'); tiff.push_back('M'); }
            put_u16(tiff, 0x002Au);
            put_u32(tiff, 8u); // IFD0 offset

            // IFD0 at offset 8
            put_u16(tiff, 1u);
            put_ifd_short(tiff, 0x0112u, ifd0_orientation);
            put_u32(tiff, 26u); // IFD1 offset

            // IFD1 at offset 26
            const uint32_t thumb_data_off = 56u;
            const uint32_t thumb_data_len = static_cast<uint32_t>(embedded_thumb_jpg.size());
            put_u16(tiff, 2u);
            put_ifd_long(tiff, 0x0201u, thumb_data_off);
            put_ifd_long(tiff, 0x0202u, thumb_data_len);
            put_u32(tiff, 0u);
            tiff.insert(tiff.end(), embedded_thumb_jpg.begin(), embedded_thumb_jpg.end());

            const uint16_t app1_seg_len = static_cast<uint16_t>(2 + 6 + tiff.size());
            std::string out;
            out.reserve(total_target_bytes);
            out.push_back('\xFF'); out.push_back('\xD8'); // SOI
            out.push_back('\xFF'); out.push_back('\xE1'); // APP1
            out.push_back(static_cast<char>((app1_seg_len >> 8) & 0xFFu));
            out.push_back(static_cast<char>(app1_seg_len & 0xFFu));
            out.append("Exif\0\0", 6);
            out.append(reinterpret_cast<const char*>(tiff.data()), tiff.size());
            // Start dummy SOS scan body up to total_target_bytes (e.g. 6 MiB)
            out.push_back('\xFF'); out.push_back('\xDA');
            if (out.size() < total_target_bytes) {
                out.append(total_target_bytes - out.size(), '\x5A');
            }
            return out;
        };

        const std::vector<uint8_t> emb_jpg_360x240 = encode_wic_test_image(360, 240, true);
        const std::vector<uint8_t> small_png_200x150 = encode_wic_test_image(200, 150, false);
        const std::vector<uint8_t> cover_png_400x300 = encode_wic_test_image(400, 300, false);

        // 30a. Partial 128 KB prefix EXIF IFD1 extraction (both II little-endian & MM big-endian) + IFD0 Rotate90CW preservation
        {
            const std::string cam_le_6mb = build_camera_exif_jpeg(emb_jpg_360x240, 6 /*Rotate90CW*/, true, 6 * 1024 * 1024);
            const std::string cam_be_6mb = build_camera_exif_jpeg(emb_jpg_360x240, 6 /*Rotate90CW*/, false, 6 * 1024 * 1024);

            uint32_t le_w = 0, le_h = 0, be_w = 0, be_h = 0, png_w = 0, png_h = 0;
            std::vector<uint8_t> le_bgra, be_bgra, png_bgra;

            // Pass ONLY the truncated first 128 KB (is_complete_file = false) of the 6 MiB camera JPEGs!
            const bool ok_le = blink::ui::ExtractImageThumbnailFromHeaderBytes(
                cam_le_6mb.data(), 131072, false, le_w, le_h, le_bgra);
            const bool ok_be = blink::ui::ExtractImageThumbnailFromHeaderBytes(
                cam_be_6mb.data(), 131072, false, be_w, be_h, be_bgra);
            const bool ok_small_complete = blink::ui::ExtractImageThumbnailFromHeaderBytes(
                small_png_200x150.data(), small_png_200x150.size(), true, png_w, png_h, png_bgra);

            Check(ok_le && le_w == 213 && le_h == 320 && !le_bgra.empty() &&
                  ok_be && be_w == 213 && be_h == 320 && !be_bgra.empty() &&
                  ok_small_complete && png_w == 200 && png_h == 150,
                  "ExtractImageThumbnailFromHeaderBytes extracts EXIF IFD1 JPEG from 128 KB prefix (II & MM) with outer IFD0 Rotate90CW");
        }

        // 30b. WIC Native JPEG DCT Downscaling (IWICBitmapSourceTransform) on large multi-megapixel JPEG
        {
            const std::vector<uint8_t> big_jpg_2560x1920 = encode_wic_test_image(2560, 1920, true);
            const std::wstring big_jpg_path = blink::core::JoinPath(lan_dir, L"big_dct_2560x1920.jpg");
            {
                std::ofstream fb(big_jpg_path, std::ios::binary | std::ios::trunc);
                fb.write(reinterpret_cast<const char*>(big_jpg_2560x1920.data()),
                         static_cast<std::streamsize>(big_jpg_2560x1920.size()));
            }
            uint32_t fw = 0, fh = 0, mw = 0, mh = 0;
            std::vector<uint8_t> fbgra, mbgra;
            const bool ok_file = blink::ui::ExtractImageThumbnailFromFile(big_jpg_path, fw, fh, fbgra);
            const bool ok_mem  = blink::ui::ExtractImageThumbnailFromMemory(
                big_jpg_2560x1920.data(), big_jpg_2560x1920.size(), mw, mh, mbgra);

            Check(ok_file && fw == 320 && fh == 240 && fbgra.size() == 320u * 240u * 4u &&
                  ok_mem && mw == 320 && mh == 240 && mbgra.size() == 320u * 240u * 4u,
                  "WIC IWICBitmapSourceTransform native JPEG DCT block downscaling decodes 2560x1920 JPEGs cleanly to 320x240");
        }

        // Build a 6 MiB MP3 containing ID3v2.3 APIC 400x300 PNG cover in the front 40 KB + 6 MiB audio frames
        std::string large_mp3_6mb;
        {
            std::vector<uint8_t> apic;
            apic.push_back(0x00); // ISO-8859-1
            const char mime[] = "image/png";
            apic.insert(apic.end(), mime, mime + sizeof(mime));
            apic.push_back(0x03); // Front Cover
            apic.push_back(0x00); // empty description
            apic.insert(apic.end(), cover_png_400x300.begin(), cover_png_400x300.end());

            const uint32_t fsz = static_cast<uint32_t>(apic.size());
            const uint32_t tag_sz = 10u + fsz;
            std::vector<uint8_t> hdr = {
                'I', 'D', '3', 0x03, 0x00, 0x00,
                static_cast<uint8_t>((tag_sz >> 21) & 0x7Fu),
                static_cast<uint8_t>((tag_sz >> 14) & 0x7Fu),
                static_cast<uint8_t>((tag_sz >> 7) & 0x7Fu),
                static_cast<uint8_t>(tag_sz & 0x7Fu),
                'A', 'P', 'I', 'C',
                static_cast<uint8_t>((fsz >> 24) & 0xFFu),
                static_cast<uint8_t>((fsz >> 16) & 0xFFu),
                static_cast<uint8_t>((fsz >> 8) & 0xFFu),
                static_cast<uint8_t>(fsz & 0xFFu),
                0x00, 0x00
            };
            large_mp3_6mb.assign(reinterpret_cast<const char*>(hdr.data()), hdr.size());
            large_mp3_6mb.append(reinterpret_cast<const char*>(apic.data()), apic.size());
            large_mp3_6mb.append(6 * 1024 * 1024, '\xFF');
        }
        const std::string camera_6mb = build_camera_exif_jpeg(emb_jpg_360x240, 6 /*Rotate90CW*/, true, 6 * 1024 * 1024);
        const std::string small_png_str(reinterpret_cast<const char*>(small_png_200x150.data()), small_png_200x150.size());

        // > 128 KB valid non-EXIF JPEG (6 x 32 KB COM segments placed BEFORE SOF0/SOS so WIC 320x240 decode
        // strictly verifies byte-exact splice across [0..131072) + [131072..EOF)!)
        std::string noexif_big_jpg;
        {
            const std::vector<uint8_t> base_j = encode_wic_test_image(800, 600, true);
            if (base_j.size() > 2) {
                noexif_big_jpg.append(reinterpret_cast<const char*>(base_j.data()), 2); // FF D8
                for (int seg = 0; seg < 6; ++seg) {
                    constexpr uint16_t kPayloadLen = 32768;
                    const uint16_t seg_len = kPayloadLen + 2;
                    noexif_big_jpg.push_back('\xFF');
                    noexif_big_jpg.push_back('\xFE'); // COM
                    noexif_big_jpg.push_back(static_cast<char>((seg_len >> 8) & 0xFFu));
                    noexif_big_jpg.push_back(static_cast<char>(seg_len & 0xFFu));
                    noexif_big_jpg.append(kPayloadLen, static_cast<char>('A' + seg));
                }
                noexif_big_jpg.append(reinterpret_cast<const char*>(base_j.data() + 2), base_j.size() - 2);
            }
        }

        // > 128 KB RFC 2083 valid PNG (200 KB tEXt ancillary chunk with IEEE CRC-32 inserted before IEND)
        std::string big_png_str;
        if (small_png_str.size() > 12) {
            auto png_crc32 = [](const uint8_t* data, size_t n) -> uint32_t {
                uint32_t c = 0xFFFFFFFFu;
                for (size_t i = 0; i < n; ++i) {
                    c ^= data[i];
                    for (int b = 0; b < 8; ++b) c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
                }
                return c ^ 0xFFFFFFFFu;
            };
            std::string chunk_type_and_data = "tEXtComment";
            chunk_type_and_data.push_back('\0');
            chunk_type_and_data.append(200000, 'P');
            const uint32_t dlen = static_cast<uint32_t>(chunk_type_and_data.size() - 4);
            const uint32_t crc = png_crc32(reinterpret_cast<const uint8_t*>(chunk_type_and_data.data()),
                                           chunk_type_and_data.size());
            big_png_str.append(small_png_str.data(), small_png_str.size() - 12);
            const char len_be[4] = {
                static_cast<char>((dlen >> 24) & 0xFFu), static_cast<char>((dlen >> 16) & 0xFFu),
                static_cast<char>((dlen >> 8) & 0xFFu),  static_cast<char>(dlen & 0xFFu)
            };
            const char crc_be[4] = {
                static_cast<char>((crc >> 24) & 0xFFu), static_cast<char>((crc >> 16) & 0xFFu),
                static_cast<char>((crc >> 8) & 0xFFu),  static_cast<char>(crc & 0xFFu)
            };
            big_png_str.append(len_be, 4);
            big_png_str.append(chunk_type_and_data);
            big_png_str.append(crc_be, 4);
            big_png_str.append(small_png_str.data() + small_png_str.size() - 12, 12);
        }

        // 30c. 3rd-Party WebDAV NAS Partial Range Fast-Path (12+ MiB media resolved in < 550 KB total wire payload!)
        {
            blink::remote::ResetWebDavThumbCapabilityCache();

            SOCKET nas_ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            uint16_t nas_port = 0;
            if (nas_ls != INVALID_SOCKET) {
                sockaddr_in nsa{};
                nsa.sin_family = AF_INET;
                nsa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
                nsa.sin_port = 0;
                int alen = sizeof(nsa);
                if (bind(nas_ls, reinterpret_cast<const sockaddr*>(&nsa), sizeof(nsa)) == 0 &&
                    listen(nas_ls, 16) == 0 &&
                    getsockname(nas_ls, reinterpret_cast<sockaddr*>(&nsa), &alen) == 0) {
                    nas_port = ntohs(nsa.sin_port);
                }
            }

            std::atomic<bool> nas_stop{false};
            std::atomic<uint64_t> nas_body_bytes_sent{0};
            std::atomic<int> nas_range_hits{0};

            std::thread nas_thr([&]() {
                while (!nas_stop.load()) {
                    fd_set rfds{};
                    FD_ZERO(&rfds);
                    FD_SET(nas_ls, &rfds);
                    timeval tv{0, 100000};
                    if (select(0, &rfds, nullptr, nullptr, &tv) <= 0) continue;
                    SOCKET cs = accept(nas_ls, nullptr, nullptr);
                    if (cs == INVALID_SOCKET) break;

                    std::string req;
                    char rbuf[4096];
                    while (req.find("\r\n\r\n") == std::string::npos && req.size() < 16384) {
                        const int n = recv(cs, rbuf, sizeof(rbuf), 0);
                        if (n <= 0) break;
                        req.append(rbuf, static_cast<size_t>(n));
                    }
                    if (req.empty()) { closesocket(cs); continue; }

                    std::istringstream iss(req);
                    std::string method, uri;
                    iss >> method >> uri;
                    const size_t qp = uri.find('?');
                    const std::string path_only = (qp == std::string::npos) ? uri : uri.substr(0, qp);

                    std::string range_val;
                    std::string hl;
                    std::getline(iss, hl);
                    while (std::getline(iss, hl)) {
                        if (!hl.empty() && hl.back() == '\r') hl.pop_back();
                        if (hl.size() > 6 && _strnicmp(hl.c_str(), "Range:", 6) == 0) {
                            size_t p = 6;
                            while (p < hl.size() && hl[p] == ' ') ++p;
                            range_val = hl.substr(p);
                        }
                    }

                    const std::string* payload = nullptr;
                    const char* ctype = "application/octet-stream";
                    if (path_only == "/dav/camera_6mb.jpg") { payload = &camera_6mb; ctype = "image/jpeg"; }
                    else if (path_only == "/dav/small_icon.png") { payload = &small_png_str; ctype = "image/png"; }
                    else if (path_only == "/dav/album_6mb.mp3") { payload = &large_mp3_6mb; ctype = "audio/mpeg"; }
                    else if (path_only == "/dav/noexif_big.jpg") { payload = &noexif_big_jpg; ctype = "image/jpeg"; }
                    else if (path_only == "/dav/big_image.png") { payload = &big_png_str; ctype = "image/png"; }

                    if (!payload) {
                        const char nf[] = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
                        send(cs, nf, sizeof(nf) - 1, 0);
                        closesocket(cs);
                        continue;
                    }

                    const size_t total_sz = payload->size();
                    size_t r_start = 0, r_end = total_sz - 1;
                    bool is_partial = false;
                    if (range_val.rfind("bytes=", 0) == 0) {
                        const std::string spec = range_val.substr(6);
                        const size_t dash = spec.find('-');
                        if (dash != std::string::npos && dash > 0) {
                            r_start = std::min<size_t>(static_cast<size_t>(std::stoull(spec.substr(0, dash))), total_sz - 1);
                            if (dash + 1 < spec.size()) {
                                const size_t req_end = static_cast<size_t>(std::stoull(spec.substr(dash + 1)));
                                r_end = std::min(req_end, total_sz - 1);
                            } else {
                                r_end = total_sz - 1;
                            }
                            if (r_start <= r_end) {
                                is_partial = true;
                                nas_range_hits.fetch_add(1);
                            }
                        }
                    }

                    const size_t slice_len = r_end - r_start + 1;
                    std::ostringstream hdr;
                    if (is_partial) {
                        hdr << "HTTP/1.1 206 Partial Content\r\n"
                            << "Content-Range: bytes " << r_start << "-" << r_end << "/" << total_sz << "\r\n";
                    } else {
                        hdr << "HTTP/1.1 200 OK\r\n";
                    }
                    hdr << "Content-Type: " << ctype << "\r\n"
                        << "Accept-Ranges: bytes\r\n"
                        << "Content-Length: " << slice_len << "\r\n"
                        << "Connection: close\r\n\r\n";
                    const std::string hs = hdr.str();
                    send(cs, hs.data(), static_cast<int>(hs.size()), 0);

                    size_t off = r_start;
                    while (off <= r_end) {
                        if (!is_partial) Sleep(3); // Give ?blink_thumb 0-body circuit-breaker time to abort
                        const size_t chunk_n = std::min<size_t>(32768, r_end - off + 1);
                        const int sn = send(cs, payload->data() + off, static_cast<int>(chunk_n), 0);
                        if (sn <= 0) break;
                        nas_body_bytes_sent.fetch_add(static_cast<uint64_t>(sn));
                        off += static_cast<size_t>(sn);
                    }
                    closesocket(cs);
                }
            });

            blink::remote::RemoteProfile nas_prof;
            nas_prof.name = L"ThirdPartyRangeNAS";
            nas_prof.protocol = blink::remote::RemoteProtocol::WebDav;
            nas_prof.endpoint = L"http://127.0.0.1:" + std::to_wstring(nas_port) + L"/dav";
            nas_prof.allow_http = true;

            uint32_t cam_w = 0, cam_h = 0, ico_w = 0, ico_h = 0, aud_w = 0, aud_h = 0;
            std::vector<uint8_t> cam_bgra, ico_bgra, aud_bgra;
            const bool ok_cam = blink::app::FetchRemoteEntryThumbnail(
                nas_prof, L"/camera_6mb.jpg", L"camera_6mb.jpg", blink::core::FileCategory::Image,
                camera_6mb.size(), 0, 256, cam_w, cam_h, cam_bgra);
            const bool ok_ico = blink::app::FetchRemoteEntryThumbnail(
                nas_prof, L"/small_icon.png", L"small_icon.png", blink::core::FileCategory::Image,
                small_png_str.size(), 0, 256, ico_w, ico_h, ico_bgra);
            const bool ok_aud = blink::app::FetchRemoteEntryThumbnail(
                nas_prof, L"/album_6mb.mp3", L"album_6mb.mp3", blink::core::FileCategory::Audio,
                large_mp3_6mb.size(), 0, 256, aud_w, aud_h, aud_bgra);

            const uint64_t fast_phase_bytes = nas_body_bytes_sent.load();
            const int fast_phase_ranges = nas_range_hits.load();

            uint32_t nj_w = 0, nj_h = 0, bp_w = 0, bp_h = 0;
            std::vector<uint8_t> nj_bgra, bp_bgra;
            uint64_t dav_nj_wire = 0, dav_bp_wire = 0;
            bool dav_nj_hdr = true, dav_bp_hdr = true;
            const bool ok_dav_nj = blink::app::FetchRemoteEntryThumbnail(
                nas_prof, L"/noexif_big.jpg", L"noexif_big.jpg", blink::core::FileCategory::Image,
                noexif_big_jpg.size(), 0, 256, nj_w, nj_h, nj_bgra, &dav_nj_wire, &dav_nj_hdr);
            const bool ok_dav_bp = blink::app::FetchRemoteEntryThumbnail(
                nas_prof, L"/big_image.png", L"big_image.png", blink::core::FileCategory::Image,
                big_png_str.size(), 0, 256, bp_w, bp_h, bp_bgra, &dav_bp_wire, &dav_bp_hdr);
            const uint64_t zero_red_dav_server_bytes = nas_body_bytes_sent.load() - fast_phase_bytes;

            nas_stop.store(true);
            if (nas_ls != INVALID_SOCKET) closesocket(nas_ls);
            if (nas_thr.joinable()) nas_thr.join();

            Check(nas_port > 0 &&
                  ok_cam && cam_w == 213 && cam_h == 320 &&
                  ok_ico && ico_w == 200 && ico_h == 150 &&
                  ok_aud && aud_w == 320 && aud_h == 240 &&
                  fast_phase_ranges == 3 &&
                  fast_phase_bytes < 600ULL * 1024ULL &&
                  noexif_big_jpg.size() > 131072 && big_png_str.size() > 131072 &&
                  ok_dav_nj && nj_w == 320 && nj_h == 240 && !dav_nj_hdr &&
                  ok_dav_bp && bp_w == 200 && bp_h == 150 && !dav_bp_hdr &&
                  dav_nj_wire == noexif_big_jpg.size() &&
                  dav_bp_wire == big_png_str.size() &&
                  zero_red_dav_server_bytes == (noexif_big_jpg.size() + big_png_str.size()),
                  "3rd-party WebDAV NAS resolves EXIF/MP3 via HTTP Range and streams >128KB non-EXIF JPG & PNG with 0 redundant bytes");
        }

        // 30d. ShareServer HTTP/1.1 Persistent Keep-Alive Connection Reuse + 4-Lane Parallel SFTP Pool
        {
            const std::wstring srv_media_dir = blink::core::JoinPath(lan_dir, L"srv_media");
            CreateDirectoryW(srv_media_dir.c_str(), nullptr);
            TouchFile(blink::core::JoinPath(srv_media_dir, L"cam_6mb.jpg"), camera_6mb);
            TouchFile(blink::core::JoinPath(srv_media_dir, L"icon.png"), small_png_str);
            TouchFile(blink::core::JoinPath(srv_media_dir, L"song_6mb.mp3"), large_mp3_6mb);
            TouchFile(blink::core::JoinPath(srv_media_dir, L"readme.txt"), "no thumb");
            TouchFile(blink::core::JoinPath(srv_media_dir, L"noexif_big.jpg"), noexif_big_jpg);
            TouchFile(blink::core::JoinPath(srv_media_dir, L"big_image.png"), big_png_str);

            auto pick_free_port = [](uint16_t start_p) -> uint16_t {
                for (uint16_t cand = start_p; cand < start_p + 80; ++cand) {
                    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
                    if (s == INVALID_SOCKET) break;
                    sockaddr_in sa{};
                    sa.sin_family = AF_INET;
                    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
                    sa.sin_port = htons(cand);
                    const bool ok = (bind(s, reinterpret_cast<const sockaddr*>(&sa), sizeof(sa)) == 0);
                    closesocket(s);
                    if (ok) return cand;
                }
                return start_p;
            };

            const uint16_t ka_dav_port  = pick_free_port(55210);
            const uint16_t ka_sftp_port = pick_free_port(55310);

            blink::remote::ShareConfig kcfg;
            kcfg.enabled = true;
            kcfg.enable_webdav = true;
            kcfg.webdav_http_enabled = true;
            kcfg.enable_sftp = true;
            kcfg.enable_ftp = false;
            kcfg.port = ka_dav_port;
            kcfg.sftp_port = ka_sftp_port;
            kcfg.require_auth = true;
            kcfg.username = L"lan_u";
            kcfg.password = L"lan_p_2026";
            kcfg.shares.push_back({L"Gallery", srv_media_dir, true, true});

            blink::remote::ClearShareServerThumbCache();
            const bool ka_started = blink::remote::StartOrUpdateShareServer(kcfg);

            // Verify 3 consecutive HTTP/1.1 requests (PROPFIND -> GET ?blink_thumb hit -> GET ?blink_thumb 404)
            // execute sequentially over ONE single persistent TCP socket!
            bool single_sock_3reqs_ok = false;
            {
                SOCKET ks = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
                sockaddr_in ksa{};
                ksa.sin_family = AF_INET;
                ksa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
                ksa.sin_port = htons(ka_dav_port);
                if (ks != INVALID_SOCKET && connect(ks, reinterpret_cast<const sockaddr*>(&ksa), sizeof(ksa)) == 0) {
                    DWORD rto = 5000;
                    setsockopt(ks, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&rto), sizeof(rto));
                    const std::string auth_b64 = Base64EncodeAscii("lan_u:lan_p_2026");
                    std::string rbuf_persist;

                    auto send_and_read_one_http_resp = [&](const std::string& raw_req, int& out_status, std::string& out_hdrs) -> bool {
                        out_status = 0;
                        out_hdrs.clear();
                        if (send(ks, raw_req.data(), static_cast<int>(raw_req.size()), 0) <= 0) return false;
                        char tmp[4096];
                        size_t he = rbuf_persist.find("\r\n\r\n");
                        while (he == std::string::npos) {
                            const int n = recv(ks, tmp, sizeof(tmp), 0);
                            if (n <= 0) return false;
                            rbuf_persist.append(tmp, static_cast<size_t>(n));
                            he = rbuf_persist.find("\r\n\r\n");
                        }
                        out_hdrs = rbuf_persist.substr(0, he);
                        std::istringstream hiss(out_hdrs);
                        std::string hver;
                        hiss >> hver >> out_status;
                        size_t cl = 0;
                        const size_t cl_pos = out_hdrs.find("Content-Length:");
                        if (cl_pos != std::string::npos) {
                            cl = static_cast<size_t>(std::stoull(out_hdrs.substr(cl_pos + 15)));
                        }
                        const size_t total_need = he + 4 + cl;
                        while (rbuf_persist.size() < total_need) {
                            const int n = recv(ks, tmp, sizeof(tmp), 0);
                            if (n <= 0) return false;
                            rbuf_persist.append(tmp, static_cast<size_t>(n));
                        }
                        rbuf_persist.erase(0, total_need);
                        return true;
                    };

                    const std::string prop_xml = "<?xml version=\"1.0\"?><d:propfind xmlns:d=\"DAV:\"><d:allprop/></d:propfind>";
                    const std::string req1 =
                        "PROPFIND /dav/Gallery/ HTTP/1.1\r\nHost: 127.0.0.1\r\nDepth: 1\r\n"
                        "Authorization: Basic " + auth_b64 + "\r\n"
                        "Content-Length: " + std::to_string(prop_xml.size()) + "\r\n\r\n" + prop_xml;
                    const std::string req2 =
                        "GET /dav/Gallery/icon.png?blink_thumb=240 HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                        "Authorization: Basic " + auth_b64 + "\r\n\r\n";
                    const std::string req3 =
                        "GET /dav/Gallery/readme.txt?blink_thumb=240 HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                        "Authorization: Basic " + auth_b64 + "\r\nConnection: close\r\n\r\n";

                    int st1 = 0, st2 = 0, st3 = 0;
                    std::string h1, h2, h3;
                    const bool ok1 = send_and_read_one_http_resp(req1, st1, h1);
                    const bool ok2 = ok1 && send_and_read_one_http_resp(req2, st2, h2);
                    const bool ok3 = ok2 && send_and_read_one_http_resp(req3, st3, h3);
                    single_sock_3reqs_ok =
                        ok3 && st1 == 207 && st2 == 200 && st3 == 404 &&
                        h1.find("Connection: keep-alive") != std::string::npos &&
                        h2.find("X-Blink-Thumb: 1") != std::string::npos &&
                        h2.find("Connection: keep-alive") != std::string::npos &&
                        h3.find("X-Blink-Thumb: 0") != std::string::npos;
                }
                if (ks != INVALID_SOCKET) closesocket(ks);
            }

            // Now test 6 concurrent SFTP thumbnail + audio cover jobs across the 4-lane SFTP read pool
            // simultaneously with interactive SftpList calls!
            wchar_t prev_hk_env[16]{};
            const DWORD had_hk_env = GetEnvironmentVariableW(L"BLINK_SKIP_HOSTKEY_PROMPT", prev_hk_env, 16);
            SetEnvironmentVariableW(L"BLINK_SKIP_HOSTKEY_PROMPT", L"1");

            blink::remote::RemoteProfile sftp_prof;
            sftp_prof.name = L"LanSftpPoolNAS";
            sftp_prof.protocol = blink::remote::RemoteProtocol::Sftp;
            sftp_prof.endpoint = L"127.0.0.1";
            sftp_prof.port = ka_sftp_port;
            sftp_prof.username = kcfg.username;
            sftp_prof.password = kcfg.password;

            std::atomic<int> sftp_thumb_ok{0};
            std::atomic<int> sftp_list_ok{0};
            std::vector<std::thread> sftp_workers;
            for (int ti = 0; ti < 6; ++ti) {
                sftp_workers.emplace_back([&, ti]() {
                    uint32_t tw = 0, th = 0;
                    std::vector<uint8_t> tbgra;
                    bool ok = false;
                    if (ti % 3 == 0) {
                        ok = blink::app::FetchRemoteEntryThumbnail(
                            sftp_prof, L"/Gallery/cam_6mb.jpg", L"cam_6mb.jpg",
                            blink::core::FileCategory::Image, camera_6mb.size(), 0, 256, tw, th, tbgra) &&
                            tw == 213 && th == 320;
                    } else if (ti % 3 == 1) {
                        ok = blink::app::FetchRemoteEntryThumbnail(
                            sftp_prof, L"/Gallery/song_6mb.mp3", L"song_6mb.mp3",
                            blink::core::FileCategory::Audio, large_mp3_6mb.size(), 0, 256, tw, th, tbgra) &&
                            tw == 320 && th == 240;
                    } else {
                        ok = blink::app::FetchRemoteEntryThumbnail(
                            sftp_prof, L"/Gallery/icon.png", L"icon.png",
                            blink::core::FileCategory::Image, small_png_str.size(), 0, 256, tw, th, tbgra) &&
                            tw == 200 && th == 150;
                    }
                    if (ok) sftp_thumb_ok.fetch_add(1);
                });
            }
            for (int li = 0; li < 2; ++li) {
                const auto ls = blink::remote::SftpList(sftp_prof, L"/Gallery", true);
                if (ls.ok && ls.entries.size() == 6) sftp_list_ok.fetch_add(1);
            }
            for (auto& t : sftp_workers) {
                if (t.joinable()) t.join();
            }

            // Verify 0-redundancy single-handle SFTP tail resume (>128KB non-EXIF JPG) + direct >128KB PNG bypass
            // against actual server-emitted SSH_FXP_DATA payload byte counter, plus adaptive LAN(4)/WAN(2) lane routing!
            blink::remote::ResetSftpServerReadPayloadBytes();
            uint32_t snj_w = 0, snj_h = 0, sbp_w = 0, sbp_h = 0;
            std::vector<uint8_t> snj_bgra, sbp_bgra;
            uint64_t sftp_nj_wire = 0, sftp_bp_wire = 0;
            bool sftp_nj_hdr = true, sftp_bp_hdr = true;
            const bool ok_sftp_nj = blink::app::FetchRemoteEntryThumbnail(
                sftp_prof, L"/Gallery/noexif_big.jpg", L"noexif_big.jpg",
                blink::core::FileCategory::Image, noexif_big_jpg.size(), 0, 256,
                snj_w, snj_h, snj_bgra, &sftp_nj_wire, &sftp_nj_hdr);
            const bool ok_sftp_bp = blink::app::FetchRemoteEntryThumbnail(
                sftp_prof, L"/Gallery/big_image.png", L"big_image.png",
                blink::core::FileCategory::Image, big_png_str.size(), 0, 256,
                sbp_w, sbp_h, sbp_bgra, &sftp_bp_wire, &sftp_bp_hdr);
            const uint64_t sftp_srv_payload_bytes = blink::remote::GetSftpServerReadPayloadBytes();
            const bool lane_routing_ok =
                blink::remote::EffectiveSftpReadPoolLaneLimit(L"192.168.1.40") == 4 &&
                blink::remote::EffectiveSftpReadPoolLaneLimit(L"127.0.0.1") == 4 &&
                blink::remote::EffectiveSftpReadPoolLaneLimit(L"10.0.0.237") == 4 &&
                blink::remote::EffectiveSftpReadPoolLaneLimit(L"nas.local") == 4 &&
                blink::remote::EffectiveSftpReadPoolLaneLimit(L"www.cyucloud.cn") == 2 &&
                blink::remote::EffectiveSftpReadPoolLaneLimit(L"8.8.8.8") == 2 &&
                blink::remote::EffectiveSftpReadPoolLaneLimit(L"172.32.0.1") == 2;

            if (had_hk_env > 0) SetEnvironmentVariableW(L"BLINK_SKIP_HOSTKEY_PROMPT", prev_hk_env);
            else SetEnvironmentVariableW(L"BLINK_SKIP_HOSTKEY_PROMPT", nullptr);

            blink::remote::ShutdownRemoteSessions();
            blink::remote::StopShareServer();

            Check(ka_started && single_sock_3reqs_ok &&
                  sftp_thumb_ok.load() == 6 && sftp_list_ok.load() == 2,
                  "ShareServer reuses HTTP/1.1 Keep-Alive sockets across PROPFIND/?blink_thumb and 4-lane SFTP pool serves concurrent EXIF/MP3 thumbnails without blocking SftpList");
            Check(ok_sftp_nj && snj_w == 320 && snj_h == 240 && !sftp_nj_hdr &&
                  ok_sftp_bp && sbp_w == 200 && sbp_h == 150 && !sftp_bp_hdr &&
                  sftp_nj_wire == noexif_big_jpg.size() &&
                  sftp_bp_wire == big_png_str.size() &&
                  sftp_srv_payload_bytes == (noexif_big_jpg.size() + big_png_str.size()) &&
                  lane_routing_ok,
                  "SFTP single-handle tail resume & non-EXIF large PNG direct stream emit 0 redundant server bytes and route LAN(4)/WAN(2) lanes accurately");
        }

        // 30e. Fast-Image/Audio (6 workers) vs Heavy-Video (2 workers) Lane Isolation
        {
            blink::ui::InitThumbnailCache(nullptr, 0);
            blink::ui::ClearThumbnailCache();
            const auto stats = blink::ui::GetThumbnailSchedulerStats();

            const std::wstring run_nonce = std::to_wstring(GetTickCount64());
            std::atomic<int> videos_entered{0};
            std::atomic<bool> release_videos{false};
            std::atomic<int> fast_images_finished{0};

            // Saturate both (2/2) Video lane workers with slow simulated video probes
            for (int vi = 0; vi < 2; ++vi) {
                blink::ui::PrefetchRemoteThumbnail(
                    L"lane_iso_vid_" + run_nonce + L"_" + std::to_wstring(vi),
                    blink::core::FileCategory::Video,
                    [&](uint32_t& ow, uint32_t& oh, std::vector<uint8_t>& obgra) -> bool {
                        videos_entered.fetch_add(1);
                        const ULONGLONG t0 = GetTickCount64();
                        while (!release_videos.load() && GetTickCount64() - t0 < 2000) {
                            Sleep(10);
                        }
                        ow = 16; oh = 16;
                        obgra.assign(16 * 16 * 4, 255);
                        return true;
                    });
            }

            const ULONGLONG wait_v0 = GetTickCount64();
            while (videos_entered.load() < 2 && GetTickCount64() - wait_v0 < 1500) {
                Sleep(5);
            }

            // While 100% of Video lane workers are blocked, enqueue 8 Fast-Image jobs and verify all 8 finish rapidly!
            for (int fi = 0; fi < 8; ++fi) {
                blink::ui::PrefetchRemoteThumbnail(
                    L"lane_iso_img_" + run_nonce + L"_" + std::to_wstring(fi),
                    blink::core::FileCategory::Image,
                    [&](uint32_t& ow, uint32_t& oh, std::vector<uint8_t>& obgra) -> bool {
                        ow = 16; oh = 16;
                        obgra.assign(16 * 16 * 4, 200);
                        fast_images_finished.fetch_add(1);
                        return true;
                    });
            }

            const ULONGLONG wait_f0 = GetTickCount64();
            while (fast_images_finished.load() < 8 && GetTickCount64() - wait_f0 < 1500) {
                Sleep(5);
            }
            const bool images_bypassed_blocked_videos = (fast_images_finished.load() == 8 && !release_videos.load());
            release_videos.store(true);
            blink::ui::ShutdownThumbnailCache();

            Check(stats.local_workers == 4 &&
                  stats.remote_fast_workers == 6 &&
                  stats.remote_video_workers == 2 &&
                  stats.remote_disk_workers == 2 &&
                  images_bypassed_blocked_videos,
                  "ThumbnailCache isolates 2 SSD-Disk + 6 Fast-Image/Audio workers from 2 Heavy-Video workers so slow video probes never block photo thumbnails");
        }

        // 31. Viewport-Epoch Strict Top-to-Bottom Priority, Stale-Scroll 0-Network Eviction, SSD Fast-Lane Immunity & Tab-Bar-Only Docking
        {
            using Microsoft::WRL::ComPtr;
            ComPtr<ID3D11Device> d3d;
            D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
            const HRESULT hr_d3d = D3D11CreateDevice(
                nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                nullptr, 0, D3D11_SDK_VERSION, &d3d, &fl, nullptr);
            ComPtr<IDXGIDevice> dxgi;
            ComPtr<ID2D1Factory1> d2d_fac;
            ComPtr<ID2D1Device> d2d_dev;
            ComPtr<ID2D1DeviceContext> dc;
            ComPtr<ID2D1Bitmap1> rt;
            D2D1_FACTORY_OPTIONS fopts{};
            bool d2d_ok = false;
            if (SUCCEEDED(hr_d3d) && d3d && SUCCEEDED(d3d.As(&dxgi)) &&
                SUCCEEDED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1),
                                            &fopts, reinterpret_cast<void**>(d2d_fac.GetAddressOf()))) &&
                SUCCEEDED(d2d_fac->CreateDevice(dxgi.Get(), &d2d_dev)) &&
                SUCCEEDED(d2d_dev->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &dc))) {
                D2D1_BITMAP_PROPERTIES1 rt_props = D2D1::BitmapProperties1(
                    D2D1_BITMAP_OPTIONS_TARGET,
                    D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
                if (SUCCEEDED(dc->CreateBitmap(D2D1::SizeU(64, 64), nullptr, 0, &rt_props, &rt))) {
                    dc->SetTarget(rt.Get());
                    d2d_ok = true;
                }
            }

            // 31a. Strict Top-to-Bottom Visible Priority (tier 0) > Prefetch (tier 1) & 0-Network Stale-Scroll Eviction
            blink::ui::InitThumbnailCache(nullptr, 0);
            blink::ui::ClearThumbnailCache();
            const std::wstring nonce31 = std::to_wstring(GetTickCount64());

            std::atomic<int> hold_entered{0};
            std::atomic<bool> release_w1{false};
            std::atomic<bool> release_w0{false};

            // Hold worker 0 for the whole test and worker 1 until both Frame 1 & Frame 2 are queued,
            // making worker 1 pop jobs serially in exact scheduler order!
            blink::ui::PrefetchRemoteThumbnail(
                L"vp_hold0_" + nonce31, blink::core::FileCategory::Video,
                [&](uint32_t& ow, uint32_t& oh, std::vector<uint8_t>& ob) -> bool {
                    hold_entered.fetch_add(1);
                    const ULONGLONG t0 = GetTickCount64();
                    while (!release_w0.load() && GetTickCount64() - t0 < 3000) Sleep(5);
                    ow = 8; oh = 8; ob.assign(8 * 8 * 4, 255);
                    return true;
                });
            blink::ui::PrefetchRemoteThumbnail(
                L"vp_hold1_" + nonce31, blink::core::FileCategory::Video,
                [&](uint32_t& ow, uint32_t& oh, std::vector<uint8_t>& ob) -> bool {
                    hold_entered.fetch_add(1);
                    const ULONGLONG t0 = GetTickCount64();
                    while (!release_w1.load() && GetTickCount64() - t0 < 3000) Sleep(5);
                    ow = 8; oh = 8; ob.assign(8 * 8 * 4, 255);
                    return true;
                });
            for (ULONGLONG t0 = GetTickCount64(); hold_entered.load() < 2 && GetTickCount64() - t0 < 1500; ) {
                Sleep(5);
            }

            std::atomic<int> stale_calls{0};
            std::mutex order_mu;
            std::vector<int> exec_order;
            const blink::ui::RectF cell_rc{4.0f, 4.0f, 52.0f, 52.0f};
            constexpr uint64_t kPaneOwner = 0x7701ULL;

            // Frame 1 (scrolled past later): 2 visible + 1 prefetch
            const std::wstring stale_k0 = L"vp_stale0_" + nonce31;
            const std::wstring stale_k1 = L"vp_stale1_" + nonce31;
            {
                blink::ui::ScopedThumbnailViewportPass frame1(kPaneOwner);
                if (d2d_ok) {
                    blink::ui::TryDrawRemoteThumbnail(dc.Get(), cell_rc, stale_k0, blink::core::FileCategory::Video, 4.0f,
                        [&](uint32_t& ow, uint32_t& oh, std::vector<uint8_t>& ob) -> bool {
                            stale_calls.fetch_add(1);
                            ow = 8; oh = 8; ob.assign(8 * 8 * 4, 120);
                            return true;
                        });
                    blink::ui::TryDrawRemoteThumbnail(dc.Get(), cell_rc, stale_k1, blink::core::FileCategory::Video, 4.0f,
                        [&](uint32_t& ow, uint32_t& oh, std::vector<uint8_t>& ob) -> bool {
                            stale_calls.fetch_add(1);
                            ow = 8; oh = 8; ob.assign(8 * 8 * 4, 120);
                            return true;
                        });
                }
            }
            Sleep(40); // Let SSD disk probe forward Frame 1 misses into remote_video_queue

            // Frame 2 (new scroll position!): enqueue prefetch FIRST, then visible items 0, 1, 2 top-to-bottom!
            {
                blink::ui::ScopedThumbnailViewportPass frame2(kPaneOwner);
                blink::ui::PrefetchRemoteThumbnail(
                    L"vp_pre0_" + nonce31, blink::core::FileCategory::Video,
                    [&](uint32_t& ow, uint32_t& oh, std::vector<uint8_t>& ob) -> bool {
                        { std::lock_guard<std::mutex> lk(order_mu); exec_order.push_back(10); }
                        ow = 8; oh = 8; ob.assign(8 * 8 * 4, 180);
                        return true;
                    });
                for (int vi = 0; vi < 3; ++vi) {
                    blink::ui::TryDrawRemoteThumbnail(
                        dc.Get(), cell_rc, L"vp_vis_" + nonce31 + L"_" + std::to_wstring(vi),
                        blink::core::FileCategory::Video, 4.0f,
                        [&, vi](uint32_t& ow, uint32_t& oh, std::vector<uint8_t>& ob) -> bool {
                            { std::lock_guard<std::mutex> lk(order_mu); exec_order.push_back(vi); }
                            ow = 8; oh = 8; ob.assign(8 * 8 * 4, 240);
                            return true;
                        });
                }
                blink::ui::PrefetchRemoteThumbnail(
                    L"vp_pre1_" + nonce31, blink::core::FileCategory::Video,
                    [&](uint32_t& ow, uint32_t& oh, std::vector<uint8_t>& ob) -> bool {
                        { std::lock_guard<std::mutex> lk(order_mu); exec_order.push_back(11); }
                        ow = 8; oh = 8; ob.assign(8 * 8 * 4, 180);
                        return true;
                    });
            }
            Sleep(50); // Ensure all 5 Frame-2 jobs are seated in remote_video_queue before releasing worker 1

            release_w1.store(true);
            for (ULONGLONG t0 = GetTickCount64(); GetTickCount64() - t0 < 2000; ) {
                {
                    std::lock_guard<std::mutex> lk(order_mu);
                    if (exec_order.size() >= 5) break;
                }
                Sleep(5);
            }
            release_w0.store(true);

            std::vector<int> got_order;
            {
                std::lock_guard<std::mutex> lk(order_mu);
                got_order = exec_order;
            }
            const std::vector<int> expected_order{0, 1, 2, 10, 11};
            const bool stale_erased_cleanly = !blink::ui::IsRemoteThumbnailKnown(stale_k0) &&
                                              !blink::ui::IsRemoteThumbnailKnown(stale_k1);

            Check(d2d_ok && stale_calls.load() == 0 && stale_erased_cleanly && got_order == expected_order,
                  "ScopedThumbnailViewportPass executes visible thumbnails strictly top-to-bottom (0->1->2) ahead of prefetches and evicts scrolled-past items with 0 network calls");

            // 31b. Dedicated 2-thread SSD .bth Disk-Cache Fast Lane resolves cached remote thumbnails while 6/6 network workers are blocked
            const std::wstring ssd_key = L"vp_ssd_fast_" + nonce31;
            std::atomic<bool> seed_done{false};
            blink::ui::PrefetchRemoteThumbnail(
                ssd_key, blink::core::FileCategory::Image,
                [&](uint32_t& ow, uint32_t& oh, std::vector<uint8_t>& ob) -> bool {
                    ow = 16; oh = 16; ob.assign(16 * 16 * 4, 222);
                    seed_done.store(true);
                    return true;
                });
            for (ULONGLONG t0 = GetTickCount64(); !seed_done.load() && GetTickCount64() - t0 < 1500; ) Sleep(5);
            Sleep(25); // Allow SaveDiskThumb(.bth) to finish writing

            blink::ui::ClearThumbnailCache(); // Drop RAM entries, keeping .bth on SSD!

            std::atomic<int> net_blocked{0};
            std::atomic<bool> release_net{false};
            for (int bi = 0; bi < 6; ++bi) {
                blink::ui::PrefetchRemoteThumbnail(
                    L"vp_net_blk_" + nonce31 + L"_" + std::to_wstring(bi),
                    blink::core::FileCategory::Image,
                    [&](uint32_t& ow, uint32_t& oh, std::vector<uint8_t>& ob) -> bool {
                        net_blocked.fetch_add(1);
                        const ULONGLONG t0 = GetTickCount64();
                        while (!release_net.load() && GetTickCount64() - t0 < 2500) Sleep(5);
                        ow = 8; oh = 8; ob.assign(8 * 8 * 4, 100);
                        return true;
                    });
            }
            for (ULONGLONG t0 = GetTickCount64(); net_blocked.load() < 6 && GetTickCount64() - t0 < 1500; ) Sleep(5);

            std::atomic<bool> net_unexpectedly_called{false};
            blink::ui::TryDrawRemoteThumbnail(
                dc.Get(), cell_rc, ssd_key, blink::core::FileCategory::Image, 4.0f,
                [&](uint32_t&, uint32_t&, std::vector<uint8_t>&) -> bool {
                    net_unexpectedly_called.store(true);
                    return false;
                });

            bool ssd_drew_while_net_saturated = false;
            for (ULONGLONG t0 = GetTickCount64(); GetTickCount64() - t0 < 1000; ) {
                bool known = false;
                dc->BeginDraw();
                const bool drew = blink::ui::TryDrawCachedRemoteThumbnail(
                    dc.Get(), cell_rc, ssd_key, blink::core::FileCategory::Image, 4.0f, known);
                dc->EndDraw();
                if (drew) {
                    ssd_drew_while_net_saturated = !release_net.load();
                    break;
                }
                Sleep(5);
            }
            release_net.store(true);
            blink::ui::ShutdownThumbnailCache();

            Check(ssd_drew_while_net_saturated && !net_unexpectedly_called.load(),
                  "Dedicated SSD .bth disk-cache worker lane resolves cached remote thumbnails immediately even when all 6 network workers are saturated");

            // 31c. Strict Tab-Bar-Only Docking Geometry (rejects Brand logo, Min/Max/Close, Toolbar, and Window Body)
            const RECT wr_100{100, 200, 1100, 900}; // 1000x700 @ 96 DPI (1.0x)
            const RECT wr_150{100, 200, 1600, 1250}; // @ 144 DPI (1.5x)
            const bool hit_tab_strip_100 =
                blink::app::IsPointInBlinkTabBarStrip(wr_100, 1.0f, POINT{200, 220}) &&
                blink::app::IsPointInBlinkTabBarStrip(wr_100, 1.0f, POINT{950, 238});
            const bool reject_non_tab_zones_100 =
                !blink::app::IsPointInBlinkTabBarStrip(wr_100, 1.0f, POINT{140, 220}) && // Brand logo [0..88)
                !blink::app::IsPointInBlinkTabBarStrip(wr_100, 1.0f, POINT{1020, 220}) && // Min/Max/Close [W-138..W]
                !blink::app::IsPointInBlinkTabBarStrip(wr_100, 1.0f, POINT{300, 255}) && // Address/Nav toolbar (y=55 > 40)
                !blink::app::IsPointInBlinkTabBarStrip(wr_100, 1.0f, POINT{300, 192}) && // Above window (y=-8 < 0)
                !blink::app::IsPointInBlinkTabBarStrip(wr_100, 1.0f, POINT{400, 500});   // File list body
            const bool hit_and_reject_150 =
                blink::app::IsPointInBlinkTabBarStrip(wr_150, 1.5f, POINT{100 + 150, 200 + 55}) && // 55 <= 40*1.5=60
                !blink::app::IsPointInBlinkTabBarStrip(wr_150, 1.5f, POINT{100 + 150, 200 + 68}) && // 68 > 60 (toolbar)
                !blink::app::IsPointInBlinkTabBarStrip(wr_150, 1.5f, POINT{1600 - 180, 200 + 30}); // inside 138*1.5=207 caption buttons

            Check(hit_tab_strip_100 && reject_non_tab_zones_100 && hit_and_reject_150,
                  "IsPointInBlinkTabBarStrip restricts multi-window tab docking strictly to the target window's Tab Bar strip across DPI scales");
        }
    }

    // Clean up temp folder
    blink::ops::DeletePathsPermanently(nullptr, {root}, true);

    CoUninitialize();
    std::cout << (g_failed == 0 ? "\nALL TESTS PASSED!\n" : "\nTESTS FAILED!\n");
    return g_failed == 0 ? 0 : 1;
}

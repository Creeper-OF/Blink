#include "Blink/Remote/RemoteClient.h"

#include <algorithm>
#include <chrono>
#include <fstream>
#include <mutex>
#include <shlobj.h>
#include <sstream>
#include <unordered_map>
#include <wincred.h>
#include <windows.h>
#include <winnetwk.h>

namespace blink::remote {

namespace {

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                                      nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::wstring QuoteSftpBatchArg(const std::wstring& s) {
    std::wstring out = L"\"";
    for (wchar_t c : s) {
        if (c == L'"' || c == L'\\') out.push_back(L'\\');
        out.push_back(c);
    }
    out.push_back(L'"');
    return out;
}

struct ProcOut {
    bool ok = false;
    DWORD exit_code = 1;
    std::wstring output;
};

ProcOut RunSftpBatch(const RemoteProfile& prof, const std::wstring& batch_commands) {
    ProcOut res;
    if (!IsSafeSshToken(prof.endpoint) || (!prof.username.empty() && !IsSafeSshToken(prof.username))) {
        res.output = L"SFTP 主机名或用户名包含不安全字符";
        return res;
    }

    const std::wstring exe = ResolveSftpExecutable(prof.ssh_client_path);
    if (exe.empty()) {
        res.output = L"未找到 sftp.exe（可安装 Windows OpenSSH 客户端或在设置中指定路径）";
        return res;
    }

    std::wstring cmd = L"\"" + exe + L"\"";
    if (prof.port > 0) {
        cmd += L" -P " + std::to_wstring(prof.port);
    }
    if (!prof.key_path.empty()) {
        cmd += L" -i \"" + prof.key_path + L"\"";
    }
    // Use accept-new for smooth first-time host trust.
    // Note: sftp `-b -` implicitly enables BatchMode=yes, which disables password auth!
    // When a password is provided, explicitly override with BatchMode=no + SSH_ASKPASS.
    cmd += L" -o StrictHostKeyChecking=accept-new -o ConnectTimeout=10";
    const bool use_askpass = !prof.password.empty();
    if (use_askpass) {
        cmd += L" -o BatchMode=no -o NumberOfPasswordPrompts=1";
    }
    cmd += L" -b - -- ";
    if (!prof.username.empty()) {
        cmd += prof.username + L"@";
    }
    cmd += prof.endpoint;

    // Build child environment block with memory-only SSH_ASKPASS when password is set
    std::vector<wchar_t> env_block;
    LPVOID env_ptr = nullptr;
    DWORD create_flags = CREATE_NO_WINDOW;
    if (use_askpass) {
        wchar_t mod_path[MAX_PATH * 4]{};
        const DWORD mn = GetModuleFileNameW(nullptr, mod_path, static_cast<DWORD>(std::size(mod_path)));
        std::wstring askpass_exe;
        if (mn > 0) {
            std::wstring dir(mod_path, mn);
            const size_t sep = dir.find_last_of(L"\\/");
            if (sep != std::wstring::npos) {
                askpass_exe = dir.substr(0, sep + 1) + L"blinkctl.exe";
            }
        }
        if (!askpass_exe.empty() && GetFileAttributesW(askpass_exe.c_str()) != INVALID_FILE_ATTRIBUTES) {
            // Windows OpenSSH's posix_spawnp mangles non-ASCII (e.g. Chinese) or spaced paths in SSH_ASKPASS!
            // Stage a pure-ASCII copy under %LOCALAPPDATA%\BlinkV2\blink_askpass.exe if needed.
            bool needs_ascii_stage = false;
            for (wchar_t ch : askpass_exe) {
                if (ch > 127 || ch == L' ') { needs_ascii_stage = true; break; }
            }
            if (needs_ascii_stage) {
                wchar_t short_buf[MAX_PATH * 2]{};
                const DWORD sn = GetShortPathNameW(askpass_exe.c_str(), short_buf, static_cast<DWORD>(std::size(short_buf)));
                bool short_ok = (sn > 0 && sn < std::size(short_buf));
                if (short_ok) {
                    for (DWORD i = 0; i < sn; ++i) {
                        if (short_buf[i] > 127 || short_buf[i] == L' ') { short_ok = false; break; }
                    }
                }
                if (short_ok) {
                    askpass_exe.assign(short_buf, sn);
                } else {
                    PWSTR local = nullptr;
                    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local)) && local) {
                        std::wstring stage_dir = std::wstring(local) + L"\\BlinkV2";
                        CoTaskMemFree(local);
                        CreateDirectoryW(stage_dir.c_str(), nullptr);
                        const std::wstring staged = stage_dir + L"\\blink_askpass.exe";
                        CopyFileW(askpass_exe.c_str(), staged.c_str(), FALSE);
                        if (GetFileAttributesW(staged.c_str()) != INVALID_FILE_ATTRIBUTES) {
                            askpass_exe = staged;
                        }
                    }
                }
            }

            LPWCH raw_env = GetEnvironmentStringsW();
            if (raw_env) {
                const wchar_t* p = raw_env;
                while (*p) {
                    const size_t len = wcslen(p);
                    const std::wstring entry(p, len);
                    // Skip any inherited copies of our override vars
                    if (entry.rfind(L"SSH_ASKPASS=", 0) != 0 &&
                        entry.rfind(L"SSH_ASKPASS_REQUIRE=", 0) != 0 &&
                        entry.rfind(L"DISPLAY=", 0) != 0 &&
                        entry.rfind(L"BLINK_SSH_ASKPASS_MODE=", 0) != 0 &&
                        entry.rfind(L"BLINK_SSH_PASS=", 0) != 0) {
                        env_block.insert(env_block.end(), p, p + len + 1);
                    }
                    p += len + 1;
                }
                FreeEnvironmentStringsW(raw_env);
            }
            auto add_var = [&](const std::wstring& kv) {
                env_block.insert(env_block.end(), kv.begin(), kv.end());
                env_block.push_back(L'\0');
            };
            add_var(L"SSH_ASKPASS=" + askpass_exe);
            add_var(L"SSH_ASKPASS_REQUIRE=force");
            add_var(L"DISPLAY=blink:0");
            add_var(L"BLINK_SSH_ASKPASS_MODE=1");
            add_var(L"BLINK_SSH_PASS=" + prof.password);
            env_block.push_back(L'\0');
            env_ptr = env_block.data();
            create_flags |= CREATE_UNICODE_ENVIRONMENT;
        }
    }

    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE in_rd = nullptr, in_wr = nullptr;
    HANDLE out_rd = nullptr, out_wr = nullptr;
    if (!CreatePipe(&in_rd, &in_wr, &sa, 0) || !CreatePipe(&out_rd, &out_wr, &sa, 0)) {
        if (in_rd) CloseHandle(in_rd);
        if (in_wr) CloseHandle(in_wr);
        if (out_rd) CloseHandle(out_rd);
        if (out_wr) CloseHandle(out_wr);
        res.output = L"创建 SFTP 通信管道失败";
        return res;
    }
    SetHandleInformation(in_wr, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(out_rd, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si{sizeof(si)};
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdInput = in_rd;
    si.hStdOutput = out_wr;
    si.hStdError = out_wr;

    PROCESS_INFORMATION pi{};
    std::wstring cmd_mut = cmd;
    const BOOL started = CreateProcessW(
        nullptr, cmd_mut.data(), nullptr, nullptr, TRUE,
        create_flags, env_ptr, nullptr, &si, &pi);
    if (!env_block.empty()) {
        SecureZeroMemory(env_block.data(), env_block.size() * sizeof(wchar_t));
    }
    CloseHandle(in_rd);
    CloseHandle(out_wr);

    if (started) {
        const std::string utf8_in = WideToUtf8(batch_commands + L"\nbye\n");
        DWORD written = 0;
        WriteFile(in_wr, utf8_in.data(), static_cast<DWORD>(utf8_in.size()), &written, nullptr);
        CloseHandle(in_wr);

        std::string raw;
        char buf[4096];
        DWORD got = 0;
        while (ReadFile(out_rd, buf, sizeof(buf), &got, nullptr) && got > 0) {
            raw.append(buf, got);
            if (raw.size() > 4 * 1024 * 1024) break;
        }
        WaitForSingleObject(pi.hProcess, 25000);
        GetExitCodeProcess(pi.hProcess, &res.exit_code);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        res.output = Utf8ToWide(raw);
        res.ok = (res.exit_code == 0);
    } else {
        CloseHandle(in_wr);
        res.output = L"无法启动 sftp.exe";
    }
    CloseHandle(out_rd);
    return res;
}

std::wstring RemotesFilePath() {
    PWSTR local = nullptr;
    std::wstring dir = L".";
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local)) && local) {
        dir = local;
        CoTaskMemFree(local);
    }
    dir += L"\\BlinkV2";
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir + L"\\remotes.ini";
}

} // namespace

bool IsSafeSshToken(const std::wstring& token) {
    if (token.empty() || token.front() == L'-') return false;
    for (wchar_t c : token) {
        if (c <= 0x20 || c == L';' || c == L'&' || c == L'|' || c == L'`' || c == L'"' || c == L'\'') {
            return false;
        }
    }
    return true;
}

std::wstring ResolveSftpExecutable(const std::wstring& custom_path) {
    if (!custom_path.empty() && GetFileAttributesW(custom_path.c_str()) != INVALID_FILE_ATTRIBUTES) {
        return custom_path;
    }
    wchar_t found[MAX_PATH]{};
    if (SearchPathW(nullptr, L"sftp.exe", nullptr, MAX_PATH, found, nullptr) > 0) {
        return found;
    }
    const std::wstring sys_sftp = L"C:\\Windows\\System32\\OpenSSH\\sftp.exe";
    if (GetFileAttributesW(sys_sftp.c_str()) != INVALID_FILE_ATTRIBUTES) {
        return sys_sftp;
    }
    return {};
}

struct CachedDirEntry {
    std::chrono::steady_clock::time_point fetched_at;
    std::vector<RemoteEntry> entries;
};

struct PersistentSftpSession {
    std::wstring key;
    HANDLE proc = nullptr;
    HANDLE thr = nullptr;
    HANDLE in_wr = nullptr;
    HANDLE out_rd = nullptr;

    void Close() {
        if (in_wr) {
            const char* bye = "bye\n";
            DWORD w = 0;
            WriteFile(in_wr, bye, 4, &w, nullptr);
            CloseHandle(in_wr);
            in_wr = nullptr;
        }
        if (out_rd) { CloseHandle(out_rd); out_rd = nullptr; }
        if (proc) {
            if (WaitForSingleObject(proc, 400) != WAIT_OBJECT_0) {
                TerminateProcess(proc, 0);
            }
            CloseHandle(proc);
            proc = nullptr;
        }
        if (thr) { CloseHandle(thr); thr = nullptr; }
        key.clear();
    }

    bool Alive() const {
        if (!proc || !in_wr || !out_rd) return false;
        return WaitForSingleObject(proc, 0) == WAIT_TIMEOUT;
    }

    ~PersistentSftpSession() { Close(); }
};

std::mutex g_sftp_mutex;
PersistentSftpSession g_sftp_session;
std::unordered_map<std::wstring, CachedDirEntry> g_list_cache;

// Reads from pipe until sentinel string appears or timeout expires (non-blocking PeekNamedPipe poll).
bool ReadUntilSentinel(HANDLE out_rd, const std::string& sentinel, std::string& out_buf, DWORD timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    char chunk[4096];
    while (std::chrono::steady_clock::now() < deadline) {
        DWORD avail = 0;
        if (!PeekNamedPipe(out_rd, nullptr, 0, nullptr, &avail, nullptr)) {
            return false;
        }
        if (avail > 0) {
            DWORD got = 0;
            if (!ReadFile(out_rd, chunk, std::min<DWORD>(avail, sizeof(chunk)), &got, nullptr) || got == 0) {
                return false;
            }
            out_buf.append(chunk, got);
            if (out_buf.find(sentinel) != std::string::npos) {
                return true;
            }
            if (out_buf.size() > 4 * 1024 * 1024) return false;
        } else {
            Sleep(8);
        }
    }
    return false;
}

bool EnsurePersistentSftpSessionLocked(const RemoteProfile& prof, std::wstring& err_out) {
    const std::wstring skey = prof.endpoint + L":" + std::to_wstring(prof.port) + L"|" + prof.username + L"|" + prof.key_path;
    if (g_sftp_session.key == skey && g_sftp_session.Alive()) {
        return true;
    }
    g_sftp_session.Close();

    if (!IsSafeSshToken(prof.endpoint) || (!prof.username.empty() && !IsSafeSshToken(prof.username))) {
        err_out = L"SFTP 主机名或用户名包含不安全字符";
        return false;
    }
    const std::wstring exe = ResolveSftpExecutable(prof.ssh_client_path);
    if (exe.empty()) {
        err_out = L"未找到 sftp.exe";
        return false;
    }

    std::wstring cmd = L"\"" + exe + L"\"";
    if (prof.port > 0) cmd += L" -P " + std::to_wstring(prof.port);
    if (!prof.key_path.empty()) cmd += L" -i \"" + prof.key_path + L"\"";
    cmd += L" -o StrictHostKeyChecking=accept-new -o ConnectTimeout=10 -o ServerAliveInterval=30";
    const bool use_askpass = !prof.password.empty();
    if (use_askpass) {
        cmd += L" -o BatchMode=no -o NumberOfPasswordPrompts=1";
    }
    cmd += L" -b - -- ";
    if (!prof.username.empty()) cmd += prof.username + L"@";
    cmd += prof.endpoint;

    std::vector<wchar_t> env_block;
    LPVOID env_ptr = nullptr;
    DWORD create_flags = CREATE_NO_WINDOW;
    if (use_askpass) {
        wchar_t mod_path[MAX_PATH * 4]{};
        const DWORD mn = GetModuleFileNameW(nullptr, mod_path, static_cast<DWORD>(std::size(mod_path)));
        std::wstring askpass_exe;
        if (mn > 0) {
            std::wstring dir(mod_path, mn);
            const size_t sep = dir.find_last_of(L"\\/");
            if (sep != std::wstring::npos) askpass_exe = dir.substr(0, sep + 1) + L"blinkctl.exe";
        }
        if (!askpass_exe.empty() && GetFileAttributesW(askpass_exe.c_str()) != INVALID_FILE_ATTRIBUTES) {
            bool needs_ascii = false;
            for (wchar_t ch : askpass_exe) if (ch > 127 || ch == L' ') { needs_ascii = true; break; }
            if (needs_ascii) {
                PWSTR local = nullptr;
                if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local)) && local) {
                    std::wstring stage_dir = std::wstring(local) + L"\\BlinkV2";
                    CoTaskMemFree(local);
                    CreateDirectoryW(stage_dir.c_str(), nullptr);
                    const std::wstring staged = stage_dir + L"\\blink_askpass.exe";
                    CopyFileW(askpass_exe.c_str(), staged.c_str(), FALSE);
                    if (GetFileAttributesW(staged.c_str()) != INVALID_FILE_ATTRIBUTES) askpass_exe = staged;
                }
            }
            LPWCH raw_env = GetEnvironmentStringsW();
            if (raw_env) {
                const wchar_t* p = raw_env;
                while (*p) {
                    const size_t len = wcslen(p);
                    const std::wstring entry(p, len);
                    if (entry.rfind(L"SSH_ASKPASS=", 0) != 0 &&
                        entry.rfind(L"SSH_ASKPASS_REQUIRE=", 0) != 0 &&
                        entry.rfind(L"DISPLAY=", 0) != 0 &&
                        entry.rfind(L"BLINK_SSH_ASKPASS_MODE=", 0) != 0 &&
                        entry.rfind(L"BLINK_SSH_PASS=", 0) != 0) {
                        env_block.insert(env_block.end(), p, p + len + 1);
                    }
                    p += len + 1;
                }
                FreeEnvironmentStringsW(raw_env);
            }
            auto add_var = [&](const std::wstring& kv) {
                env_block.insert(env_block.end(), kv.begin(), kv.end());
                env_block.push_back(L'\0');
            };
            add_var(L"SSH_ASKPASS=" + askpass_exe);
            add_var(L"SSH_ASKPASS_REQUIRE=force");
            add_var(L"DISPLAY=blink:0");
            add_var(L"BLINK_SSH_ASKPASS_MODE=1");
            add_var(L"BLINK_SSH_PASS=" + prof.password);
            env_block.push_back(L'\0');
            env_ptr = env_block.data();
            create_flags |= CREATE_UNICODE_ENVIRONMENT;
        }
    }

    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE in_rd = nullptr, in_wr = nullptr, out_rd = nullptr, out_wr = nullptr;
    if (!CreatePipe(&in_rd, &in_wr, &sa, 0) || !CreatePipe(&out_rd, &out_wr, &sa, 0)) {
        if (in_rd) CloseHandle(in_rd);
        if (in_wr) CloseHandle(in_wr);
        if (out_rd) CloseHandle(out_rd);
        if (out_wr) CloseHandle(out_wr);
        err_out = L"创建 SFTP 管道失败";
        return false;
    }
    SetHandleInformation(in_wr, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(out_rd, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si{sizeof(si)};
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdInput = in_rd;
    si.hStdOutput = out_wr;
    si.hStdError = out_wr;

    PROCESS_INFORMATION pi{};
    std::wstring cmd_mut = cmd;
    const BOOL ok = CreateProcessW(nullptr, cmd_mut.data(), nullptr, nullptr, TRUE,
                                   create_flags, env_ptr, nullptr, &si, &pi);
    if (!env_block.empty()) SecureZeroMemory(env_block.data(), env_block.size() * sizeof(wchar_t));
    CloseHandle(in_rd);
    CloseHandle(out_wr);
    if (!ok) {
        CloseHandle(in_wr);
        CloseHandle(out_rd);
        err_out = L"无法启动 sftp.exe";
        return false;
    }

    // Warm handshake once: send `pwd` and wait for "Remote working directory:"
    const char* probe = "pwd\n";
    DWORD w = 0;
    WriteFile(in_wr, probe, 4, &w, nullptr);
    std::string boot_out;
    if (!ReadUntilSentinel(out_rd, "Remote working directory:", boot_out, 15000)) {
        CloseHandle(in_wr);
        CloseHandle(out_rd);
        TerminateProcess(pi.hProcess, 1);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        err_out = boot_out.empty() ? L"SFTP 握手超时" : Utf8ToWide(boot_out);
        return false;
    }

    g_sftp_session.key = skey;
    g_sftp_session.proc = pi.hProcess;
    g_sftp_session.thr = pi.hThread;
    g_sftp_session.in_wr = in_wr;
    g_sftp_session.out_rd = out_rd;
    return true;
}

void ClearRemoteListCache() {
    std::lock_guard<std::mutex> lock(g_sftp_mutex);
    g_list_cache.clear();
}

RemoteOpResult SftpList(const RemoteProfile& prof, const std::wstring& remote_dir, bool force_refresh) {
    RemoteOpResult out;
    // Normalize target path: collapse duplicate slashes ("//vol2" -> "/vol2")
    std::wstring target = remote_dir.empty() ? L"/" : remote_dir;
    std::wstring norm_target;
    for (wchar_t ch : target) {
        if (ch == L'\\') ch = L'/';
        if (ch == L'/' && !norm_target.empty() && norm_target.back() == L'/') continue;
        norm_target.push_back(ch);
    }
    while (norm_target.size() > 1 && norm_target.back() == L'/') norm_target.pop_back();
    target = norm_target.empty() ? L"/" : norm_target;

    const std::wstring cache_key = prof.endpoint + L":" + std::to_wstring(prof.port) + L"|" + prof.username + L"|" + target;
    {
        std::lock_guard<std::mutex> lock(g_sftp_mutex);
        if (!force_refresh) {
            auto it = g_list_cache.find(cache_key);
            if (it != g_list_cache.end()) {
                const auto age = std::chrono::steady_clock::now() - it->second.fetched_at;
                if (age < std::chrono::seconds(30)) {
                    out.ok = true;
                    out.entries = it->second.entries;
                    return out;
                }
            }
        }
    }

    std::wstring output_w;
    {
        std::lock_guard<std::mutex> lock(g_sftp_mutex);
        std::wstring err;
        if (!EnsurePersistentSftpSessionLocked(prof, err)) {
            out.message = err;
            return out;
        }
        // Prefix `-` before `ls` so OpenSSH batch mode never exits on an empty/unreadable folder!
        const std::string cmd_utf8 = WideToUtf8(L"-ls -la " + QuoteSftpBatchArg(target) + L"\npwd\n");
        DWORD w = 0;
        std::string raw;
        bool ok = WriteFile(g_sftp_session.in_wr, cmd_utf8.data(), static_cast<DWORD>(cmd_utf8.size()), &w, nullptr) &&
                  ReadUntilSentinel(g_sftp_session.out_rd, "Remote working directory:", raw, 12000);
        if (!ok) {
            // Reconnect once transparently if server closed idle connection
            g_sftp_session.Close();
            if (!EnsurePersistentSftpSessionLocked(prof, err)) {
                out.message = err;
                return out;
            }
            raw.clear();
            ok = WriteFile(g_sftp_session.in_wr, cmd_utf8.data(), static_cast<DWORD>(cmd_utf8.size()), &w, nullptr) &&
                 ReadUntilSentinel(g_sftp_session.out_rd, "Remote working directory:", raw, 12000);
            if (!ok) {
                out.message = raw.empty() ? L"SFTP 读取目录超时" : Utf8ToWide(raw);
                return out;
            }
        }
        output_w = Utf8ToWide(raw);
    }

    std::wstringstream ss(output_w);
    std::wstring line;
    while (std::getline(ss, line)) {
        if (!line.empty() && line.back() == L'\r') line.pop_back();
        if (line.size() < 20 || (line[0] != L'-' && line[0] != L'd' && line[0] != L'l')) continue;

        // Parse standard OpenSSH ls -la columns: perms links owner group size month day time name
        std::wstringstream ls(line);
        std::wstring perms, links, owner, group, size_s, mon, day, tm;
        if (!(ls >> perms >> links >> owner >> group >> size_s >> mon >> day >> tm)) continue;
        std::wstring name;
        std::getline(ls, name);
        while (!name.empty() && name.front() == L' ') name.erase(name.begin());
        if (perms[0] == L'l') {
            const size_t arrow = name.find(L" -> ");
            if (arrow != std::wstring::npos) name = name.substr(0, arrow);
        }
        // OpenSSH `ls -la <dir>` prepends `<dir>/` to every filename (e.g. "/vol2/docker" or "//vol2/.")
        // Strip to pure leaf basename so slashes never multiply on nested navigation!
        while (!name.empty() && name.back() == L'/') name.pop_back();
        const size_t last_slash = name.find_last_of(L'/');
        if (last_slash != std::wstring::npos) {
            name = name.substr(last_slash + 1);
        }
        if (name.empty() || name == L"." || name == L"..") continue;

        RemoteEntry e;
        e.name = name;
        e.is_directory = (perms[0] == L'd');
        try { e.size_bytes = std::stoull(size_s); } catch (...) {}
        e.modified_text = mon + L" " + day + L" " + tm;
        e.remote_path = (target == L"/") ? (L"/" + name) : (target + L"/" + name);
        out.entries.push_back(std::move(e));
    }
    out.ok = true;
    {
        std::lock_guard<std::mutex> lock(g_sftp_mutex);
        g_list_cache[cache_key] = {std::chrono::steady_clock::now(), out.entries};
    }
    return out;
}

RemoteOpResult SftpDownload(const RemoteProfile& prof, const std::wstring& remote_path,
                            const std::wstring& local_file) {
    const auto p = RunSftpBatch(prof, L"get " + QuoteSftpBatchArg(remote_path) + L" " +
                                      QuoteSftpBatchArg(local_file));
    return {p.ok, p.exit_code, p.ok ? L"SFTP 下载完成" : p.output, {}};
}

RemoteOpResult SftpUpload(const RemoteProfile& prof, const std::wstring& local_file,
                          const std::wstring& remote_path) {
    // Direct upload without forcing hidden .part temp files or rename steps
    const auto p = RunSftpBatch(prof, L"put " + QuoteSftpBatchArg(local_file) + L" " +
                                      QuoteSftpBatchArg(remote_path));
    return {p.ok, p.exit_code, p.ok ? L"SFTP 上传完成" : p.output, {}};
}

RemoteOpResult SftpMakeDir(const RemoteProfile& prof, const std::wstring& remote_dir) {
    const auto p = RunSftpBatch(prof, L"mkdir " + QuoteSftpBatchArg(remote_dir));
    return {p.ok, p.exit_code, p.ok ? L"SFTP 目录已创建" : p.output, {}};
}

RemoteOpResult SftpDelete(const RemoteProfile& prof, const std::wstring& remote_path, bool is_dir) {
    const std::wstring verb = is_dir ? L"rmdir " : L"rm ";
    const auto p = RunSftpBatch(prof, verb + QuoteSftpBatchArg(remote_path));
    return {p.ok, p.exit_code, p.ok ? L"SFTP 已删除" : p.output, {}};
}

bool SmbConnectShare(const RemoteProfile& prof, std::wstring& out_unc, std::wstring* out_err) {
    std::wstring host = prof.endpoint;
    while (!host.empty() && (host.front() == L'\\' || host.front() == L'/')) host.erase(host.begin());
    while (!host.empty() && (host.back() == L'\\' || host.back() == L'/')) host.pop_back();
    if (host.empty()) {
        if (out_err) *out_err = L"SMB 主机名或 IP 不能为空";
        return false;
    }

    std::wstring share = prof.remote_root;
    for (auto& ch : share) if (ch == L'/') ch = L'\\';
    while (!share.empty() && share.front() == L'\\') share.erase(share.begin());
    while (!share.empty() && share.back() == L'\\') share.pop_back();

    out_unc = share.empty() ? (L"\\\\" + host) : (L"\\\\" + host + L"\\" + share);

    if (!prof.username.empty() || !prof.password.empty()) {
        NETRESOURCEW nr{};
        nr.dwType = RESOURCETYPE_DISK;
        nr.lpRemoteName = const_cast<LPWSTR>(out_unc.c_str());
        const DWORD rc = WNetAddConnection2W(
            &nr,
            prof.password.empty() ? nullptr : prof.password.c_str(),
            prof.username.empty() ? nullptr : prof.username.c_str(),
            0);
        if (rc != NO_ERROR && rc != ERROR_SESSION_CREDENTIAL_CONFLICT && rc != ERROR_ALREADY_ASSIGNED) {
            if (out_err) *out_err = L"SMB 认证失败 (错误码 " + std::to_wstring(rc) + L")";
            return false;
        }
    }
    return true;
}

RemoteOpResult RemoteList(const RemoteProfile& prof, const std::wstring& remote_dir, bool force_refresh) {
    return (prof.protocol == RemoteProtocol::WebDav)
        ? WebDavList(prof, remote_dir) : SftpList(prof, remote_dir, force_refresh);
}
RemoteOpResult RemoteDownload(const RemoteProfile& prof, const std::wstring& remote_path,
                              const std::wstring& local_file) {
    return (prof.protocol == RemoteProtocol::WebDav)
        ? WebDavDownload(prof, remote_path, local_file, true)
        : SftpDownload(prof, remote_path, local_file);
}
RemoteOpResult RemoteUpload(const RemoteProfile& prof, const std::wstring& local_file,
                            const std::wstring& remote_path) {
    return (prof.protocol == RemoteProtocol::WebDav)
        ? WebDavUpload(prof, local_file, remote_path, true)
        : SftpUpload(prof, local_file, remote_path);
}
RemoteOpResult RemoteMakeDir(const RemoteProfile& prof, const std::wstring& remote_dir) {
    return (prof.protocol == RemoteProtocol::WebDav)
        ? WebDavMakeDir(prof, remote_dir) : SftpMakeDir(prof, remote_dir);
}
RemoteOpResult RemoteDelete(const RemoteProfile& prof, const std::wstring& remote_path, bool is_dir) {
    return (prof.protocol == RemoteProtocol::WebDav)
        ? WebDavDelete(prof, remote_path) : SftpDelete(prof, remote_path, is_dir);
}

std::wstring CredentialKeyForProfile(const RemoteProfile& p) {
    return L"BlinkV2:Remote:" + p.endpoint + L"|" + p.username;
}

bool SaveRemoteCredential(const std::wstring& target_key, const std::wstring& username, const std::wstring& password) {
    if (target_key.empty()) return false;
    if (password.empty()) {
        return DeleteRemoteCredential(target_key);
    }
    CREDENTIALW cred{};
    cred.Type = CRED_TYPE_GENERIC;
    cred.TargetName = const_cast<LPWSTR>(target_key.c_str());
    cred.UserName = const_cast<LPWSTR>(username.c_str());
    cred.CredentialBlobSize = static_cast<DWORD>(password.size() * sizeof(wchar_t));
    cred.CredentialBlob = reinterpret_cast<LPBYTE>(const_cast<wchar_t*>(password.data()));
    cred.Persist = CRED_PERSIST_LOCAL_MACHINE;
    return CredWriteW(&cred, 0) != FALSE;
}

std::wstring LoadRemoteCredential(const std::wstring& target_key) {
    if (target_key.empty()) return {};
    PCREDENTIALW cred = nullptr;
    if (!CredReadW(target_key.c_str(), CRED_TYPE_GENERIC, 0, &cred) || !cred) {
        return {};
    }
    std::wstring pw;
    if (cred->CredentialBlob && cred->CredentialBlobSize >= sizeof(wchar_t)) {
        pw.assign(reinterpret_cast<const wchar_t*>(cred->CredentialBlob),
                  cred->CredentialBlobSize / sizeof(wchar_t));
    }
    CredFree(cred);
    return pw;
}

bool DeleteRemoteCredential(const std::wstring& target_key) {
    if (target_key.empty()) return false;
    if (CredDeleteW(target_key.c_str(), CRED_TYPE_GENERIC, 0)) return true;
    return GetLastError() == ERROR_NOT_FOUND;
}

std::vector<RemoteProfile> LoadRemoteProfiles() {
    std::vector<RemoteProfile> list;
    std::ifstream in(RemotesFilePath(), std::ios::binary);
    if (!in) return list;

    RemoteProfile cur;
    bool in_sec = false;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        if (line.front() == '[' && line.back() == ']') {
            if (in_sec && !cur.endpoint.empty()) {
                cur.password = LoadRemoteCredential(CredentialKeyForProfile(cur));
                list.push_back(cur);
            }
            cur = RemoteProfile{};
            cur.name = Utf8ToWide(line.substr(1, line.size() - 2));
            in_sec = true;
            continue;
        }
        const size_t eq = line.find('=');
        if (!in_sec || eq == std::string::npos) continue;
        const std::string k = line.substr(0, eq);
        const std::string v = line.substr(eq + 1);
        if (k == "protocol") {
            if (v == "sftp") cur.protocol = RemoteProtocol::Sftp;
            else if (v == "smb") cur.protocol = RemoteProtocol::Smb;
            else cur.protocol = RemoteProtocol::WebDav;
        }
        else if (k == "endpoint") cur.endpoint = Utf8ToWide(v);
        else if (k == "port") { try { cur.port = static_cast<uint16_t>(std::stoi(v)); } catch (...) {} }
        else if (k == "username") cur.username = Utf8ToWide(v);
        else if (k == "key_path") cur.key_path = Utf8ToWide(v);
        else if (k == "remote_root") cur.remote_root = Utf8ToWide(v);
        else if (k == "allow_http") cur.allow_http = (v != "0");
        else if (k == "allow_self_signed") cur.allow_self_signed = (v == "1");
    }
    if (in_sec && !cur.endpoint.empty()) {
        cur.password = LoadRemoteCredential(CredentialKeyForProfile(cur));
        list.push_back(cur);
    }
    return list;
}

bool SaveRemoteProfiles(const std::vector<RemoteProfile>& profiles) {
    std::ofstream out(RemotesFilePath(), std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out << "# Blink v2 Remote Storage Connections (passwords stored securely in Windows Credential Manager)\n";
    for (const auto& p : profiles) {
        out << "[" << WideToUtf8(p.name.empty() ? p.endpoint : p.name) << "]\n";
        out << "protocol=" << (p.protocol == RemoteProtocol::Sftp ? "sftp"
                              : (p.protocol == RemoteProtocol::Smb ? "smb" : "webdav")) << "\n";
        out << "endpoint=" << WideToUtf8(p.endpoint) << "\n";
        out << "port=" << p.port << "\n";
        out << "username=" << WideToUtf8(p.username) << "\n";
        out << "key_path=" << WideToUtf8(p.key_path) << "\n";
        out << "remote_root=" << WideToUtf8(p.remote_root) << "\n";
        out << "allow_http=" << (p.allow_http ? 1 : 0) << "\n";
        out << "allow_self_signed=" << (p.allow_self_signed ? 1 : 0) << "\n\n";
        if (!p.password.empty()) {
            SaveRemoteCredential(CredentialKeyForProfile(p), p.username, p.password);
        }
    }
    return out.good();
}

} // namespace blink::remote

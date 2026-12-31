#include "Blink/Remote/RemoteClient.h"
#include "Blink/Core/FileBrowser.h"
#include "Blink/Core/Logger.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace blink::remote {

namespace {

constexpr uint64_t kInlineHashMaxBytes = 1024ULL * 1024ULL; // 1 MB fast content fingerprint

struct LocalFileSignature {
    bool exists = false;
    uint64_t size_bytes = 0;
    uint64_t write_ft = 0;
    uint64_t change_ft = 0;
    uint64_t file_index = 0;
    bool has_content_hash = false;
    uint64_t content_hash = 0;
};

bool IsSameObservedState(const LocalFileSignature& a, const LocalFileSignature& b) noexcept {
    if (a.exists != b.exists) return false;
    if (!a.exists) return true;
    if (a.size_bytes != b.size_bytes || a.write_ft != b.write_ft ||
        a.change_ft != b.change_ft || a.file_index != b.file_index) {
        return false;
    }
    if (a.has_content_hash && b.has_content_hash && a.content_hash != b.content_hash) {
        return false;
    }
    return true;
}

bool HasContentOrMetaChangedFromSynced(const LocalFileSignature& cur,
                                       const LocalFileSignature& synced,
                                       bool& out_metadata_only_unchanged_bytes) noexcept {
    out_metadata_only_unchanged_bytes = false;
    if (!cur.exists) return false;
    const bool meta_diff = (cur.size_bytes != synced.size_bytes) ||
                           (cur.write_ft != synced.write_ft) ||
                           (cur.file_index != 0 && synced.file_index != 0 && cur.file_index != synced.file_index);
    const bool hash_comparable = (cur.has_content_hash && synced.has_content_hash);
    const bool hash_diff = hash_comparable && (cur.content_hash != synced.content_hash);

    if (!meta_diff && !hash_diff) {
        return false;
    }
    if (meta_diff && hash_comparable && !hash_diff && cur.size_bytes == synced.size_bytes) {
        out_metadata_only_unchanged_bytes = true;
        return false;
    }
    return true;
}

bool IsFileCurrentlyWriteLocked(const std::wstring& path) noexcept {
    if (path.empty()) return false;
    HANDLE hp = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hp != INVALID_HANDLE_VALUE) {
        CloseHandle(hp);
        return false;
    }
    const DWORD err = GetLastError();
    return (err == ERROR_SHARING_VIOLATION || err == ERROR_LOCK_VIOLATION);
}

LocalFileSignature ProbeLocalFileSignature(const std::wstring& path,
                                           bool compute_small_hash,
                                           bool& out_write_locked,
                                           bool check_write_lock = false) {
    LocalFileSignature sig;
    out_write_locked = false;
    if (path.empty()) return sig;

    // Open with full FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE so background hashing
    // NEVER blocks concurrent editor Ctrl+S saves!
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return sig;
    }
    if (check_write_lock) {
        out_write_locked = IsFileCurrentlyWriteLocked(path);
    }

    BY_HANDLE_FILE_INFORMATION bhfi{};
    if (GetFileInformationByHandle(h, &bhfi) &&
        (bhfi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        sig.exists = true;
        sig.size_bytes = (static_cast<uint64_t>(bhfi.nFileSizeHigh) << 32) | bhfi.nFileSizeLow;
        sig.write_ft = (static_cast<uint64_t>(bhfi.ftLastWriteTime.dwHighDateTime) << 32) |
                       bhfi.ftLastWriteTime.dwLowDateTime;
        sig.file_index = (static_cast<uint64_t>(bhfi.nFileIndexHigh) << 32) | bhfi.nFileIndexLow;

        FILE_BASIC_INFO fbi{};
        if (GetFileInformationByHandleEx(h, FileBasicInfo, &fbi, sizeof(fbi))) {
            sig.change_ft = static_cast<uint64_t>(fbi.ChangeTime.QuadPart);
        } else {
            sig.change_ft = sig.write_ft;
        }

        if (compute_small_hash && sig.size_bytes <= kInlineHashMaxBytes) {
            uint64_t hval = 14695981039346656037ULL;
            uint8_t buf[16384];
            uint64_t total_read = 0;
            bool read_ok = true;
            while (total_read < sig.size_bytes) {
                DWORD got = 0;
                const DWORD want = static_cast<DWORD>(
                    std::min<uint64_t>(sizeof(buf), sig.size_bytes - total_read));
                if (!ReadFile(h, buf, want, &got, nullptr) || got == 0) {
                    read_ok = false;
                    break;
                }
                for (DWORD i = 0; i < got; ++i) {
                    hval ^= static_cast<uint64_t>(buf[i]);
                    hval *= 1099511628211ULL;
                }
                total_read += got;
            }
            if (read_ok && total_read == sig.size_bytes) {
                sig.has_content_hash = true;
                sig.content_hash = hval;
            }
        }
    }

    CloseHandle(h);
    return sig;
}

std::wstring MakeEditSessionKey(const RemoteProfile& prof, const std::wstring& remote_path) {
    return RemotePeerKey(prof) + L"|" + NormalizeRemotePath(remote_path);
}

std::wstring ParentRemoteDir(const std::wstring& remote_path) {
    const std::wstring norm = NormalizeRemotePath(remote_path);
    if (norm == L"/") return L"/";
    const size_t pos = norm.find_last_of(L'/');
    return (pos == std::wstring::npos || pos == 0) ? L"/" : norm.substr(0, pos);
}

std::wstring LeafRemoteName(const std::wstring& remote_path) {
    const std::wstring norm = NormalizeRemotePath(remote_path);
    if (norm == L"/") return {};
    const size_t pos = norm.find_last_of(L'/');
    return (pos == std::wstring::npos) ? norm : norm.substr(pos + 1);
}

bool IsHex16BucketName(const std::wstring& leaf) noexcept {
    if (leaf.size() != 16) return false;
    for (wchar_t ch : leaf) {
        const bool ok = (ch >= L'0' && ch <= L'9') ||
                        (ch >= L'a' && ch <= L'f') ||
                        (ch >= L'A' && ch <= L'F');
        if (!ok) return false;
    }
    return true;
}

std::wstring ResolveWatchDirForLocalFile(const std::wstring& local_path) {
    const std::wstring parent = core::NormalizeDirectoryPath(core::ParentDirectoryPath(local_path));
    if (parent.empty()) return {};
    const size_t sep = parent.find_last_of(L"\\/");
    if (sep != std::wstring::npos && sep + 1 < parent.size()) {
        const std::wstring bucket = parent.substr(sep + 1);
        if (IsHex16BucketName(bucket)) {
            const std::wstring grand = core::NormalizeDirectoryPath(parent.substr(0, sep));
            if (!grand.empty()) return grand;
        }
    }
    return parent;
}

std::wstring MakeUploadSnapshotTempPath() {
    wchar_t tmp[MAX_PATH]{};
    const DWORD n = GetTempPathW(MAX_PATH, tmp);
    std::wstring dir = (n > 0 && n < MAX_PATH) ? std::wstring(tmp) : L".\\";
    if (!dir.empty() && dir.back() != L'\\' && dir.back() != L'/') dir.push_back(L'\\');
    dir += L"BlinkEditUpload";
    CreateDirectoryW(dir.c_str(), nullptr);

    static std::atomic<uint32_t> s_seq{1};
    std::random_device rd;
    wchar_t leaf[64]{};
    swprintf_s(leaf, L"\\up_%08x_%08x.tmp", rd(), s_seq.fetch_add(1, std::memory_order_relaxed));
    return dir + leaf;
}

bool CreateVerifiedUploadSnapshot(const std::wstring& src_path,
                                  const LocalFileSignature& expected_sig,
                                  std::wstring& out_snap_path) {
    out_snap_path.clear();
    const std::wstring snap = MakeUploadSnapshotTempPath();

    HANDLE hIn = CreateFileW(src_path.c_str(), GENERIC_READ,
                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                             nullptr, OPEN_EXISTING,
                             FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (hIn == INVALID_HANDLE_VALUE) return false;

    HANDLE hOut = CreateFileW(snap.c_str(), GENERIC_WRITE, 0, nullptr,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, nullptr);
    if (hOut == INVALID_HANDLE_VALUE) {
        CloseHandle(hIn);
        return false;
    }

    std::vector<uint8_t> buf(65536);
    uint64_t copied = 0;
    uint64_t fnv = 14695981039346656037ULL;
    bool copy_ok = true;
    for (;;) {
        DWORD got = 0;
        if (!ReadFile(hIn, buf.data(), static_cast<DWORD>(buf.size()), &got, nullptr)) {
            copy_ok = false;
            break;
        }
        if (got == 0) break;
        if (copied + got <= kInlineHashMaxBytes) {
            for (DWORD i = 0; i < got; ++i) {
                fnv ^= static_cast<uint64_t>(buf[i]);
                fnv *= 1099511628211ULL;
            }
        }
        DWORD written = 0;
        if (!WriteFile(hOut, buf.data(), got, &written, nullptr) || written != got) {
            copy_ok = false;
            break;
        }
        copied += got;
    }

    FlushFileBuffers(hOut);
    CloseHandle(hOut);
    CloseHandle(hIn);

    if (!copy_ok || copied != expected_sig.size_bytes) {
        DeleteFileW(snap.c_str());
        return false;
    }
    if (expected_sig.has_content_hash && copied <= kInlineHashMaxBytes && fnv != expected_sig.content_hash) {
        DeleteFileW(snap.c_str());
        return false;
    }

    bool after_locked = false;
    const LocalFileSignature after_sig = ProbeLocalFileSignature(src_path, copied <= kInlineHashMaxBytes, after_locked);
    if (!after_sig.exists ||
        after_sig.size_bytes != expected_sig.size_bytes ||
        after_sig.write_ft != expected_sig.write_ft ||
        (expected_sig.file_index != 0 && after_sig.file_index != 0 && after_sig.file_index != expected_sig.file_index) ||
        (expected_sig.has_content_hash && after_sig.has_content_hash && after_sig.content_hash != expected_sig.content_hash)) {
        DeleteFileW(snap.c_str());
        return false;
    }

    out_snap_path = snap;
    return true;
}

class SubtreeDirWatcher final {
public:
    SubtreeDirWatcher() = default;
    ~SubtreeDirWatcher() { Stop(); }

    SubtreeDirWatcher(const SubtreeDirWatcher&) = delete;
    SubtreeDirWatcher& operator=(const SubtreeDirWatcher&) = delete;

    bool Start(const std::wstring& dir_path, std::function<void()> on_event) {
        Stop();
        if (dir_path.empty() || !on_event) return false;
        auto st = std::make_shared<State>();
        st->stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!st->stop_event) return false;
        state_ = st;

        std::thread([st, dir_path, cb = std::move(on_event)]() {
            auto signal_ready = [&](bool ok) {
                std::lock_guard<std::mutex> lk(st->mu);
                if (!st->ready) {
                    st->ready = true;
                    st->armed = ok;
                    st->ready_cv.notify_all();
                }
            };
            HANDLE hdir = CreateFileW(
                dir_path.c_str(),
                FILE_LIST_DIRECTORY,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                nullptr,
                OPEN_EXISTING,
                FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED,
                nullptr);
            if (hdir == INVALID_HANDLE_VALUE) {
                {
                    std::lock_guard<std::mutex> lk(st->mu);
                    if (st->stop_event) { CloseHandle(st->stop_event); st->stop_event = nullptr; }
                }
                signal_ready(false);
                return;
            }
            {
                std::lock_guard<std::mutex> lk(st->mu);
                st->dir_handle = hdir;
                if (st->stop.load(std::memory_order_acquire)) {
                    CloseHandle(hdir);
                    st->dir_handle = INVALID_HANDLE_VALUE;
                    if (st->stop_event) { CloseHandle(st->stop_event); st->stop_event = nullptr; }
                    st->ready = true;
                    st->armed = false;
                    st->ready_cv.notify_all();
                    return;
                }
            }

            HANDLE hevt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            if (hevt) {
                alignas(DWORD) std::vector<uint8_t> buf(16384);
                constexpr DWORD kFilter =
                    FILE_NOTIFY_CHANGE_FILE_NAME |
                    FILE_NOTIFY_CHANGE_DIR_NAME |
                    FILE_NOTIFY_CHANGE_SIZE |
                    FILE_NOTIFY_CHANGE_LAST_WRITE |
                    FILE_NOTIFY_CHANGE_ATTRIBUTES;
                HANDLE waits[2] = {st->stop_event, hevt};
                while (!st->stop.load(std::memory_order_acquire)) {
                    ResetEvent(hevt);
                    OVERLAPPED ov{};
                    ov.hEvent = hevt;
                    DWORD bytes = 0;
                    if (!ReadDirectoryChangesW(hdir, buf.data(), static_cast<DWORD>(buf.size()),
                                               TRUE, kFilter, &bytes, &ov, nullptr)) {
                        signal_ready(false);
                        break;
                    }
                    signal_ready(true);
                    const DWORD wr = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
                    if (wr != WAIT_OBJECT_0 + 1 || st->stop.load(std::memory_order_acquire)) {
                        CancelIoEx(hdir, &ov);
                        DWORD dummy = 0;
                        GetOverlappedResult(hdir, &ov, &dummy, TRUE);
                        break;
                    }
                    DWORD transferred = 0;
                    if (!GetOverlappedResult(hdir, &ov, &transferred, FALSE)) break;
                    if (!st->stop.load(std::memory_order_acquire)) cb();
                }
                CloseHandle(hevt);
            } else {
                signal_ready(false);
            }

            std::lock_guard<std::mutex> lk(st->mu);
            if (st->dir_handle != INVALID_HANDLE_VALUE) {
                CloseHandle(st->dir_handle);
                st->dir_handle = INVALID_HANDLE_VALUE;
            }
            if (st->stop_event) {
                CloseHandle(st->stop_event);
                st->stop_event = nullptr;
            }
            if (!st->ready) {
                st->ready = true;
                st->ready_cv.notify_all();
            }
        }).detach();

        std::unique_lock<std::mutex> lk(st->mu);
        st->ready_cv.wait_for(lk, std::chrono::milliseconds(500), [&]() { return st->ready; });
        return st->armed;
    }

    void Stop() {
        if (!state_) return;
        auto st = std::move(state_);
        st->stop.store(true, std::memory_order_release);
        std::lock_guard<std::mutex> lk(st->mu);
        if (st->stop_event) SetEvent(st->stop_event);
        if (st->dir_handle != INVALID_HANDLE_VALUE) CancelIoEx(st->dir_handle, nullptr);
    }

private:
    struct State {
        std::atomic<bool> stop{false};
        std::mutex mu;
        std::condition_variable ready_cv;
        bool ready = false;
        bool armed = false;
        HANDLE dir_handle = INVALID_HANDLE_VALUE;
        HANDLE stop_event = nullptr;
    };
    std::shared_ptr<State> state_;
};

struct WatchedRemoteSession {
    uint64_t generation = 0;
    int remote_idx = -1;
    RemoteProfile profile;
    std::wstring remote_path;
    std::wstring file_name;
    std::wstring local_path;
    std::wstring local_path_lower;
    std::wstring watch_root_dir;
    std::wstring watch_root_lower;
    uint32_t settle_ms = 220;

    LocalFileSignature synced_sig;
    LocalFileSignature observed_sig;
    uint64_t observed_since_ms = 0;
    bool observed_write_locked = false;

    bool upload_in_flight = false;
    int retry_count = 0;
    uint64_t next_retry_ms = 0;
    bool has_failed_sig = false;
    LocalFileSignature last_failed_sig;
};

struct ReadyUploadJob {
    std::wstring session_key;
    uint64_t session_gen = 0;
    int remote_idx = -1;
    RemoteProfile profile;
    std::wstring remote_path;
    std::wstring file_name;
    std::wstring local_path;
    LocalFileSignature target_sig;
};

std::mutex g_cb_mu;
RemoteEditSyncCallback g_sync_cb;

std::mutex g_sync_mu;
std::condition_variable g_wake_cv;
std::unordered_map<std::wstring, WatchedRemoteSession> g_sessions;
std::unordered_map<std::wstring, std::unique_ptr<SubtreeDirWatcher>> g_dir_watchers;
std::thread g_worker_thread;
bool g_worker_started = false;
bool g_stop_worker = false;
bool g_wake_flag = false;
uint64_t g_next_session_gen = 1;

void EmitSyncEvent(const RemoteEditSyncEvent& ev) {
    RemoteEditSyncCallback cb;
    {
        std::lock_guard<std::mutex> lk(g_cb_mu);
        cb = g_sync_cb;
    }
    if (cb) cb(ev);
}

void ReconcileDirWatchersLocked() {
    std::unordered_map<std::wstring, std::wstring> needed; // lower -> original
    for (const auto& [k, s] : g_sessions) {
        if (!s.watch_root_lower.empty() && needed.size() < 16) {
            needed.emplace(s.watch_root_lower, s.watch_root_dir);
        }
    }
    for (auto it = g_dir_watchers.begin(); it != g_dir_watchers.end(); ) {
        if (needed.find(it->first) == needed.end()) {
            it = g_dir_watchers.erase(it);
        } else {
            ++it;
        }
    }
    for (const auto& [low, dir] : needed) {
        if (g_dir_watchers.find(low) != g_dir_watchers.end()) continue;
        auto w = std::make_unique<SubtreeDirWatcher>();
        if (w->Start(dir, []() {
                {
                    std::lock_guard<std::mutex> lk(g_sync_mu);
                    g_wake_flag = true;
                }
                g_wake_cv.notify_all();
            })) {
            g_dir_watchers.emplace(low, std::move(w));
        }
    }
}

size_t RunSyncSweepPass(bool force_immediate) {
    const uint64_t now_ms = GetTickCount64();
    std::vector<ReadyUploadJob> jobs;

    struct ProbeTarget {
        std::wstring key;
        uint64_t gen = 0;
        std::wstring local_path;
        uint32_t settle_ms = 220;
        LocalFileSignature synced_sig;
    };
    std::vector<ProbeTarget> probes;
    {
        std::lock_guard<std::mutex> lk(g_sync_mu);
        probes.reserve(g_sessions.size());
        for (const auto& [k, s] : g_sessions) {
            if (s.upload_in_flight) continue;
            probes.push_back({k, s.generation, s.local_path, s.settle_ms, s.synced_sig});
        }
    }

    if (probes.empty()) return 0;

    struct ProbeOutcome {
        std::wstring key;
        uint64_t gen = 0;
        LocalFileSignature sig;
        bool write_locked = false;
    };
    std::vector<ProbeOutcome> outcomes;
    outcomes.reserve(probes.size());
    for (const auto& p : probes) {
        bool locked = false;
        LocalFileSignature sig = ProbeLocalFileSignature(p.local_path, true, locked, false);
        if (!force_immediate && sig.exists) {
            bool meta_only_dummy = false;
            if (HasContentOrMetaChangedFromSynced(sig, p.synced_sig, meta_only_dummy)) {
                locked = IsFileCurrentlyWriteLocked(p.local_path);
            }
        }
        outcomes.push_back({p.key, p.gen, sig, locked});
    }

    struct MetaRefreshItem {
        RemoteProfile profile;
        std::wstring remote_path;
        std::wstring local_path;
        uint64_t size_bytes = 0;
        uint64_t write_ft = 0;
    };
    std::vector<MetaRefreshItem> meta_refreshes;

    {
        std::lock_guard<std::mutex> lk(g_sync_mu);
        for (const auto& out : outcomes) {
            auto it = g_sessions.find(out.key);
            if (it == g_sessions.end() || it->second.generation != out.gen || it->second.upload_in_flight) {
                continue;
            }
            auto& s = it->second;
            if (!out.sig.exists) {
                // Transient gap during atomic save (DeleteFile + MoveFile); keep watching!
                continue;
            }

            bool metadata_only_same_bytes = false;
            const bool changed = HasContentOrMetaChangedFromSynced(out.sig, s.synced_sig, metadata_only_same_bytes);
            if (!changed) {
                if (metadata_only_same_bytes) {
                    // Editor re-saved identical bytes (touching mtime/MFT index only): refresh local saved record
                    // outside g_sync_mu without burning network bandwidth!
                    s.synced_sig = out.sig;
                    s.observed_sig = out.sig;
                    s.observed_since_ms = now_ms;
                    s.has_failed_sig = false;
                    s.retry_count = 0;
                    meta_refreshes.push_back({s.profile, s.remote_path, s.local_path,
                                              out.sig.size_bytes, out.sig.write_ft});
                } else {
                    s.observed_sig = out.sig;
                    s.observed_since_ms = now_ms;
                }
                continue;
            }

            if (!IsSameObservedState(out.sig, s.observed_sig)) {
                s.observed_sig = out.sig;
                s.observed_since_ms = now_ms;
                s.observed_write_locked = out.write_locked;
                if (s.has_failed_sig && !IsSameObservedState(out.sig, s.last_failed_sig)) {
                    s.has_failed_sig = false;
                    s.retry_count = 0;
                    s.next_retry_ms = 0;
                }
            } else if (s.observed_write_locked && !out.write_locked) {
                // Writer just closed its handle: restart normal settle window cleanly from unlock instant
                s.observed_write_locked = false;
                s.observed_since_ms = now_ms;
            }

            if (!force_immediate) {
                if (s.has_failed_sig && IsSameObservedState(out.sig, s.last_failed_sig)) {
                    continue;
                }
                if (s.next_retry_ms > now_ms) {
                    continue;
                }
                const uint64_t required_settle = out.write_locked
                    ? static_cast<uint64_t>(std::max<uint32_t>(s.settle_ms * 2u, 480u))
                    : static_cast<uint64_t>(s.settle_ms);
                if (now_ms < s.observed_since_ms || (now_ms - s.observed_since_ms) < required_settle) {
                    continue;
                }
            }

            s.upload_in_flight = true;
            jobs.push_back({
                out.key,
                s.generation,
                s.remote_idx,
                s.profile,
                s.remote_path,
                s.file_name,
                s.local_path,
                out.sig
            });
        }
    }

    for (const auto& mr : meta_refreshes) {
        RegisterSavedRemoteFileSnapshot(mr.profile, mr.remote_path,
                                        mr.size_bytes, 0,
                                        mr.local_path, mr.size_bytes, mr.write_ft);
    }

    size_t uploaded_ok_count = 0;
    for (const auto& job : jobs) {
        std::wstring snap_path;
        LocalFileSignature snap_sig = job.target_sig;
        bool snap_ok = CreateVerifiedUploadSnapshot(job.local_path, snap_sig, snap_path);
        if (!snap_ok && force_immediate) {
            Sleep(20);
            bool relocked = false;
            snap_sig = ProbeLocalFileSignature(job.local_path, true, relocked);
            if (snap_sig.exists) {
                snap_ok = CreateVerifiedUploadSnapshot(job.local_path, snap_sig, snap_path);
            }
        }
        if (!snap_ok) {
            // File changed mid-snapshot; clear upload_in_flight so the next settle beat picks up the newer save.
            std::lock_guard<std::mutex> lk(g_sync_mu);
            for (auto& [k, s] : g_sessions) {
                if (s.generation == job.session_gen) {
                    s.upload_in_flight = false;
                    break;
                }
            }
            continue;
        }

        // Check current remote_path in case user renamed the remote item inside Blink right before upload
        RemoteProfile eff_prof = job.profile;
        std::wstring eff_rpath = job.remote_path;
        std::wstring eff_fname = job.file_name;
        int eff_ridx = job.remote_idx;
        bool still_watched = false;
        {
            std::lock_guard<std::mutex> lk(g_sync_mu);
            for (const auto& [k, s] : g_sessions) {
                if (s.generation == job.session_gen) {
                    eff_prof = s.profile;
                    eff_rpath = s.remote_path;
                    eff_fname = s.file_name;
                    eff_ridx = s.remote_idx;
                    still_watched = true;
                    break;
                }
            }
        }

        if (!still_watched) {
            DeleteFileW(snap_path.c_str());
            continue;
        }

        RemoteOpResult up = RemoteUpload(eff_prof, snap_path, eff_rpath);
        if (!up.ok && !up.auth_failed) {
            Sleep(35);
            up = RemoteUpload(eff_prof, snap_path, eff_rpath);
        }
        DeleteFileW(snap_path.c_str());

        bool emit_event = false;
        RemoteEditSyncEvent ev;
        {
            std::lock_guard<std::mutex> lk(g_sync_mu);
            WatchedRemoteSession* sess = nullptr;
            for (auto& [k, s] : g_sessions) {
                if (s.generation == job.session_gen) {
                    sess = &s;
                    break;
                }
            }
            if (sess) {
                sess->upload_in_flight = false;
                if (up.ok) {
                    sess->synced_sig = snap_sig;
                    sess->observed_sig = snap_sig;
                    sess->retry_count = 0;
                    sess->next_retry_ms = 0;
                    sess->has_failed_sig = false;

                    eff_prof = sess->profile;
                    eff_rpath = sess->remote_path;
                    eff_fname = sess->file_name;
                    eff_ridx = sess->remote_idx;
                    emit_event = true;
                } else if (!force_immediate && !up.auth_failed && sess->retry_count < 2) {
                    sess->retry_count += 1;
                    sess->next_retry_ms = GetTickCount64() + static_cast<uint64_t>(sess->retry_count) * 1200ULL;
                } else {
                    sess->has_failed_sig = true;
                    sess->last_failed_sig = job.target_sig;
                    sess->retry_count = 0;
                    sess->next_retry_ms = 0;
                    emit_event = true;
                }
            }
        }

        if (up.ok && emit_event) {
            ++uploaded_ok_count;
            RegisterSavedRemoteFileSnapshot(eff_prof, eff_rpath,
                                            snap_sig.size_bytes, 0,
                                            job.local_path,
                                            snap_sig.size_bytes,
                                            snap_sig.write_ft);
            RemoveCachedRemoteDir(eff_prof, ParentRemoteDir(eff_rpath));
            core::LogLine(L"REMOTE_SYNC", L"Auto-synced edited local file back to remote: " + eff_rpath +
                          L" (" + std::to_wstring(snap_sig.size_bytes) + L" B)");

            ev.remote_idx = eff_ridx;
            ev.profile = eff_prof;
            ev.remote_path = eff_rpath;
            ev.file_name = eff_fname;
            ev.local_path = job.local_path;
            ev.synced_size_bytes = snap_sig.size_bytes;
            ev.synced_modified_ft = snap_sig.write_ft;
            ev.ok = true;
            EmitSyncEvent(ev);
        } else if (!up.ok && emit_event) {
            core::LogLine(L"REMOTE_SYNC", L"Failed to sync edited local file to remote: " + eff_rpath +
                          L" err=" + up.message);
            ev.remote_idx = eff_ridx;
            ev.profile = eff_prof;
            ev.remote_path = eff_rpath;
            ev.file_name = eff_fname;
            ev.local_path = job.local_path;
            ev.ok = false;
            ev.auth_failed = up.auth_failed;
            ev.error_message = up.message.empty() ? L"远端文件修改回写失败" : up.message;
            EmitSyncEvent(ev);
        }
    }

    return uploaded_ok_count;
}

void WorkerLoop() {
    for (;;) {
        {
            std::unique_lock<std::mutex> lk(g_sync_mu);
            if (g_stop_worker) break;
            if (g_sessions.empty()) {
                g_wake_cv.wait(lk, [] { return g_stop_worker || !g_sessions.empty(); });
            } else if (!g_wake_flag) {
                g_wake_cv.wait_for(lk, std::chrono::milliseconds(100), [] {
                    return g_stop_worker || g_wake_flag;
                });
            }
            if (g_stop_worker) break;
            g_wake_flag = false;
        }
        RunSyncSweepPass(false);
    }
}

void EnsureWorkerStartedLocked() {
    if (g_worker_started) return;
    g_stop_worker = false;
    g_worker_started = true;
    g_worker_thread = std::thread(WorkerLoop);
}

} // namespace

void SetRemoteEditSyncCallback(RemoteEditSyncCallback cb) {
    std::lock_guard<std::mutex> lk(g_cb_mu);
    g_sync_cb = std::move(cb);
}

void NotifyRemoteEditSyncedExternal(const RemoteEditSyncEvent& ev) {
    EmitSyncEvent(ev);
}

void WatchOpenedRemoteFile(int remote_idx, const RemoteProfile& prof,
                           const std::wstring& remote_path,
                           const std::wstring& file_name,
                           const std::wstring& local_path,
                           uint32_t settle_ms) {
    if (local_path.empty() || remote_path.empty()) return;

    bool locked = false;
    const LocalFileSignature init_sig = ProbeLocalFileSignature(local_path, true, locked);
    if (!init_sig.exists) return;

    const std::wstring norm_rp = NormalizeRemotePath(remote_path);
    const std::wstring key = MakeEditSessionKey(prof, norm_rp);
    const std::wstring watch_root = ResolveWatchDirForLocalFile(local_path);
    const uint64_t now_ms = GetTickCount64();

    {
        std::lock_guard<std::mutex> lk(g_sync_mu);
        auto it = g_sessions.find(key);
        if (it != g_sessions.end() &&
            core::ToLowerFast(it->second.local_path) == core::ToLowerFast(local_path)) {
            it->second.remote_idx = remote_idx;
            it->second.profile = prof;
            it->second.file_name = file_name.empty() ? LeafRemoteName(norm_rp) : file_name;
            it->second.settle_ms = std::clamp<uint32_t>(settle_ms, 30u, 5000u);
            it->second.has_failed_sig = false;
            it->second.retry_count = 0;
            it->second.next_retry_ms = 0;
            g_wake_flag = true;
        } else {
            WatchedRemoteSession s;
            s.generation = g_next_session_gen++;
            s.remote_idx = remote_idx;
            s.profile = prof;
            s.remote_path = norm_rp;
            s.file_name = file_name.empty() ? LeafRemoteName(norm_rp) : file_name;
            s.local_path = local_path;
            s.local_path_lower = core::ToLowerFast(local_path);
            s.watch_root_dir = watch_root;
            s.watch_root_lower = core::ToLowerFast(watch_root);
            s.settle_ms = std::clamp<uint32_t>(settle_ms, 30u, 5000u);
            s.synced_sig = init_sig;
            s.observed_sig = init_sig;
            s.observed_since_ms = now_ms;
            g_sessions[key] = std::move(s);
            ReconcileDirWatchersLocked();
        }
        EnsureWorkerStartedLocked();
    }
    g_wake_cv.notify_all();
}

bool TryGetActiveWatchedRemoteEditPath(const RemoteProfile& prof,
                                       const std::wstring& remote_path,
                                       std::wstring& out_local_path) {
    out_local_path.clear();
    const std::wstring key = MakeEditSessionKey(prof, remote_path);
    std::wstring candidate;
    {
        std::lock_guard<std::mutex> lk(g_sync_mu);
        auto it = g_sessions.find(key);
        if (it == g_sessions.end()) return false;
        candidate = it->second.local_path;
    }
    const DWORD attr = GetFileAttributesW(candidate.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        std::lock_guard<std::mutex> lk(g_sync_mu);
        g_sessions.erase(key);
        ReconcileDirWatchersLocked();
        return false;
    }
    out_local_path = std::move(candidate);
    return true;
}

bool IsActivelyWatchedRemoteEditFile(const std::wstring& local_path) {
    if (local_path.empty()) return false;
    const std::wstring low = core::ToLowerFast(local_path);
    std::lock_guard<std::mutex> lk(g_sync_mu);
    for (const auto& [k, s] : g_sessions) {
        if (s.local_path_lower == low) return true;
    }
    return false;
}

void NotifyWatchedRemoteFileRenamed(const RemoteProfile& prof,
                                    const std::wstring& old_remote_path,
                                    const std::wstring& new_remote_path) {
    const std::wstring old_norm = NormalizeRemotePath(old_remote_path);
    const std::wstring new_norm = NormalizeRemotePath(new_remote_path);
    if (old_norm == new_norm) return;

    const std::wstring old_key = MakeEditSessionKey(prof, old_norm);
    const std::wstring old_dir_prefix = old_key + L"/";

    std::lock_guard<std::mutex> lk(g_sync_mu);
    std::vector<std::pair<std::wstring, WatchedRemoteSession>> moved;
    for (auto it = g_sessions.begin(); it != g_sessions.end(); ) {
        if (it->first == old_key) {
            auto s = std::move(it->second);
            s.remote_path = new_norm;
            s.file_name = LeafRemoteName(new_norm);
            moved.emplace_back(MakeEditSessionKey(prof, new_norm), std::move(s));
            it = g_sessions.erase(it);
        } else if (it->first.starts_with(old_dir_prefix)) {
            auto s = std::move(it->second);
            const std::wstring suffix = (s.remote_path.size() >= old_norm.size())
                ? s.remote_path.substr(old_norm.size())
                : std::wstring{};
            s.remote_path = NormalizeRemotePath((new_norm == L"/" ? L"" : new_norm) + suffix);
            s.file_name = LeafRemoteName(s.remote_path);
            moved.emplace_back(MakeEditSessionKey(prof, s.remote_path), std::move(s));
            it = g_sessions.erase(it);
        } else {
            ++it;
        }
    }
    for (auto& kv : moved) {
        g_sessions[std::move(kv.first)] = std::move(kv.second);
    }
}

void UnwatchRemoteFile(const RemoteProfile& prof, const std::wstring& remote_path) {
    const std::wstring prefix = MakeEditSessionKey(prof, remote_path);
    const std::wstring dir_prefix = prefix + L"/";

    std::lock_guard<std::mutex> lk(g_sync_mu);
    bool changed = false;
    for (auto it = g_sessions.begin(); it != g_sessions.end(); ) {
        if (it->first == prefix || it->first.starts_with(dir_prefix)) {
            it = g_sessions.erase(it);
            changed = true;
        } else {
            ++it;
        }
    }
    if (changed) ReconcileDirWatchersLocked();
}

void ClearWatchedRemoteEditsForProfile(const RemoteProfile& prof) {
    const std::wstring peer_prefix = RemotePeerKey(prof) + L"|";
    std::lock_guard<std::mutex> lk(g_sync_mu);
    bool changed = false;
    for (auto it = g_sessions.begin(); it != g_sessions.end(); ) {
        if (it->first.starts_with(peer_prefix)) {
            it = g_sessions.erase(it);
            changed = true;
        } else {
            ++it;
        }
    }
    if (changed) ReconcileDirWatchersLocked();
}

void MigrateWatchedRemoteEditsProfile(const RemoteProfile& old_prof,
                                      const RemoteProfile& new_prof,
                                      int new_remote_idx) {
    const std::wstring old_prefix = RemotePeerKey(old_prof) + L"|";
    std::lock_guard<std::mutex> lk(g_sync_mu);
    std::vector<std::pair<std::wstring, WatchedRemoteSession>> migrated;
    for (auto it = g_sessions.begin(); it != g_sessions.end(); ) {
        if (it->first.starts_with(old_prefix)) {
            auto s = std::move(it->second);
            s.profile = new_prof;
            if (new_remote_idx >= 0) s.remote_idx = new_remote_idx;
            migrated.emplace_back(MakeEditSessionKey(new_prof, s.remote_path), std::move(s));
            it = g_sessions.erase(it);
        } else {
            ++it;
        }
    }
    for (auto& kv : migrated) {
        g_sessions[std::move(kv.first)] = std::move(kv.second);
    }
}

void TriggerImmediateRemoteEditSync() {
    {
        std::lock_guard<std::mutex> lk(g_sync_mu);
        for (auto& [k, s] : g_sessions) {
            s.has_failed_sig = false;
            s.retry_count = 0;
            s.next_retry_ms = 0;
        }
        g_wake_flag = true;
    }
    g_wake_cv.notify_all();
}

size_t FlushAllDirtyRemoteEditsSync() {
    // Wait briefly if background worker already has an upload in flight
    for (int i = 0; i < 40; ++i) {
        bool any_busy = false;
        {
            std::lock_guard<std::mutex> lk(g_sync_mu);
            for (const auto& [k, s] : g_sessions) {
                if (s.upload_in_flight) { any_busy = true; break; }
            }
        }
        if (!any_busy) break;
        Sleep(25);
    }
    return RunSyncSweepPass(true);
}

void ShutdownRemoteEditSync(bool flush_dirty) {
    std::thread worker;
    {
        std::lock_guard<std::mutex> lk(g_sync_mu);
        g_dir_watchers.clear();
        if (g_worker_started) {
            g_stop_worker = true;
            worker = std::move(g_worker_thread);
            g_worker_started = false;
        }
    }
    g_wake_cv.notify_all();
    if (worker.joinable()) {
        worker.join();
    }
    if (flush_dirty) {
        RunSyncSweepPass(true);
    }
    {
        std::lock_guard<std::mutex> lk(g_sync_mu);
        g_sessions.clear();
        g_dir_watchers.clear();
        g_stop_worker = false;
        g_wake_flag = false;
    }
}

} // namespace blink::remote

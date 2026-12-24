#include "Blink/Core/FileBrowser.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <shlobj.h>
#include <thread>
#include <windows.h>

namespace blink::core {

namespace {

constexpr DWORD kCloudOfflineAttrs =
    FILE_ATTRIBUTE_OFFLINE | FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS | FILE_ATTRIBUTE_RECALL_ON_OPEN;

std::wstring KnownFolderPath(REFKNOWNFOLDERID id) {
    PWSTR raw = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &raw)) && raw) {
        std::wstring result(raw);
        CoTaskMemFree(raw);
        return result;
    }
    return {};
}

std::wstring DriveTypeLabel(UINT t) {
    switch (t) {
        case DRIVE_FIXED: return L"本地磁盘";
        case DRIVE_REMOVABLE: return L"可移动设备";
        case DRIVE_REMOTE: return L"网络磁盘";
        case DRIVE_CDROM: return L"光驱 / ISO";
        case DRIVE_RAMDISK: return L"内存盘";
        default: return L"存储卷";
    }
}

std::wstring FormatWin32Error(DWORD err) {
    if (err == 0) return {};
    LPWSTR buf = nullptr;
    const DWORD flags = FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
                        FORMAT_MESSAGE_IGNORE_INSERTS;
    const DWORD len = FormatMessageW(flags, nullptr, err, 0, reinterpret_cast<LPWSTR>(&buf), 0, nullptr);
    std::wstring msg;
    if (len > 0 && buf) {
        msg.assign(buf, len);
        while (!msg.empty() && (msg.back() == L'\r' || msg.back() == L'\n')) msg.pop_back();
        LocalFree(buf);
    } else {
        msg = L"Windows 错误码 " + std::to_wstring(err);
    }
    return msg;
}

constexpr wchar_t kCjkFirst = 0x4E00;
constexpr wchar_t kCjkLast  = 0x9FFF;
constexpr size_t  kCjkCount = static_cast<size_t>(kCjkLast - kCjkFirst + 1);

const uint16_t* GetCjkCollationTable() noexcept {
    static uint16_t s_table[kCjkCount]{};
    static std::once_flag s_once;
    std::call_once(s_once, []() {
        for (size_t i = 0; i < kCjkCount; ++i) {
            const wchar_t wc = static_cast<wchar_t>(kCjkFirst + i);
            char gbk[4]{};
            BOOL used_def = FALSE;
            const int n = WideCharToMultiByte(936, WC_NO_BEST_FIT_CHARS, &wc, 1,
                                              gbk, sizeof(gbk), nullptr, &used_def);
            if (n == 2 && !used_def) {
                s_table[i] = static_cast<uint16_t>(
                    (static_cast<uint16_t>(static_cast<uint8_t>(gbk[0])) << 8) |
                    static_cast<uint16_t>(static_cast<uint8_t>(gbk[1])));
            } else {
                s_table[i] = 0;
            }
        }
    });
    return s_table;
}

inline bool IsAsciiDigit(wchar_t c) noexcept {
    return c >= L'0' && c <= L'9';
}

// Deterministic per-character collation weight outside ASCII digit runs.
// Note: Digit runs occupy weight 0x30; no non-digit character ever maps into [0x30..0x39],
// guaranteeing 100% mathematical transitivity (strict total order) across all Unicode strings.
inline uint32_t NonDigitCollationWeight(wchar_t c, const uint16_t* cjk_tbl) noexcept {
    if (c < 0x80) {
        if (c >= L'A' && c <= L'Z') {
            return static_cast<uint32_t>(c - L'A' + L'a');
        }
        return static_cast<uint32_t>(c);
    }
    if (c >= kCjkFirst && c <= kCjkLast) {
        const uint16_t gbk = cjk_tbl[static_cast<size_t>(c - kCjkFirst)];
        if (gbk != 0) {
            // GB2312 Level-1 (0xB0A1..0xD7F9) is already ordered strictly by Pinyin A-Z;
            // Level-2 GBK characters sort deterministically right after Level-1.
            const uint32_t tier = (gbk >= 0xB0A1u && gbk <= 0xD7F9u) ? 0u : 0x10000u;
            return (2u << 24) | tier | static_cast<uint32_t>(gbk);
        }
        return (2u << 24) | 0x20000u | static_cast<uint32_t>(c);
    }
    const uint32_t folded = static_cast<uint32_t>(std::towlower(c));
    return ((c < kCjkFirst) ? (1u << 24) : (3u << 24)) | (folded & 0x00FFFFFFu);
}

} // namespace

std::wstring ToLowerFast(const std::wstring& s) {
    std::wstring out = s;
    for (auto& ch : out) {
        if (ch >= L'A' && ch <= L'Z') {
            ch = static_cast<wchar_t>(ch - L'A' + L'a');
        } else if (ch >= 0x80) {
            ch = static_cast<wchar_t>(std::towlower(ch));
        }
    }
    return out;
}

bool ContainsCaseInsensitive(const std::wstring& haystack_lower, const std::wstring& needle_lower) {
    if (needle_lower.empty()) return true;
    return haystack_lower.find(needle_lower) != std::wstring::npos;
}

FileCategory ClassifyExtension(const std::wstring& ext, bool is_dir) {
    if (is_dir) return FileCategory::Folder;
    if (ext.empty()) return FileCategory::Generic;
    if (ext == L"png" || ext == L"jpg" || ext == L"jpeg" || ext == L"webp" || ext == L"gif" ||
        ext == L"bmp" || ext == L"ico" || ext == L"svg" || ext == L"avif" || ext == L"heic" ||
        ext == L"tif" || ext == L"tiff") return FileCategory::Image;
    if (ext == L"mp4" || ext == L"mkv" || ext == L"mov" || ext == L"avi" || ext == L"webm" ||
        ext == L"wmv" || ext == L"flv" || ext == L"m4v") return FileCategory::Video;
    if (ext == L"mp3" || ext == L"flac" || ext == L"wav" || ext == L"ogg" || ext == L"m4a" ||
        ext == L"aac" || ext == L"opus") return FileCategory::Audio;
    if (ext == L"zip" || ext == L"7z" || ext == L"rar" || ext == L"tar" || ext == L"gz" ||
        ext == L"bz2" || ext == L"xz" || ext == L"zst" || ext == L"iso") return FileCategory::Archive;
    if (ext == L"pdf" || ext == L"doc" || ext == L"docx" || ext == L"xls" || ext == L"xlsx" ||
        ext == L"ppt" || ext == L"pptx" || ext == L"epub") return FileCategory::Document;
    if (ext == L"exe" || ext == L"msi" || ext == L"bat" || ext == L"cmd" || ext == L"ps1" ||
        ext == L"dll" || ext == L"lnk" || ext == L"apk") return FileCategory::Executable;
    if (ext == L"txt" || ext == L"md" || ext == L"json" || ext == L"yaml" || ext == L"yml" ||
        ext == L"xml" || ext == L"ini" || ext == L"toml" || ext == L"csv" || ext == L"log" ||
        ext == L"c" || ext == L"h" || ext == L"cpp" || ext == L"hpp" || ext == L"cc" ||
        ext == L"py" || ext == L"js" || ext == L"ts" || ext == L"tsx" || ext == L"jsx" ||
        ext == L"rs" || ext == L"go" || ext == L"java" || ext == L"cs" || ext == L"html" ||
        ext == L"css" || ext == L"sql" || ext == L"sh" || ext == L"cmake") return FileCategory::TextCode;
    return FileCategory::Generic;
}

bool IsRecycleBinPath(const std::wstring& raw_path) {
    std::wstring p = raw_path;
    while (!p.empty() && (p.front() == L' ' || p.front() == L'"')) p.erase(p.begin());
    while (!p.empty() && (p.back() == L' ' || p.back() == L'"' || p.back() == L'\\' || p.back() == L'/')) p.pop_back();
    if (p.empty()) return false;
    const std::wstring low = ToLowerFast(p);
    return low == L"shell:recyclebinfolder" ||
           low == L"blink://recycle-bin" ||
           low == L"回收站" ||
           low == L"recyclebin" ||
           low == L"::{645ff040-5081-101b-9f08-00aa002f954e}";
}

std::wstring NormalizeDirectoryPath(const std::wstring& raw) {
    std::wstring p = raw;
    while (!p.empty() && (p.front() == L' ' || p.front() == L'"')) p.erase(p.begin());
    while (!p.empty() && (p.back() == L' ' || p.back() == L'"')) p.pop_back();
    if (p.empty()) return {};
    if (IsRecycleBinPath(p)) return kRecycleBinVirtualPath;

    for (auto& ch : p) {
        if (ch == L'/') ch = L'\\';
    }
    // Keep drive root trailing slash (e.g. "C:" -> "C:\")
    if (p.size() == 2 && p[1] == L':') {
        p.push_back(L'\\');
        return p;
    }
    // Trim redundant trailing backslashes except root ("C:\" or "\\server\share")
    while (p.size() > 3 && p.back() == L'\\') {
        p.pop_back();
    }
    return p;
}

std::wstring ExpandLocalShortPath(const std::wstring& raw_path) {
    std::wstring norm = NormalizeDirectoryPath(raw_path);
    if (!norm.empty() && norm.find(L'~') != std::wstring::npos && !IsPotentiallySlowOrVirtualPath(norm)) {
        wchar_t buf[MAX_PATH * 4]{};
        const DWORD len = GetLongPathNameW(norm.c_str(), buf, static_cast<DWORD>(std::size(buf)));
        if (len > 0 && len < std::size(buf)) {
            norm = NormalizeDirectoryPath(std::wstring(buf, len));
        }
    }
    return norm;
}

std::wstring ParentDirectoryPath(const std::wstring& dir_path) {
    const std::wstring p = NormalizeDirectoryPath(dir_path);
    if (p.empty() || IsRecycleBinPath(p)) return {};
    // Drive root like "C:\" -> go to Home ("")
    if (p.size() == 3 && p[1] == L':' && p[2] == L'\\') return {};
    const size_t slash = p.find_last_of(L'\\');
    if (slash == std::wstring::npos) return {};
    // UNC root like "\\server\share"
    if (p.starts_with(L"\\\\")) {
        const size_t first_sep = p.find(L'\\', 2);
        if (first_sep == std::wstring::npos || slash <= first_sep) return {};
    }
    if (slash == 2 && p[1] == L':') return p.substr(0, 3);
    return p.substr(0, slash);
}

std::wstring JoinPath(const std::wstring& base, const std::wstring& child) {
    if (base.empty()) return child;
    if (base.back() == L'\\') return base + child;
    return base + L"\\" + child;
}

namespace {

std::wstring TrimCliPathQuotesAndCommas(const std::wstring& raw) {
    std::wstring s = raw;
    while (!s.empty() && (s.front() == L' ' || s.front() == L'\t' || s.front() == L',' || s.front() == L'"')) {
        s.erase(s.begin());
    }
    while (!s.empty() && (s.back() == L' ' || s.back() == L'\t' || s.back() == L'"')) {
        s.pop_back();
    }
    return NormalizeDirectoryPath(s);
}

} // namespace

bool SplitRevealTarget(const std::wstring& raw_target,
                       std::wstring& out_parent_dir,
                       std::wstring& out_leaf_name) {
    out_parent_dir.clear();
    out_leaf_name.clear();
    const std::wstring norm = ExpandLocalShortPath(raw_target);
    if (norm.empty()) return false;

    const std::wstring parent = ParentDirectoryPath(norm);
    if (parent.empty()) {
        // Drive root ("C:\") or UNC share root ("\\server\share"): open root directly
        out_parent_dir = norm;
        return true;
    }
    const size_t slash = norm.find_last_of(L'\\');
    if (slash == std::wstring::npos || slash + 1 >= norm.size()) {
        out_parent_dir = norm;
        return true;
    }
    out_parent_dir = parent;
    out_leaf_name = norm.substr(slash + 1);
    return true;
}

bool TryParseSelectCliArg(const std::vector<std::wstring>& args,
                          size_t& io_index,
                          std::wstring& out_select_path) {
    out_select_path.clear();
    if (io_index >= args.size()) return false;
    const std::wstring& cur = args[io_index];
    const std::wstring low = ToLowerFast(cur);

    // 1. "--select <path>", "-select <path>", "/select <path>"
    if (low == L"--select" || low == L"-select" || low == L"/select") {
        if (io_index + 1 < args.size()) {
            out_select_path = TrimCliPathQuotesAndCommas(args[++io_index]);
            return !out_select_path.empty();
        }
        return false;
    }

    // 2. "--select=<path>" or "-select=<path>"
    if (low.starts_with(L"--select=") || low.starts_with(L"-select=")) {
        const size_t eq = cur.find(L'=');
        out_select_path = TrimCliPathQuotesAndCommas(cur.substr(eq + 1));
        return !out_select_path.empty();
    }

    // 3. Explorer slash-switch forms:
    //    "/select,C:\a\b.txt", "/select, C:\a\b.txt", "/select=C:\a\b.txt",
    //    "/e,/select,C:\a\b.txt", "/n,/e,/select, C:\a\b.txt"
    if (!low.empty() && low.front() == L'/') {
        size_t pos = low.find(L"/select");
        while (pos != std::wstring::npos) {
            const bool valid_boundary = (pos == 0 || low[pos - 1] == L',' || low[pos - 1] == L' ');
            const size_t after = pos + 7;
            if (valid_boundary && (after == cur.size() || cur[after] == L',' || cur[after] == L'=')) {
                if (after < cur.size()) {
                    const std::wstring inline_rem = TrimCliPathQuotesAndCommas(cur.substr(after + 1));
                    if (!inline_rem.empty()) {
                        out_select_path = inline_rem;
                        return true;
                    }
                }
                if (io_index + 1 < args.size()) {
                    out_select_path = TrimCliPathQuotesAndCommas(args[++io_index]);
                    return !out_select_path.empty();
                }
                return false;
            }
            pos = low.find(L"/select", pos + 1);
        }
    }
    return false;
}

bool IsIgnoredExplorerSwitchArg(const std::wstring& arg) {
    if (arg.empty() || arg.front() != L'/') return false;
    std::wstring low = ToLowerFast(arg);
    while (!low.empty() && (low.back() == L',' || low.back() == L' ')) low.pop_back();
    return low == L"/e" || low == L"/n" || low == L"/separate" || low == L"/root";
}

DirectoryListing EnumerateDirectory(const std::wstring& dir_path, bool show_hidden) {
    LARGE_INTEGER t0{}, t1{}, freq{};
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);

    DirectoryListing out;
    out.path = NormalizeDirectoryPath(dir_path);
    if (out.path.empty()) return out;

    // Support long paths (> 260 chars) seamlessly via \\?\ or \\?\UNC\ prefix when needed.
    std::wstring query = JoinPath(out.path, L"*");
    if (query.size() >= MAX_PATH && !query.starts_with(L"\\\\?\\")) {
        if (query.starts_with(L"\\\\")) {
            query = L"\\\\?\\UNC\\" + query.substr(2);
        } else {
            query = L"\\\\?\\" + query;
        }
    }

    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileExW(
        query.c_str(),
        FindExInfoBasic,
        &fd,
        FindExSearchNameMatch,
        nullptr,
        FIND_FIRST_EX_LARGE_FETCH);

    if (h == INVALID_HANDLE_VALUE) {
        out.win32_error = GetLastError();
        if (out.win32_error != ERROR_FILE_NOT_FOUND && out.win32_error != ERROR_NO_MORE_FILES) {
            out.error_message = FormatWin32Error(out.win32_error);
        } else {
            out.win32_error = 0;
        }
    } else {
        out.entries.reserve(256);
        do {
            const wchar_t* n = fd.cFileName;
            if (n[0] == L'.' && (n[1] == L'\0' || (n[1] == L'.' && n[2] == L'\0'))) {
                continue;
            }
            const bool hidden = (fd.dwFileAttributes & FILE_ATTRIBUTE_HIDDEN) != 0;
            if (!show_hidden && hidden) continue;

            FileEntry e;
            e.name = n;
            e.name_lower = ToLowerFast(e.name);
            e.attributes = fd.dwFileAttributes;
            e.is_directory = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            e.is_hidden = hidden;
            e.is_reparse = (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
            e.is_cloud_offline = (fd.dwFileAttributes & kCloudOfflineAttrs) != 0;
            e.size_bytes = e.is_directory
                ? 0ULL
                : ((static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow);
            e.modified_ft = (static_cast<uint64_t>(fd.ftLastWriteTime.dwHighDateTime) << 32) |
                            fd.ftLastWriteTime.dwLowDateTime;
            e.created_ft = (static_cast<uint64_t>(fd.ftCreationTime.dwHighDateTime) << 32) |
                           fd.ftCreationTime.dwLowDateTime;

            if (!e.is_directory) {
                const size_t dot = e.name_lower.find_last_of(L'.');
                if (dot != std::wstring::npos && dot > 0 && dot + 1 < e.name_lower.size()) {
                    e.extension = e.name_lower.substr(dot + 1);
                }
            }
            e.category = ClassifyExtension(e.extension, e.is_directory);
            out.entries.push_back(std::move(e));
        } while (FindNextFileW(h, &fd));

        FindClose(h);
    }

    QueryPerformanceCounter(&t1);
    out.elapsed_ms = static_cast<double>(t1.QuadPart - t0.QuadPart) * 1000.0 /
                     static_cast<double>(freq.QuadPart > 0 ? freq.QuadPart : 1);
    return out;
}

bool IsPotentiallySlowOrVirtualPath(const std::wstring& path) {
    if (path.empty()) return false;
    if (IsRecycleBinPath(path)) return true;
    if (path.starts_with(L"\\\\")) return true;
    if (path.size() < 2 || path[1] != L':') return false;
    wchar_t ch = path[0];
    if (ch >= L'a' && ch <= L'z') ch = static_cast<wchar_t>(ch - L'a' + L'A');
    if (ch < L'A' || ch > L'Z') return false;
    const int idx = ch - L'A';

    struct DriveSlowCacheEntry {
        ULONGLONG ts = 0;
        bool slow = false;
    };
    static std::mutex s_mu;
    static DriveSlowCacheEntry s_cache[26]{};
    const ULONGLONG now = GetTickCount64();
    {
        std::lock_guard<std::mutex> lk(s_mu);
        if (s_cache[idx].ts != 0 && (now - s_cache[idx].ts) < 5000) {
            return s_cache[idx].slow;
        }
    }

    wchar_t root[4] = {ch, L':', L'\\', L'\0'};
    const UINT dtype = GetDriveTypeW(root);
    bool slow = (dtype == DRIVE_REMOTE || dtype == DRIVE_CDROM || dtype == DRIVE_UNKNOWN || dtype == DRIVE_NO_ROOT_DIR);
    if (!slow) {
        wchar_t dev_name[3] = {ch, L':', L'\0'};
        wchar_t target[512]{};
        // Pure kernel object-manager lookup (0 disk/network I/O!):
        // Physical NVMe/SATA/USB partitions resolve to \Device\HarddiskVolume...
        // Third-party FUSE/WinFsp/Dokan/Rclone/RaiDrive/CloudDrive2/SMB resolve to \Device\WinFsp / \Device\Dokan / \Device\Mup / \Device\Volume{...}
        if (QueryDosDeviceW(dev_name, target, static_cast<DWORD>(std::size(target))) > 0) {
            if (_wcsnicmp(target, L"\\Device\\HarddiskVolume", 22) != 0) {
                slow = true;
            }
        }
    }

    {
        std::lock_guard<std::mutex> lk(s_mu);
        s_cache[idx] = {now, slow};
    }
    return slow;
}

std::vector<DriveInfo> EnumerateDrives() {
    std::vector<DriveInfo> result;
    const DWORD mask = GetLogicalDrives();

    struct AsyncProbe {
        size_t idx = 0;
        std::wstring root;
        std::shared_ptr<std::atomic<bool>> done;
        std::shared_ptr<std::wstring> label;
        std::shared_ptr<uint64_t> total;
        std::shared_ptr<uint64_t> free_b;
    };
    std::vector<AsyncProbe> slow_probes;

    for (int i = 0; i < 26; ++i) {
        if ((mask & (1u << i)) == 0) continue;
        wchar_t root[4] = {static_cast<wchar_t>(L'A' + i), L':', L'\\', L'\0'};
        const UINT dtype = GetDriveTypeW(root);
        if (dtype == DRIVE_UNKNOWN || dtype == DRIVE_NO_ROOT_DIR) continue;

        DriveInfo d;
        d.root = root;
        d.drive_type = dtype;
        d.type_text = DriveTypeLabel(dtype);
        d.label = d.type_text;

        if (IsPotentiallySlowOrVirtualPath(d.root)) {
            // Probe slow/virtual/third-party mounted drives asynchronously with a strict 500ms budget
            // so a dead Rclone / CloudDrive2 / RaiDrive / SMB mount NEVER hangs Blink!
            AsyncProbe p;
            p.idx = result.size();
            p.root = d.root;
            p.done = std::make_shared<std::atomic<bool>>(false);
            p.label = std::make_shared<std::wstring>();
            p.total = std::make_shared<uint64_t>(0);
            p.free_b = std::make_shared<uint64_t>(0);
            std::thread([root_s = p.root, done = p.done, lbl = p.label, tot = p.total, fr = p.free_b]() {
                wchar_t vol[MAX_PATH]{};
                if (GetVolumeInformationW(root_s.c_str(), vol, MAX_PATH, nullptr, nullptr, nullptr, nullptr, 0) && vol[0]) {
                    *lbl = vol;
                }
                ULARGE_INTEGER avail{}, total_u{}, free_u{};
                if (GetDiskFreeSpaceExW(root_s.c_str(), &avail, &total_u, &free_u)) {
                    *tot = total_u.QuadPart;
                    *fr = avail.QuadPart;
                }
                done->store(true, std::memory_order_release);
            }).detach();
            slow_probes.push_back(std::move(p));
        } else {
            wchar_t vol[MAX_PATH]{};
            if (GetVolumeInformationW(root, vol, MAX_PATH, nullptr, nullptr, nullptr, nullptr, 0) && vol[0]) {
                d.label = vol;
            }
            ULARGE_INTEGER avail{}, total{}, free_b{};
            if (GetDiskFreeSpaceExW(root, &avail, &total, &free_b)) {
                d.total_bytes = total.QuadPart;
                d.free_bytes = avail.QuadPart;
            }
        }
        result.push_back(std::move(d));
    }

    if (!slow_probes.empty()) {
        const ULONGLONG deadline = GetTickCount64() + 500;
        while (GetTickCount64() < deadline) {
            bool all_done = true;
            for (const auto& p : slow_probes) {
                if (!p.done->load(std::memory_order_acquire)) { all_done = false; break; }
            }
            if (all_done) break;
            Sleep(15);
        }
        for (const auto& p : slow_probes) {
            if (p.done->load(std::memory_order_acquire)) {
                if (!p.label->empty()) result[p.idx].label = *p.label;
                result[p.idx].total_bytes = *p.total;
                result[p.idx].free_bytes = *p.free_b;
            }
        }
    }
    return result;
}

std::vector<KnownPlace> EnumerateKnownPlaces() {
    std::vector<KnownPlace> places;
    places.push_back({L"主页与磁盘", L"", L"⌂"});

    auto try_add = [&](const wchar_t* label, REFKNOWNFOLDERID id, const wchar_t* glyph) {
        const auto p = KnownFolderPath(id);
        if (!p.empty()) places.push_back({label, p, glyph});
    };
    try_add(L"桌面", FOLDERID_Desktop, L"▣");
    try_add(L"下载", FOLDERID_Downloads, L"↓");
    try_add(L"文档", FOLDERID_Documents, L"▤");
    try_add(L"图片", FOLDERID_Pictures, L"◫");
    try_add(L"音乐", FOLDERID_Music, L"♪");
    try_add(L"视频", FOLDERID_Videos, L"▶");

    // Check OneDrive env var if present
    wchar_t od[MAX_PATH]{};
    if (GetEnvironmentVariableW(L"OneDrive", od, MAX_PATH) > 0) {
        places.push_back({L"OneDrive", od, L"☁"});
    }
    places.push_back({L"回收站", kRecycleBinVirtualPath, L"♻"});
    return places;
}

std::wstring FormatFileSize(uint64_t bytes) {
    wchar_t buf[32]{};
    if (bytes < 1024ULL) {
        std::swprintf(buf, std::size(buf), L"%llu B", static_cast<unsigned long long>(bytes));
    } else if (bytes < 1024ULL * 1024ULL) {
        std::swprintf(buf, std::size(buf), L"%.1f KB", static_cast<double>(bytes) / 1024.0);
    } else if (bytes < 1024ULL * 1024ULL * 1024ULL) {
        std::swprintf(buf, std::size(buf), L"%.1f MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
    } else {
        std::swprintf(buf, std::size(buf), L"%.2f GB",
                      static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0));
    }
    return buf;
}

std::wstring FormatFileTimeShort(uint64_t ft64) {
    if (ft64 == 0) return L"-";
    FILETIME ft{static_cast<DWORD>(ft64 & 0xFFFFFFFFULL), static_cast<DWORD>(ft64 >> 32)};
    FILETIME local_ft{};
    SYSTEMTIME st{};
    if (!FileTimeToLocalFileTime(&ft, &local_ft) || !FileTimeToSystemTime(&local_ft, &st)) {
        return L"-";
    }
    wchar_t buf[32]{};
    std::swprintf(buf, std::size(buf), L"%04u/%02u/%02u %02u:%02u",
                  st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute);
    return buf;
}

int CompareNaturalNames(std::wstring_view a, std::wstring_view b) noexcept {
    if (a == b) return 0;
    const uint16_t* const cjk_tbl = GetCjkCollationTable();

    size_t ia = 0;
    size_t ib = 0;
    int first_zero_diff = 0;

    while (ia < a.size() && ib < b.size()) {
        const bool da = IsAsciiDigit(a[ia]);
        const bool db = IsAsciiDigit(b[ib]);

        if (da && db) {
            size_t ea = ia + 1;
            while (ea < a.size() && IsAsciiDigit(a[ea])) ++ea;
            size_t eb = ib + 1;
            while (eb < b.size() && IsAsciiDigit(b[eb])) ++eb;

            size_t sa = ia;
            while (sa < ea && a[sa] == L'0') ++sa;
            size_t sb = ib;
            while (sb < eb && b[sb] == L'0') ++sb;

            const size_t sig_len_a = ea - sa;
            const size_t sig_len_b = eb - sb;
            if (sig_len_a != sig_len_b) {
                return (sig_len_a < sig_len_b) ? -1 : 1;
            }
            for (size_t k = 0; k < sig_len_a; ++k) {
                if (a[sa + k] != b[sb + k]) {
                    return (a[sa + k] < b[sb + k]) ? -1 : 1;
                }
            }
            if (first_zero_diff == 0) {
                const size_t run_a = ea - ia;
                const size_t run_b = eb - ib;
                if (run_a != run_b) {
                    // Explorer StrCmpLogicalW convention: more leading zeros sorts first ("001" < "01" < "1")
                    first_zero_diff = (run_a > run_b) ? -1 : 1;
                }
            }
            ia = ea;
            ib = eb;
            continue;
        }

        const uint32_t wa = da ? static_cast<uint32_t>(L'0') : NonDigitCollationWeight(a[ia], cjk_tbl);
        const uint32_t wb = db ? static_cast<uint32_t>(L'0') : NonDigitCollationWeight(b[ib], cjk_tbl);
        if (wa != wb) {
            return (wa < wb) ? -1 : 1;
        }
        ++ia;
        ++ib;
    }

    if (ia != a.size() || ib != b.size()) {
        return (ia == a.size()) ? -1 : 1;
    }
    if (first_zero_diff != 0) {
        return first_zero_diff;
    }
    const int raw = a.compare(b);
    return (raw < 0) ? -1 : (raw > 0 ? 1 : 0);
}

const wchar_t* SortFieldLabel(SortField field, bool is_recycle_bin) noexcept {
    switch (field) {
        case SortField::Name:     return L"名称";
        case SortField::Modified: return is_recycle_bin ? L"删除时间" : L"修改时间";
        case SortField::Type:     return is_recycle_bin ? L"原位置" : L"文件类型";
        case SortField::Size:     return L"文件大小";
    }
    return L"名称";
}

const wchar_t* SortFieldShortLabel(SortField field) noexcept {
    switch (field) {
        case SortField::Name:     return L"名称";
        case SortField::Modified: return L"时间";
        case SortField::Type:     return L"类型";
        case SortField::Size:     return L"大小";
    }
    return L"名称";
}

void SortEntries(std::vector<FileEntry>& entries,
                 SortField field,
                 bool ascending,
                 const std::unordered_set<std::wstring>* known_sized_folders_lower) {
    std::sort(entries.begin(), entries.end(), [&](const FileEntry& a, const FileEntry& b) {
        if (a.is_directory != b.is_directory) {
            return a.is_directory > b.is_directory; // Always folders first
        }
        if (field == SortField::Size && a.is_directory && known_sized_folders_lower != nullptr) {
            const bool a_known = (a.size_bytes > 0) || (known_sized_folders_lower->find(a.name_lower) != known_sized_folders_lower->end());
            const bool b_known = (b.size_bytes > 0) || (known_sized_folders_lower->find(b.name_lower) != known_sized_folders_lower->end());
            if (a_known != b_known) {
                return a_known > b_known; // Keep known-size folders ahead of uncalculated cloud/pending folders
            }
        }
        int cmp = 0;
        switch (field) {
            case SortField::Name:
                cmp = CompareNaturalNames(a.name, b.name);
                break;
            case SortField::Modified:
                cmp = (a.modified_ft < b.modified_ft) ? -1 : (a.modified_ft > b.modified_ft ? 1 : 0);
                break;
            case SortField::Type:
                cmp = CompareNaturalNames(a.extension, b.extension);
                break;
            case SortField::Size:
                cmp = (a.size_bytes < b.size_bytes) ? -1 : (a.size_bytes > b.size_bytes ? 1 : 0);
                break;
        }
        if (cmp == 0) cmp = CompareNaturalNames(a.name, b.name);
        return ascending ? (cmp < 0) : (cmp > 0);
    });
}

void EnsureValidQpcTiming(int64_t& io_start_qpc, int64_t& io_qpc_freq) noexcept {
    if (io_qpc_freq <= 1) {
        LARGE_INTEGER freq{};
        if (QueryPerformanceFrequency(&freq) && freq.QuadPart > 0) {
            io_qpc_freq = freq.QuadPart;
        }
    }
    if (io_start_qpc <= 0) {
        LARGE_INTEGER now{};
        if (QueryPerformanceCounter(&now)) {
            io_start_qpc = now.QuadPart;
        }
    }
}

double ComputeElapsedMillisFromQpc(int64_t start_qpc, int64_t end_qpc, int64_t qpc_freq) noexcept {
    if (qpc_freq <= 1) {
        LARGE_INTEGER freq{};
        if (QueryPerformanceFrequency(&freq) && freq.QuadPart > 0) {
            qpc_freq = freq.QuadPart;
        } else {
            qpc_freq = 10000000LL;
        }
    }
    const int64_t delta = std::max<int64_t>(0, end_qpc - start_qpc);
    return static_cast<double>(delta) * 1000.0 / static_cast<double>(qpc_freq);
}

namespace {

uint32_t ReadBe24(const uint8_t* p) noexcept {
    return (static_cast<uint32_t>(p[0]) << 16) |
           (static_cast<uint32_t>(p[1]) << 8) |
           static_cast<uint32_t>(p[2]);
}

uint32_t ReadBe32(const uint8_t* p) noexcept {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

uint32_t ReadSynchsafe32(const uint8_t* p) noexcept {
    return (static_cast<uint32_t>(p[0] & 0x7Fu) << 21) |
           (static_cast<uint32_t>(p[1] & 0x7Fu) << 14) |
           (static_cast<uint32_t>(p[2] & 0x7Fu) << 7) |
           static_cast<uint32_t>(p[3] & 0x7Fu);
}

bool LooksLikeEncodedImageHeader(const uint8_t* p, size_t n) noexcept {
    if (!p || n < 12) return false;
    // JPEG (FF D8 FF)
    if (p[0] == 0xFF && p[1] == 0xD8 && p[2] == 0xFF) return true;
    // PNG (89 50 4E 47 0D 0A 1A 0A)
    if (p[0] == 0x89 && p[1] == 0x50 && p[2] == 0x4E && p[3] == 0x47) return true;
    // WebP (RIFF....WEBP)
    if (std::memcmp(p, "RIFF", 4) == 0 && std::memcmp(p + 8, "WEBP", 4) == 0) return true;
    // GIF (GIF87a / GIF89a)
    if (std::memcmp(p, "GIF8", 4) == 0) return true;
    // BMP (BM)
    if (p[0] == 'B' && p[1] == 'M') return true;
    return false;
}

std::vector<uint8_t> DeUnsynchronizeId3(const uint8_t* src, size_t len) {
    std::vector<uint8_t> out;
    out.reserve(len);
    for (size_t i = 0; i < len; ++i) {
        out.push_back(src[i]);
        if (src[i] == 0xFF && i + 1 < len && src[i + 1] == 0x00) {
            ++i;
        }
    }
    return out;
}

size_t SkipId3EncodedString(const uint8_t* p, size_t pos, size_t end, uint8_t encoding) noexcept {
    if (encoding == 1 || encoding == 2) {
        // UTF-16 / UTF-16BE: advance strictly in 2-byte code-unit steps so an ASCII char's high/low 0x00
        // byte adjacent to the terminator's first 0x00 never causes an off-by-one into JPEG FF D8!
        while (pos + 1 < end) {
            if (p[pos] == 0x00 && p[pos + 1] == 0x00) {
                return pos + 2;
            }
            pos += 2;
        }
        return end;
    }
    // ISO-8859-1 (0) or UTF-8 (3): single-byte NUL terminator
    while (pos < end) {
        if (p[pos] == 0x00) return pos + 1;
        ++pos;
    }
    return end;
}

} // namespace

bool ExtractAudioEmbeddedCoverBytes(const uint8_t* data, size_t len, std::vector<uint8_t>& out_image_bytes) {
    out_image_bytes.clear();
    if (!data || len < 16) return false;

    // 1. MP3 ID3v2 ("ID3")
    if (len >= 10 && data[0] == 'I' && data[1] == 'D' && data[2] == '3') {
        const uint8_t ver = data[3];
        const uint8_t flags = data[5];
        if (ver >= 2 && ver <= 4 &&
            (data[6] & 0x80u) == 0 && (data[7] & 0x80u) == 0 &&
            (data[8] & 0x80u) == 0 && (data[9] & 0x80u) == 0) {
            const size_t declared_tag_sz = ReadSynchsafe32(data + 6);
            const size_t avail_body = std::min<size_t>(declared_tag_sz, len - 10);
            std::vector<uint8_t> unsync_buf;
            const uint8_t* body = data + 10;
            size_t body_len = avail_body;
            if ((flags & 0x80u) != 0 && ver <= 3) {
                unsync_buf = DeUnsynchronizeId3(body, body_len);
                body = unsync_buf.data();
                body_len = unsync_buf.size();
            }

            size_t pos = 0;
            if ((flags & 0x40u) != 0 && ver >= 3) {
                if (body_len < 4) return false;
                const size_t ext_sz = (ver == 4) ? ReadSynchsafe32(body) : (4u + ReadBe32(body));
                if (ext_sz < 4 || ext_sz > body_len) return false;
                pos = ext_sz;
            }

            std::vector<uint8_t> fallback_img;
            while (pos < body_len) {
                if (body[pos] == 0x00) break; // Padding reached
                if (ver == 2) {
                    if (pos + 6 > body_len) break;
                    const bool is_pic = (std::memcmp(body + pos, "PIC", 3) == 0);
                    const size_t fsz = ReadBe24(body + pos + 3);
                    pos += 6;
                    if (fsz == 0 || pos + fsz > body_len) break;
                    if (is_pic && fsz > 16) {
                        const uint8_t enc = body[pos];
                        const uint8_t pic_type = body[pos + 4];
                        const size_t img_off = SkipId3EncodedString(body, pos + 5, pos + fsz, enc);
                        if (img_off < pos + fsz) {
                            const uint8_t* ip = body + img_off;
                            const size_t ilen = (pos + fsz) - img_off;
                            if (LooksLikeEncodedImageHeader(ip, ilen)) {
                                if (pic_type == 3) {
                                    out_image_bytes.assign(ip, ip + ilen);
                                    return true;
                                }
                                if (fallback_img.empty()) fallback_img.assign(ip, ip + ilen);
                            }
                        }
                    }
                    pos += fsz;
                } else {
                    if (pos + 10 > body_len) break;
                    const bool is_apic = (std::memcmp(body + pos, "APIC", 4) == 0);
                    const uint8_t* sz_p = body + pos + 4;
                    size_t fsz = 0;
                    if (ver == 4 && (sz_p[0] & 0x80u) == 0 && (sz_p[1] & 0x80u) == 0 &&
                        (sz_p[2] & 0x80u) == 0 && (sz_p[3] & 0x80u) == 0) {
                        fsz = ReadSynchsafe32(sz_p);
                        // Disambiguate non-compliant v2.4 encoders that wrote big-endian 32-bit size
                        const size_t be_cand = ReadBe32(sz_p);
                        if (be_cand != fsz && pos + 10 + be_cand <= body_len && pos + 10 + fsz < body_len) {
                            const uint8_t nxt = body[pos + 10 + fsz];
                            const bool sync_valid_next = (nxt == 0) || (nxt >= 'A' && nxt <= 'Z') || (nxt >= '0' && nxt <= '9');
                            if (!sync_valid_next) fsz = be_cand;
                        }
                    } else {
                        fsz = ReadBe32(sz_p);
                    }
                    const uint8_t flag2 = body[pos + 9];
                    pos += 10;
                    if (fsz == 0 || pos + fsz > body_len) break;

                    if (is_apic && fsz > 16) {
                        const bool v23_comp_or_enc = (ver == 3) && ((flag2 & 0xC0u) != 0);
                        const bool v24_comp_or_enc = (ver == 4) && ((flag2 & 0x0Cu) != 0);
                        if (!v23_comp_or_enc && !v24_comp_or_enc) {
                            const uint8_t* fp = body + pos;
                            size_t flen = fsz;
                            if (ver == 4 && (flag2 & 0x01u) != 0) {
                                if (flen <= 4) { pos += fsz; continue; }
                                fp += 4;
                                flen -= 4;
                            }
                            std::vector<uint8_t> frame_unsync;
                            if ((ver == 4 && (flag2 & 0x02u) != 0) || (ver == 4 && (flags & 0x80u) != 0)) {
                                frame_unsync = DeUnsynchronizeId3(fp, flen);
                                fp = frame_unsync.data();
                                flen = frame_unsync.size();
                            }
                            if (flen > 16) {
                                const uint8_t enc = fp[0];
                                const size_t after_mime = SkipId3EncodedString(fp, 1, flen, 0);
                                if (after_mime + 1 < flen) {
                                    const uint8_t pic_type = fp[after_mime];
                                    size_t img_off = SkipId3EncodedString(fp, after_mime + 1, flen, enc);
                                    // Tolerance if a quirky encoder left 1 extra NUL before SOI/PNG magic
                                    if (img_off < flen && !LooksLikeEncodedImageHeader(fp + img_off, flen - img_off) &&
                                        img_off + 1 < flen && LooksLikeEncodedImageHeader(fp + img_off + 1, flen - img_off - 1)) {
                                        ++img_off;
                                    }
                                    if (img_off < flen && LooksLikeEncodedImageHeader(fp + img_off, flen - img_off)) {
                                        if (pic_type == 3) {
                                            out_image_bytes.assign(fp + img_off, fp + flen);
                                            return true;
                                        }
                                        if (fallback_img.empty()) {
                                            fallback_img.assign(fp + img_off, fp + flen);
                                        }
                                    }
                                }
                            }
                        }
                    }
                    pos += fsz;
                }
            }
            if (!fallback_img.empty()) {
                out_image_bytes = std::move(fallback_img);
                return true;
            }
        }
    }

    // 2. FLAC ("fLaC") METADATA_BLOCK_PICTURE (block type 6)
    if (len >= 8 && std::memcmp(data, "fLaC", 4) == 0) {
        size_t pos = 4;
        std::vector<uint8_t> fallback_img;
        while (pos + 4 <= len) {
            const bool is_last = (data[pos] & 0x80u) != 0;
            const uint8_t btype = data[pos] & 0x7Fu;
            const size_t blen = ReadBe24(data + pos + 1);
            pos += 4;
            if (pos + blen > len) break;
            if (btype == 6 && blen > 32) {
                const uint8_t* bp = data + pos;
                size_t bpos = 0;
                const uint32_t pic_type = ReadBe32(bp + bpos); bpos += 4;
                const uint32_t mime_len = ReadBe32(bp + bpos); bpos += 4;
                if (mime_len <= blen - bpos && bpos + mime_len + 4 <= blen) {
                    bpos += mime_len;
                    const uint32_t desc_len = ReadBe32(bp + bpos); bpos += 4;
                    if (desc_len <= blen - bpos && bpos + desc_len + 20 <= blen) {
                        bpos += desc_len + 16; // skip width, height, depth, indexed colors
                        const uint32_t data_len = ReadBe32(bp + bpos); bpos += 4;
                        if (data_len >= 12 && data_len <= blen - bpos &&
                            LooksLikeEncodedImageHeader(bp + bpos, data_len)) {
                            if (pic_type == 3) {
                                out_image_bytes.assign(bp + bpos, bp + bpos + data_len);
                                return true;
                            }
                            if (fallback_img.empty()) {
                                fallback_img.assign(bp + bpos, bp + bpos + data_len);
                            }
                        }
                    }
                }
            }
            pos += blen;
            if (is_last) break;
        }
        if (!fallback_img.empty()) {
            out_image_bytes = std::move(fallback_img);
            return true;
        }
    }

    return false;
}

bool ReadAudioEmbeddedCoverFromFile(const std::wstring& file_path, std::vector<uint8_t>& out_image_bytes) {
    out_image_bytes.clear();
    if (file_path.empty()) return false;

    std::wstring open_path = file_path;
    if (open_path.size() >= MAX_PATH && !open_path.starts_with(L"\\\\?\\")) {
        open_path = open_path.starts_with(L"\\\\")
            ? (L"\\\\?\\UNC\\" + open_path.substr(2))
            : (L"\\\\?\\" + open_path);
    }

    constexpr DWORD kDehydratedMask =
        FILE_ATTRIBUTE_OFFLINE | FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS | FILE_ATTRIBUTE_RECALL_ON_OPEN;
    const DWORD attrs = GetFileAttributesW(open_path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES ||
        (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0 ||
        (attrs & kDehydratedMask) != 0) {
        return false;
    }

    HANDLE hf = CreateFileW(open_path.c_str(), GENERIC_READ,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (hf == INVALID_HANDLE_VALUE) return false;

    LARGE_INTEGER fsz{};
    if (!GetFileSizeEx(hf, &fsz) || fsz.QuadPart < 16) {
        CloseHandle(hf);
        return false;
    }
    const uint64_t total_size = static_cast<uint64_t>(fsz.QuadPart);
    constexpr size_t kInitialPrefixBytes = 192 * 1024; // 192 KB fast-path per Blink dual-end spec
    constexpr size_t kMaxCoverScanBytes  = 2 * 1024 * 1024; // 2 MiB safety cap for high-res covers

    const size_t first_read = static_cast<size_t>(std::min<uint64_t>(total_size, kInitialPrefixBytes));
    std::vector<uint8_t> buf(first_read);
    DWORD got = 0;
    if (!ReadFile(hf, buf.data(), static_cast<DWORD>(first_read), &got, nullptr) || got < 16) {
        CloseHandle(hf);
        return false;
    }
    buf.resize(got);

    // Check if an ID3v2 tag or FLAC picture metadata block spans beyond the initial 192 KB read
    size_t want_total = buf.size();
    if (buf.size() >= 10 && buf[0] == 'I' && buf[1] == 'D' && buf[2] == '3' &&
        (buf[6] & 0x80u) == 0 && (buf[7] & 0x80u) == 0 && (buf[8] & 0x80u) == 0 && (buf[9] & 0x80u) == 0) {
        const size_t id3_end = 10u + ReadSynchsafe32(buf.data() + 6);
        if (id3_end > want_total) {
            want_total = static_cast<size_t>(std::min<uint64_t>({total_size, static_cast<uint64_t>(id3_end), static_cast<uint64_t>(kMaxCoverScanBytes)}));
        }
    } else if (buf.size() >= 8 && std::memcmp(buf.data(), "fLaC", 4) == 0) {
        size_t pos = 4;
        while (pos + 4 <= buf.size()) {
            const bool is_last = (buf[pos] & 0x80u) != 0;
            const uint8_t btype = buf[pos] & 0x7Fu;
            const size_t blen = ReadBe24(buf.data() + pos + 1);
            const size_t bend = pos + 4 + blen;
            if (btype == 6 && bend > buf.size() && bend <= kMaxCoverScanBytes) {
                want_total = static_cast<size_t>(std::min<uint64_t>(total_size, bend));
                break;
            }
            if (bend > buf.size() || is_last) break;
            pos = bend;
        }
    }

    if (want_total > buf.size()) {
        const size_t old_sz = buf.size();
        const size_t extra = want_total - old_sz;
        buf.resize(want_total);
        DWORD got2 = 0;
        if (ReadFile(hf, buf.data() + old_sz, static_cast<DWORD>(extra), &got2, nullptr) && got2 > 0) {
            buf.resize(old_sz + got2);
        } else {
            buf.resize(old_sz);
        }
    }
    CloseHandle(hf);

    return ExtractAudioEmbeddedCoverBytes(buf.data(), buf.size(), out_image_bytes);
}

namespace {

constexpr wchar_t AsciiLowerCh(wchar_t c) noexcept {
    return (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c + 32) : c;
}

bool EqAsciiCI(std::wstring_view seg, std::wstring_view lower_lit) noexcept {
    if (seg.size() != lower_lit.size()) return false;
    for (size_t i = 0; i < seg.size(); ++i) {
        if (AsciiLowerCh(seg[i]) != lower_lit[i]) return false;
    }
    return true;
}

bool InAsciiCISet(std::wstring_view seg, std::initializer_list<std::wstring_view> items) noexcept {
    for (const auto it : items) {
        if (EqAsciiCI(seg, it)) return true;
    }
    return false;
}

bool IsAllAsciiDigitsSeg(std::wstring_view seg) noexcept {
    if (seg.empty()) return false;
    for (wchar_t c : seg) {
        if (c < L'0' || c > L'9') return false;
    }
    return true;
}

bool IsSplitArchiveBaseToken(std::wstring_view seg) noexcept {
    return InAsciiCISet(seg, {
        L"7z", L"zip", L"rar", L"tar", L"gz", L"tgz", L"xz", L"txz",
        L"zst", L"tzst", L"bz2", L"tbz2", L"iso", L"img", L"bin",
        L"vhd", L"vhdx", L"vmdk", L"qcow2", L"wim", L"esd", L"bak"
    });
}

bool IsPartVolumeToken(std::wstring_view seg) noexcept {
    if (seg.size() < 5 || seg.size() > 10) return false;
    if (AsciiLowerCh(seg[0]) != L'p' || AsciiLowerCh(seg[1]) != L'a' ||
        AsciiLowerCh(seg[2]) != L'r' || AsciiLowerCh(seg[3]) != L't') {
        return false;
    }
    return IsAllAsciiDigitsSeg(seg.substr(4));
}

bool IsValidExtensionSegment(std::wstring_view seg, std::wstring_view prev_seg) noexcept {
    if (seg.empty() || seg.size() > 16) return false;
    bool has_alnum = false;
    for (wchar_t c : seg) {
        if (c <= L' ' || c == L'\\' || c == L'/' || c == L':' || c == L'*' ||
            c == L'?' || c == L'"' || c == L'<' || c == L'>' || c == L'|') {
            return false;
        }
        if ((c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') || (c >= L'0' && c <= L'9')) {
            has_alnum = true;
        }
    }
    if (!has_alnum) return false;
    if (IsAllAsciiDigitsSeg(seg)) {
        // Pure-digit suffixes are treated as extensions only for 3-digit split volumes (.001)
        // or 2..4-digit split volumes preceded by an archive token (.7z.01), never version numbers ("Blink-2.9.17").
        if (seg.size() == 3) return true;
        if (seg.size() >= 2 && seg.size() <= 4 && IsSplitArchiveBaseToken(prev_seg)) return true;
        return false;
    }
    return true;
}

bool IsKnownStandardExtensionForWrapper(std::wstring_view seg) noexcept {
    return InAsciiCISet(seg, {
        // Archives & disk images
        L"zip", L"7z", L"rar", L"tar", L"gz", L"tgz", L"bz2", L"tbz2", L"xz", L"txz",
        L"zst", L"tzst", L"lz", L"lz4", L"lzma", L"br", L"z", L"cab", L"msi", L"msix",
        L"appx", L"deb", L"rpm", L"apk", L"aab", L"ipa", L"dmg", L"pkg", L"iso", L"img",
        L"vhd", L"vhdx", L"vmdk", L"qcow2", L"wim", L"esd", L"jar", L"war", L"whl", L"nupkg",
        // Executables, libraries & binaries
        L"exe", L"dll", L"sys", L"drv", L"ocx", L"cpl", L"scr", L"efi", L"so", L"dylib",
        L"a", L"lib", L"obj", L"o", L"pdb", L"dmp", L"bin", L"rom", L"elf", L"hex", L"uf2", L"wasm",
        // Source code, scripts & web
        L"c", L"h", L"cc", L"cpp", L"cxx", L"hpp", L"hh", L"hxx", L"inl", L"ipp", L"ixx",
        L"cs", L"fs", L"vb", L"rs", L"go", L"zig", L"odin", L"nim", L"d", L"swift", L"kt", L"kts",
        L"java", L"scala", L"groovy", L"gradle", L"clj", L"py", L"pyi", L"pyw", L"pyc", L"rb",
        L"php", L"pl", L"pm", L"lua", L"tcl", L"r", L"jl", L"m", L"mm", L"dart", L"sol", L"vy",
        L"move", L"cairo", L"circom", L"wgsl", L"hlsl", L"glsl", L"frag", L"vert", L"comp",
        L"js", L"jsx", L"mjs", L"cjs", L"ts", L"tsx", L"mts", L"cts", L"vue", L"svelte", L"astro",
        L"html", L"htm", L"xhtml", L"css", L"scss", L"sass", L"less", L"styl",
        L"sh", L"bash", L"zsh", L"fish", L"ps1", L"psm1", L"psd1", L"bat", L"cmd", L"vbs", L"ahk",
        // Config, data & database
        L"json", L"jsonc", L"json5", L"jsonl", L"ndjson", L"xml", L"plist", L"xaml", L"qrc", L"ui",
        L"yml", L"yaml", L"toml", L"ini", L"cfg", L"conf", L"properties", L"env", L"reg", L"inf",
        L"csv", L"tsv", L"parquet", L"arrow", L"feather", L"avro", L"orc", L"hdf5", L"h5", L"nc",
        L"nii", L"fastq", L"fq", L"bam", L"sam", L"vcf",
        L"sql", L"db", L"sqlite", L"sqlite3", L"mdb", L"accdb", L"ldf", L"mdf",
        L"proto", L"thrift", L"avsc", L"fbs", L"graphql", L"gql", L"prisma",
        // Documents & office
        L"txt", L"md", L"markdown", L"rst", L"adoc", L"org", L"tex", L"bib", L"rtf", L"log",
        L"pdf", L"epub", L"mobi", L"azw3", L"djvu", L"chm",
        L"doc", L"docx", L"xls", L"xlsx", L"xlsm", L"xlsb", L"ppt", L"pptx", L"odt", L"ods", L"odp",
        // Media, fonts & 3D/CAD
        L"png", L"jpg", L"jpeg", L"webp", L"gif", L"bmp", L"ico", L"cur", L"tif", L"tiff", L"svg",
        L"avif", L"heic", L"heif", L"jxl", L"psd", L"psb", L"ai", L"eps", L"xcf", L"kra", L"raw", L"dng", L"exr", L"hdr", L"dds", L"ktx", L"ktx2", L"tga",
        L"mp3", L"flac", L"wav", L"ogg", L"opus", L"m4a", L"aac", L"wma", L"aiff", L"mid", L"midi",
        L"mp4", L"mkv", L"webm", L"avi", L"mov", L"wmv", L"flv", L"m4v", L"ts", L"m2ts",
        L"srt", L"ass", L"ssa", L"vtt", L"lrc",
        L"ttf", L"otf", L"woff", L"woff2",
        L"blend", L"fbx", L"gltf", L"glb", L"stl", L"step", L"stp", L"iges", L"igs", L"dwg", L"dxf",
        // Security, certs & build
        L"pem", L"crt", L"cer", L"der", L"key", L"pub", L"pfx", L"p12", L"jks", L"kdbx",
        L"cmake", L"mk", L"sln", L"vcxproj", L"csproj", L"props", L"targets", L"lock", L"patch", L"diff"
    });
}

bool CanCombineExtensionPair(std::wstring_view prev_seg, std::wstring_view curr_head) noexcept {
    if (prev_seg.empty() || curr_head.empty()) return false;

    // 1. Multi-volume split archives: .7z.001, .zip.001, .tar.gz.001, .part01.rar
    if (IsAllAsciiDigitsSeg(curr_head)) {
        if ((curr_head.size() >= 2 && curr_head.size() <= 4) && IsSplitArchiveBaseToken(prev_seg)) {
            return true;
        }
        return false;
    }
    if (EqAsciiCI(curr_head, L"rar") && IsPartVolumeToken(prev_seg)) {
        return true;
    }

    // 2. Compressed stream containers: .tar.gz, .tar.xz, .tar.zst, .tar.bz2, .sql.gz, .nii.gz, .fastq.gz, .svg.gz
    if (InAsciiCISet(curr_head, {L"gz", L"bz2", L"xz", L"zst", L"lz", L"lz4", L"lzma", L"br", L"z", L"snappy"})) {
        return InAsciiCISet(prev_seg, {
            L"tar", L"cpio", L"shar", L"pax", L"ar",
            L"sql", L"svg", L"json", L"jsonl", L"ndjson", L"csv", L"tsv", L"xml",
            L"log", L"txt", L"bmp", L"ppm", L"pgm", L"pbm",
            L"nii", L"fastq", L"fq", L"vcf", L"sam", L"bam",
            L"img", L"iso", L"raw", L"qcow2", L"vhd", L"vmdk", L"dmp", L"bak"
        });
    }

    // 3. Checksums, detached signatures, backups, temp/partial downloads, source maps & templates
    if (InAsciiCISet(curr_head, {
            L"sha256", L"sha256sum", L"sha512", L"sha512sum", L"sha1", L"md5",
            L"asc", L"sig", L"gpg", L"pgp", L"minisig",
            L"bak", L"old", L"orig", L"tmp", L"temp", L"save", L"swp", L"disabled",
            L"part", L"partial", L"crdownload", L"download",
            L"map",
            L"in", L"jinja", L"jinja2", L"j2", L"tmpl", L"tpl",
            L"example", L"sample", L"dist", L"default"
        })) {
        return IsKnownStandardExtensionForWrapper(prev_seg);
    }

    // 4. Web / TypeScript / JavaScript / CSS multi-part extensions (.d.ts, .d.css.ts, .min.js, .module.css, .spec.ts, .stories.tsx, .config.js)
    if (InAsciiCISet(curr_head, {L"ts", L"tsx", L"mts", L"cts"})) {
        if (InAsciiCISet(prev_seg, {
                L"d", L"css", L"scss", L"min", L"bundle", L"chunk",
                L"spec", L"test", L"e2e", L"stories", L"story",
                L"config", L"conf", L"setup", L"gen", L"generated", L"g", L"pb"
            })) {
            return true;
        }
    }
    if (InAsciiCISet(curr_head, {L"js", L"jsx", L"mjs", L"cjs"})) {
        if (InAsciiCISet(prev_seg, {
                L"min", L"bundle", L"chunk", L"umd", L"esm", L"cjs", L"es", L"prod", L"dev",
                L"spec", L"test", L"e2e", L"stories", L"story",
                L"config", L"conf", L"setup", L"gen", L"generated", L"pb", L"worker"
            })) {
            return true;
        }
    }
    if (InAsciiCISet(curr_head, {L"css", L"scss", L"sass", L"less"})) {
        if (InAsciiCISet(prev_seg, {L"d", L"min", L"module", L"global", L"scoped"})) {
            return true;
        }
    }

    // 5. Native / .NET / WinUI / Qt / Protobuf codegen multi-part extensions (.xaml.cs, .Designer.cs, .g.i.cs, .grpc.pb.cc, .pb.h, .pb.go)
    if (EqAsciiCI(curr_head, L"cs")) {
        return InAsciiCISet(prev_seg, {
            L"xaml", L"designer", L"razor", L"aspx", L"ascx", L"master",
            L"g", L"i", L"gen", L"generated", L"pb", L"spec", L"test"
        });
    }
    if (EqAsciiCI(curr_head, L"i")) {
        return EqAsciiCI(prev_seg, L"g");
    }
    if (InAsciiCISet(curr_head, {L"h", L"hpp", L"hh", L"hxx", L"c", L"cc", L"cpp", L"cxx"})) {
        return InAsciiCISet(prev_seg, {L"xaml", L"pb", L"g", L"moc", L"ui", L"gen", L"generated"});
    }
    if (EqAsciiCI(curr_head, L"go")) {
        return InAsciiCISet(prev_seg, {L"pb", L"gen", L"generated"});
    }
    if (EqAsciiCI(curr_head, L"pb")) {
        return InAsciiCISet(prev_seg, {L"grpc", L"twirp", L"connect"});
    }
    if (InAsciiCISet(curr_head, {L"py", L"pyi"})) {
        return InAsciiCISet(prev_seg, {L"pb2"});
    }

    // 6. Structured schema/config & PKI multi-part extensions (.schema.json, .cert.pem, .key.pem)
    if (InAsciiCISet(curr_head, {L"json", L"xml", L"yml", L"yaml", L"toml", L"html", L"htm"})) {
        return InAsciiCISet(prev_seg, {L"schema", L"config", L"manifest", L"min", L"abi"});
    }
    if (EqAsciiCI(curr_head, L"pem")) {
        return InAsciiCISet(prev_seg, {L"cert", L"crt", L"key", L"pub", L"priv", L"ca", L"chain", L"fullchain"});
    }

    return false;
}

} // namespace

size_t ComputeRenameStemLength(std::wstring_view filename, bool is_directory) noexcept {
    if (filename.empty() || is_directory) return filename.size();
    if (filename.back() == L'.' || filename.back() == L' ') return filename.size();

    const size_t last_dot = filename.find_last_of(L'.');
    if (last_dot == std::wstring_view::npos || last_dot == 0 || last_dot + 1 >= filename.size()) {
        return filename.size();
    }

    const size_t prev_before_last = filename.substr(0, last_dot).find_last_of(L'.');
    const std::wstring_view prev_for_last =
        (prev_before_last != std::wstring_view::npos && prev_before_last + 1 < last_dot)
            ? filename.substr(prev_before_last + 1, last_dot - prev_before_last - 1)
            : filename.substr(0, last_dot);
    const std::wstring_view last_seg = filename.substr(last_dot + 1);
    if (!IsValidExtensionSegment(last_seg, prev_for_last)) {
        return filename.size();
    }

    size_t ext_dot = last_dot;
    std::wstring_view curr_head = last_seg;

    // Walk up to 3 compound extension hops right-to-left (e.g. ".tar.gz.sha256", ".min.js.map", ".g.i.cs"),
    // never crossing index 0 so dotfiles like ".env.local" or ".eslintrc.config.js" preserve a non-empty stem.
    for (int hop = 0; hop < 3 && ext_dot > 0; ++hop) {
        const size_t prev_dot = filename.substr(0, ext_dot).find_last_of(L'.');
        if (prev_dot == std::wstring_view::npos || prev_dot == 0 || prev_dot + 1 >= ext_dot) {
            break;
        }
        const std::wstring_view prev_seg = filename.substr(prev_dot + 1, ext_dot - prev_dot - 1);
        if (!CanCombineExtensionPair(prev_seg, curr_head)) {
            break;
        }
        ext_dot = prev_dot;
        curr_head = prev_seg;
    }

    return (ext_dot > 0) ? ext_dot : filename.size();
}

void ComputeNextRenameSelectionRange(std::wstring_view filename,
                                     bool is_directory,
                                     size_t cur_start,
                                     size_t cur_end,
                                     size_t& out_start,
                                     size_t& out_end) noexcept {
    const size_t len = filename.size();
    if (len == 0) {
        out_start = 0;
        out_end = 0;
        return;
    }
    const size_t lo = std::min(cur_start, cur_end);
    const size_t hi = std::min(len, std::max(cur_start, cur_end));
    const size_t stem_len = ComputeRenameStemLength(filename, is_directory);
    if (stem_len >= len || stem_len + 1 >= len) {
        out_start = 0;
        out_end = len;
        return;
    }
    const size_t ext_start = stem_len + 1;
    if (lo == 0 && hi == stem_len) {
        out_start = 0;
        out_end = len;
    } else if (lo == 0 && hi == len) {
        out_start = ext_start;
        out_end = len;
    } else {
        out_start = 0;
        out_end = stem_len;
    }
}

RenameExtensionCheck EvaluateRenameExtensionChange(std::wstring_view old_name,
                                                   std::wstring_view new_name,
                                                   bool is_directory) {
    RenameExtensionCheck out;
    if (is_directory || old_name.empty() || new_name.empty()) {
        return out;
    }
    const size_t old_stem_len = ComputeRenameStemLength(old_name, false);
    if (old_stem_len >= old_name.size()) {
        return out;
    }
    out.old_ext.assign(old_name.substr(old_stem_len));
    const size_t old_last_dot = old_name.find_last_of(L'.');
    const std::wstring_view old_term =
        (old_last_dot != std::wstring_view::npos) ? old_name.substr(old_last_dot) : std::wstring_view{};

    std::wstring_view trimmed_new = new_name;
    while (!trimmed_new.empty() && (trimmed_new.back() == L' ' || trimmed_new.back() == L'.')) {
        trimmed_new.remove_suffix(1);
    }
    if (trimmed_new.empty()) {
        return out;
    }

    const size_t new_stem_len = ComputeRenameStemLength(trimmed_new, false);
    if (new_stem_len >= trimmed_new.size()) {
        out.action = RenameExtensionAction::MissingOriginalExt;
        out.rescued_name = std::wstring(trimmed_new) + out.old_ext;
        return out;
    }

    out.new_ext.assign(trimmed_new.substr(new_stem_len));
    if (EqAsciiCI(out.old_ext, out.new_ext)) {
        return out;
    }

    const size_t new_last_dot = trimmed_new.find_last_of(L'.');
    const std::wstring_view new_term =
        (new_last_dot != std::wstring_view::npos) ? trimmed_new.substr(new_last_dot) : std::wstring_view{};
    if (!old_term.empty() && EqAsciiCI(old_term, new_term)) {
        // Terminal file-type suffix stayed identical (e.g. "app.js" -> "app.min.js" or "app.min.js" -> "app.js").
        return out;
    }

    out.action = RenameExtensionAction::ChangedExt;
    return out;
}

} // namespace blink::core

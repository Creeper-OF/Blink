#pragma once

#include "Blink/Core/BlkIndex.h"

#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace blink::quicksearch {

enum class SearchItemKind : uint8_t {
    Application = 0,
    Folder = 1,
    File = 2,
};

struct SearchResultItem {
    SearchItemKind kind = SearchItemKind::File;
    std::wstring title;           // Display name (app name or file name)
    std::wstring subtitle;        // Parent path or exe path
    std::wstring launch_path;     // Path to execute/open (may be .lnk, .exe, or file)
    std::wstring target_path;     // Resolved target path for "Open containing folder"
    std::wstring extension_lower; // e.g. L".exe", L".png"
    uint32_t flags = 0;
    int32_t score = 0;
};

struct AppEntry {
    std::wstring name;
    std::string lower_utf8;
    std::string pinyin_initials;
    std::wstring launch_path;
    std::wstring target_path;
    std::wstring extension_lower;
};

// Lightweight, thread-safe, zero-crash Windows application indexer
// (Start Menu, Desktop shortcuts, Registry App Paths) + usage frequency booster.
class AppIndexer final {
public:
    AppIndexer() = default;

    // Scans Start Menu, Desktop, and App Paths (safe to run on a worker thread).
    void Rebuild();

    // Loads/saves usage frequency map (%LOCALAPPDATA%\BlinkV2\quicksearch_freq.txt).
    void LoadFrequencies();
    void RecordUsage(const std::wstring& launch_path);
    int32_t GetUsageBoost(const std::wstring& launch_path) const;

    // Searches indexed apps (substring + Chinese Pinyin initials + usage frequency).
    std::vector<SearchResultItem> Search(const std::wstring& query, size_t max_results = 16) const;

    // Returns top recently/frequently used apps when query is empty.
    std::vector<SearchResultItem> TopApps(size_t max_results = 8) const;

    size_t Count() const;

private:
    mutable std::mutex mutex_;
    std::vector<AppEntry> apps_;
    std::unordered_map<std::wstring, uint32_t> usage_counts_;
};

// Launches an application or opens a file using a refreshed system+user PATH
// environment block (avoiding stale PATH inheritance like Wox #4774).
bool LaunchItemWithFreshEnv(const std::wstring& path, bool run_as_admin = false);

// Checks HKCU\Software\Classes\Folder\shell\open\command to see if Blink is the default file manager.
bool IsBlinkSetAsDefaultFileManager();

// Finds the installed Blink.exe next to the current executable or in standard locations.
std::wstring FindInstalledBlinkExe();

// Opens Windows Explorer (or system default file manager), optionally with a search query.
void OpenSystemDefaultFileManager(const std::wstring& search_query = {});

// Opens a file/folder in a new Blink window if Blink is the default file manager,
// otherwise falls back to the system default file manager (Windows Explorer /select).
void RevealInFileManagerFallback(const std::wstring& target_path);

} // namespace blink::quicksearch

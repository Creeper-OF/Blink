#pragma once

#include "Blink/Core/Theme.h"

#include <windows.h>

#include <cstdint>
#include <functional>
#include <string>

namespace blink::app {

#ifndef BLINK_VERSION_WSTR
#define BLINK_VERSION_WSTR L"2.9.12"
#endif
inline constexpr const wchar_t* kAppVersion = BLINK_VERSION_WSTR;
inline constexpr const wchar_t* kAppBuildTimestamp = L"202612142125";

struct UpdateCheckResult {
    bool ok = false;
    bool has_update = false;
    std::wstring latest_version;
    std::wstring download_url;
    std::wstring sha256;
    std::wstring release_notes;
    std::wstring error;
};

// Compares dotted semantic versions (e.g. "2.3.0" vs "2.2.0", ignoring leading 'v'/'V').
bool IsNewerVersion(const std::wstring& candidate, const std::wstring& current);

// Checks custom Nginx latest.json URL (if non-empty) and falls back to GitHub Releases API.
UpdateCheckResult CheckForUpdateSync(const std::wstring& custom_feed_url);

// Downloads new Blink.exe, verifies optional SHA-256 via WinCNG, renames running exe to .old,
// moves .new into place, and spawns the new Blink.exe with `--cleanup-old <pid>`.
bool DownloadAndSelfReplaceUpdate(const std::wstring& download_url,
                                  const std::wstring& expected_sha256,
                                  const std::function<void(int percent)>& on_progress,
                                  std::wstring& out_err);

// Waits briefly for old_pid to exit and deletes `<self_exe>.old` (or explicit old_path if provided).
void CleanupOldExecutableAfterUpdate(DWORD old_pid, const std::wstring& explicit_old_path = L"");

// Creates a clean "Blink.lnk" shortcut on the user's Desktop pointing to target_exe_path.
bool CreateDesktopBlinkShortcut(const std::wstring& target_exe_path, std::wstring* out_err = nullptr);

enum class UpdatePromptChoice : uint8_t {
    Later = 0,
    UpdatedAndRestarting,
    DisableAutoCheck
};

// Frameless Win11 glass update prompt with "不再弹出更新提示" toggle and live download progress bar.
UpdatePromptChoice ShowUpdateAvailableDialog(HWND owner,
                                             const UpdateCheckResult& info,
                                             const core::ThemeConfig& theme,
                                             const core::ThemePalette& palette,
                                             const std::function<void()>& on_exit_for_restart);

} // namespace blink::app

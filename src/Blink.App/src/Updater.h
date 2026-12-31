#pragma once

#include "Blink/Core/Settings.h"
#include "Blink/Core/Theme.h"

#include <windows.h>

#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace blink::app {

#ifndef BLINK_VERSION_WSTR
#define BLINK_VERSION_WSTR L"2.9.23"
#endif
inline constexpr const wchar_t* kAppVersion = BLINK_VERSION_WSTR;
inline constexpr const wchar_t* kAppBuildTimestamp = L"202701010518";

enum class UpdateVersionRelation : uint8_t {
    Unknown = 0,          // 未检测
    Checking = 1,         // 检测中…
    NewerAvailable = 2,   // 发现新版（渠道版本 > 当前运行版本）
    UpToDate = 3,         // 已是最新（渠道版本 == 当前运行版本）
    OlderThanCurrent = 4, // 旧于当前（渠道版本 < 当前运行版本）
    CheckFailed = 5       // 检测失败 / 暂不可用
};

const wchar_t* UpdateRelationBadgeText(UpdateVersionRelation rel) noexcept;

struct UpdateCheckResult {
    bool ok = false;
    bool has_update = false;
    std::wstring latest_version;
    std::wstring build_timestamp; // Optional 12-digit YYYYMMDDHHMM parsed from Blink-<ver>-<ts>.exe
    std::wstring download_url;
    std::wstring sha256;
    std::wstring release_notes;
    std::wstring resolved_node;   // e.g. L"GitHub 官方", L"EdgeOne 镜像", L"官方网站"
    std::wstring error;
};

struct ChannelUpdateStatus {
    core::UpdateChannel channel = core::UpdateChannel::GitHub;
    UpdateVersionRelation relation = UpdateVersionRelation::Unknown;
    UpdateCheckResult result;
    uint32_t elapsed_ms = 0;
};

struct MultiChannelUpdateReport {
    ChannelUpdateStatus channels[3]; // [0]=GitHub, [1]=GitHubMirror, [2]=OfficialSite
    core::UpdateChannel preferred_channel = core::UpdateChannel::GitHubMirror;

    const ChannelUpdateStatus& ForChannel(core::UpdateChannel ch) const noexcept {
        const size_t idx = static_cast<size_t>(ch) < 3 ? static_cast<size_t>(ch) : 1;
        return channels[idx];
    }

    bool AnyChannelHasUpdate(core::UpdateChannel* out_best_channel = nullptr) const noexcept;
};

struct UpdateEndpointOverrides {
    std::wstring github_api_url;
    std::wstring github_atom_url;
    std::wstring github_raw_base_url;
    std::vector<std::pair<std::wstring, std::wstring>> mirror_nodes; // {display_label, mirror_base_url}
    std::wstring official_base_url;
};

// Validates dotted semantic version strings ("2.9.22", "v2.9.22") and rejects HTML/garbage tokens.
bool IsValidSemVerString(const std::wstring& v) noexcept;

// Compares dotted semantic versions (e.g. "2.3.0" vs "2.2.0", ignoring leading 'v'/'V').
bool IsNewerVersion(const std::wstring& candidate, const std::wstring& current);

// Compares semantic version + optional 12-digit build timestamp (>0 newer, 0 equal, <0 older).
int CompareBlinkVersionAndBuild(const std::wstring& candidate_ver,
                                const std::wstring& candidate_ts,
                                const std::wstring& current_ver,
                                const std::wstring& current_ts = L"") noexcept;

UpdateVersionRelation ClassifyVersionAgainstCurrent(const UpdateCheckResult& res,
                                                    const std::wstring& current_ver = kAppVersion,
                                                    const std::wstring& current_ts = kAppBuildTimestamp) noexcept;

std::wstring NormalizeMirrorBaseUrl(const std::wstring& raw);
std::wstring BuildMirroredAssetUrl(const std::wstring& raw_github_url, const std::wstring& mirror_base_url);

// Pure feed parser exposed for deterministic unit tests (handles latest.json and GitHub Releases API JSON).
UpdateCheckResult ParseUpdateFeedJsonText(const std::string& body,
                                          const std::wstring& current_ver = kAppVersion,
                                          const std::wstring& current_ts = kAppBuildTimestamp);

// Verifies valid Windows PE ('MZ' + IMAGE_NT_HEADERS 'PE\0\0') magic bytes before self-replacement.
bool HasValidPeExecutableHeader(const void* data, size_t len) noexcept;
bool VerifyDownloadedPeFile(const std::wstring& file_path) noexcept;

// Probes a single update channel synchronously.
ChannelUpdateStatus CheckSingleChannelUpdateSync(core::UpdateChannel channel,
                                                 const std::wstring& custom_official_url = L"",
                                                 const UpdateEndpointOverrides* overrides = nullptr);

// Probes all 3 update channels (GitHub, GitHub Mirror, Official Site) concurrently in parallel threads.
MultiChannelUpdateReport CheckAllUpdateChannelsSync(core::UpdateChannel preferred_channel,
                                                    const std::wstring& custom_official_url = L"",
                                                    const UpdateEndpointOverrides* overrides = nullptr);

// Backward-compatible single-channel check helper (uses selected UpdateChannel).
UpdateCheckResult CheckForUpdateSync(const std::wstring& custom_feed_url,
                                     core::UpdateChannel channel = core::UpdateChannel::GitHubMirror);

// Downloads new Blink.exe (with mirror failover & PE + SHA-256 verification), renames running exe to .old,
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

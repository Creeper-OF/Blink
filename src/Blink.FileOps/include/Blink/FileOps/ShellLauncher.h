#pragma once

#include <cstdint>
#include <string>
#include <windows.h>

namespace blink::ops {

struct ShellLaunchOutcome {
    bool ok = false;
    bool user_cancelled = false;
    bool retried_runas = false;
    uint32_t win32_error = 0;
    std::wstring message;
};

// Returns true for file extensions that support "Run as administrator" (.exe, .msi, .bat, .cmd, .ps1, .msc, .lnk, .reg, .com).
bool CanRunAsAdminExtension(const std::wstring& path_or_ext) noexcept;

// Fast (<0.1ms, zero full-file read) inspection of PE RT_MANIFEST (<requestedExecutionLevel level="requireAdministrator">)
// and .lnk ShellLinkHeader SLDF_RUNAS_USER / .msc snap-in elevation requirement.
bool DoesExecutableRequireElevation(const std::wstring& file_path) noexcept;

// Builds the appropriate verb-compatible executable + parameters for explicit "runas" elevation
// (transparently mapping .msi -> msiexec.exe /i, .ps1 -> powershell.exe -File, .reg -> regedit.exe).
void BuildAdminLaunchTarget(const std::wstring& file_path,
                            std::wstring& out_target_file,
                            std::wstring& out_parameters);

// Executes a local file or installer with full STA COM initialization, SEE_MASK_NOASYNC | SEE_MASK_UNICODE,
// foreground activation permission handoff, and automatic UAC "runas" fallback on ERROR_ELEVATION_REQUIRED
// or requireAdministrator manifest failures.
// Must be called on the STA thread owning owner_hwnd (for local paths) or a dedicated STA thread (with owner_hwnd = nullptr for slow network mounts).
ShellLaunchOutcome ExecuteShellLaunchSync(HWND owner_hwnd,
                                          const std::wstring& file_path,
                                          const std::wstring& working_dir = L"",
                                          bool force_runas = false);

// Thread-safe single-flight tracker preventing frantic repeated double-clicks during Windows Defender / SmartScreen
// scanning of huge 300+ MB installers from spawning concurrent full-file signature scans.
bool TryAcquireSingleFlightLaunch(const std::wstring& file_path, uint64_t cooldown_ms = 12000);
void ReleaseSingleFlightLaunch(const std::wstring& file_path);

} // namespace blink::ops

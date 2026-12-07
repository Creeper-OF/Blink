#pragma once

#include <cstdint>
#include <string>
#include <windows.h>

namespace blink::core {

// Enables or disables full-trace file logging (%LOCALAPPDATA%\BlinkV2\logs\blink_YYYYMMDD_HHMMSS.log).
// Automatically rotates old log files (keeps latest 5). Safe to call from any thread.
void SetFullLogEnabled(bool enabled);
bool IsFullLogEnabled() noexcept;

// Returns the directory (%LOCALAPPDATA%\BlinkV2\logs) and current active log file path.
std::wstring GetLogDirectory();
std::wstring GetCurrentLogFilePath();

// Writes a crash-safe, immediately-flushed timestamped UTF-8 line:
//   [HH:MM:SS.mmm][tid=1234][CATEGORY] message
void LogLine(const wchar_t* category, const std::wstring& msg);

// Tracks the current UI thread operation so the Watchdog thread can report the EXACT
// function/message the UI thread was stuck inside if Blink freezes!
void EnterUiScope(const wchar_t* scope_name) noexcept;
void LeaveUiScope(const wchar_t* prev_scope, uint64_t enter_tick) noexcept;

struct UiScopeGuard {
    const wchar_t* prev = nullptr;
    uint64_t t0 = 0;
    bool active = false;
    explicit UiScopeGuard(const wchar_t* name) noexcept {
        if (IsFullLogEnabled()) {
            active = true;
            t0 = GetTickCount64();
            EnterUiScope(name);
        }
    }
    ~UiScopeGuard() noexcept {
        if (active) LeaveUiScope(prev, t0);
    }
};

// Starts/stops a background UI freeze Watchdog thread that pings main_hwnd every 500ms.
// If the UI thread fails to respond within 500ms, immediately flushes a [WATCHDOG] alert
// containing the exact last UI scope and elapsed hang duration to the log file.
void StartUiWatchdog(HWND main_hwnd);
void StopUiWatchdog();

// Records the latest remote/network operation for Watchdog freeze reports.
void SetLastRemoteOp(const std::wstring& op);

} // namespace blink::core

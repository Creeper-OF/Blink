#pragma once

#include <windows.h>

namespace blink::app {

// Runs the isolated Win10 classic context menu / system properties sub-mode
// inside a child Blink.exe --shell-host process (eliminates BlinkShellHost.exe dependency).
int RunEmbeddedShellHost(int argc, LPWSTR* argv);

// Runs the elevated NTFS MFT full-disk index builder inside a child
// Blink.exe --index-build --out <path> process (eliminates BlinkIndexService.exe dependency).
int RunEmbeddedIndexBuild(int argc, LPWSTR* argv);

} // namespace blink::app

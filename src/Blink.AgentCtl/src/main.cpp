#include "Blink/Agent/AgentBridge.h"

#include <iostream>
#include <string>
#include <vector>
#include <windows.h>

namespace {

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                                      nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                        out.data(), n, nullptr, nullptr);
    return out;
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);

    // Fast, disk-free SSH_ASKPASS responder for Blink's SFTP password authentication
    wchar_t ask_mode[8]{};
    if (GetEnvironmentVariableW(L"BLINK_SSH_ASKPASS_MODE", ask_mode, static_cast<DWORD>(std::size(ask_mode))) > 0 &&
        wcscmp(ask_mode, L"1") == 0) {
        wchar_t pw[1024]{};
        const DWORD n = GetEnvironmentVariableW(L"BLINK_SSH_PASS", pw, static_cast<DWORD>(std::size(pw)));
        if (n > 0 && n < std::size(pw)) {
            std::cout << WideToUtf8(std::wstring(pw, n)) << "\n";
            std::cout.flush();
            SecureZeroMemory(pw, sizeof(pw));
            return 0;
        }
        return 1;
    }

    std::vector<std::wstring> args;
    if (argc > 1) {
        args.reserve(static_cast<size_t>(argc - 1));
        for (int i = 1; i < argc; ++i) {
            args.emplace_back(argv[i]);
        }
    }
    return blink::agent::RunAgentCli(args);
}

#include "Blink/Agent/AgentBridge.h"
#include "Blink/Core/FileBrowser.h"
#include "Blink/Core/FolderSizeScanner.h"
#include "Blink/Core/Settings.h"

#include <bcrypt.h>
#include <fcntl.h>
#include <io.h>
#include <shlobj.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <sstream>

namespace blink::agent {

namespace {

#ifndef BLINK_VERSION_WSTR
#define BLINK_VERSION_WSTR L"2.9.22"
#endif

std::string WideToUtf8(std::wstring_view w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                                      nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                        out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring Utf8ToWide(std::string_view s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::string LowerAscii(std::string_view sv) {
    std::string out(sv);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

void AppendUtf8Codepoint(std::string& out, uint32_t cp) {
    if (cp <= 0x7Fu) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FFu) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0xFFFFu) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0x10FFFFu) {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

class Rfc8259Parser {
public:
    explicit Rfc8259Parser(std::string_view src) : src_(src) {}

    bool ParseRoot(JsonValue& out, std::string& err) {
        SkipWs();
        if (!ParseVal(out, 0, err)) return false;
        SkipWs();
        if (pos_ != src_.size()) {
            err = "Unexpected trailing token at offset " + std::to_string(pos_);
            return false;
        }
        return true;
    }

private:
    std::string_view src_;
    size_t pos_ = 0;

    void SkipWs() noexcept {
        while (pos_ < src_.size()) {
            const char c = src_[pos_];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') ++pos_;
            else break;
        }
    }

    bool ParseHex4(uint16_t& out) noexcept {
        if (pos_ + 4 > src_.size()) return false;
        uint16_t v = 0;
        for (size_t i = 0; i < 4; ++i) {
            const char c = src_[pos_ + i];
            v <<= 4;
            if (c >= '0' && c <= '9') v |= static_cast<uint16_t>(c - '0');
            else if (c >= 'a' && c <= 'f') v |= static_cast<uint16_t>(10 + c - 'a');
            else if (c >= 'A' && c <= 'F') v |= static_cast<uint16_t>(10 + c - 'A');
            else return false;
        }
        pos_ += 4;
        out = v;
        return true;
    }

    bool ParseStr(std::string& out, std::string& err) {
        if (pos_ >= src_.size() || src_[pos_] != '"') {
            err = "Expected '\"'";
            return false;
        }
        ++pos_;
        out.clear();
        while (pos_ < src_.size()) {
            const unsigned char uc = static_cast<unsigned char>(src_[pos_++]);
            if (uc == '"') return true;
            if (uc < 0x20u) {
                err = "Unescaped control character in JSON string";
                return false;
            }
            if (uc == '\\') {
                if (pos_ >= src_.size()) {
                    err = "Truncated escape sequence";
                    return false;
                }
                const char esc = src_[pos_++];
                switch (esc) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'u': {
                        uint16_t u1 = 0;
                        if (!ParseHex4(u1)) {
                            err = "Invalid \\uXXXX hex escape";
                            return false;
                        }
                        uint32_t cp = u1;
                        if (u1 >= 0xD800u && u1 <= 0xDBFFu) {
                            if (pos_ + 6 <= src_.size() && src_[pos_] == '\\' && src_[pos_ + 1] == 'u') {
                                const size_t save_p = pos_;
                                pos_ += 2;
                                uint16_t u2 = 0;
                                if (ParseHex4(u2) && u2 >= 0xDC00u && u2 <= 0xDFFFu) {
                                    cp = 0x10000u + ((static_cast<uint32_t>(u1 - 0xD800u) << 10) |
                                                     static_cast<uint32_t>(u2 - 0xDC00u));
                                } else {
                                    pos_ = save_p;
                                    cp = 0xFFFDu;
                                }
                            } else {
                                cp = 0xFFFDu;
                            }
                        } else if (u1 >= 0xDC00u && u1 <= 0xDFFFu) {
                            cp = 0xFFFDu;
                        }
                        AppendUtf8Codepoint(out, cp);
                        break;
                    }
                    default:
                        err = "Invalid JSON escape character";
                        return false;
                }
            } else {
                out.push_back(static_cast<char>(uc));
            }
        }
        err = "Unterminated JSON string";
        return false;
    }

    bool ParseNum(JsonValue& out, std::string& err) {
        const size_t start = pos_;
        if (pos_ < src_.size() && src_[pos_] == '-') ++pos_;
        if (pos_ >= src_.size() || src_[pos_] < '0' || src_[pos_] > '9') {
            err = "Invalid number";
            return false;
        }
        if (src_[pos_] == '0') {
            ++pos_;
        } else {
            while (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9') ++pos_;
        }
        bool is_float = false;
        if (pos_ < src_.size() && src_[pos_] == '.') {
            is_float = true;
            ++pos_;
            if (pos_ >= src_.size() || src_[pos_] < '0' || src_[pos_] > '9') {
                err = "Invalid fraction in number";
                return false;
            }
            while (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9') ++pos_;
        }
        if (pos_ < src_.size() && (src_[pos_] == 'e' || src_[pos_] == 'E')) {
            is_float = true;
            ++pos_;
            if (pos_ < src_.size() && (src_[pos_] == '+' || src_[pos_] == '-')) ++pos_;
            if (pos_ >= src_.size() || src_[pos_] < '0' || src_[pos_] > '9') {
                err = "Invalid exponent in number";
                return false;
            }
            while (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9') ++pos_;
        }
        out = JsonValue{};
        out.kind = JsonKind::Number;
        out.raw_token.assign(src_.substr(start, pos_ - start));
        char* endp = nullptr;
        out.num_val = std::strtod(out.raw_token.c_str(), &endp);
        if (!is_float) {
            char* iend = nullptr;
            const long long iv = std::strtoll(out.raw_token.c_str(), &iend, 10);
            if (iend && *iend == '\0') {
                out.int_val = static_cast<int64_t>(iv);
                out.is_int = true;
            }
        }
        if (!out.is_int) {
            out.int_val = static_cast<int64_t>(out.num_val);
        }
        return true;
    }

    bool ParseVal(JsonValue& out, int depth, std::string& err) {
        if (depth > 64) {
            err = "Maximum JSON nesting depth exceeded";
            return false;
        }
        SkipWs();
        if (pos_ >= src_.size()) {
            err = "Unexpected end of JSON";
            return false;
        }
        const char c = src_[pos_];
        if (c == '"') {
            out = JsonValue{};
            out.kind = JsonKind::String;
            return ParseStr(out.str_val, err);
        }
        if (c == '{') {
            ++pos_;
            out = JsonValue{};
            out.kind = JsonKind::Object;
            SkipWs();
            if (pos_ < src_.size() && src_[pos_] == '}') {
                ++pos_;
                return true;
            }
            while (true) {
                SkipWs();
                std::string key;
                if (!ParseStr(key, err)) return false;
                SkipWs();
                if (pos_ >= src_.size() || src_[pos_] != ':') {
                    err = "Expected ':' after object key";
                    return false;
                }
                ++pos_;
                JsonValue val;
                if (!ParseVal(val, depth + 1, err)) return false;
                out.obj_val.emplace_back(std::move(key), std::move(val));
                SkipWs();
                if (pos_ < src_.size() && src_[pos_] == ',') {
                    ++pos_;
                    continue;
                }
                if (pos_ < src_.size() && src_[pos_] == '}') {
                    ++pos_;
                    return true;
                }
                err = "Expected ',' or '}' in object";
                return false;
            }
        }
        if (c == '[') {
            ++pos_;
            out = JsonValue{};
            out.kind = JsonKind::Array;
            SkipWs();
            if (pos_ < src_.size() && src_[pos_] == ']') {
                ++pos_;
                return true;
            }
            while (true) {
                JsonValue elem;
                if (!ParseVal(elem, depth + 1, err)) return false;
                out.arr_val.push_back(std::move(elem));
                SkipWs();
                if (pos_ < src_.size() && src_[pos_] == ',') {
                    ++pos_;
                    continue;
                }
                if (pos_ < src_.size() && src_[pos_] == ']') {
                    ++pos_;
                    return true;
                }
                err = "Expected ',' or ']' in array";
                return false;
            }
        }
        if (c == 't' && src_.substr(pos_, 4) == "true") {
            pos_ += 4;
            out = JsonValue{};
            out.kind = JsonKind::Bool;
            out.bool_val = true;
            out.raw_token = "true";
            return true;
        }
        if (c == 'f' && src_.substr(pos_, 5) == "false") {
            pos_ += 5;
            out = JsonValue{};
            out.kind = JsonKind::Bool;
            out.bool_val = false;
            out.raw_token = "false";
            return true;
        }
        if (c == 'n' && src_.substr(pos_, 4) == "null") {
            pos_ += 4;
            out = JsonValue{};
            out.kind = JsonKind::Null;
            out.raw_token = "null";
            return true;
        }
        if (c == '-' || (c >= '0' && c <= '9')) {
            return ParseNum(out, err);
        }
        err = "Unexpected character in JSON";
        return false;
    }
};

std::string SerializeJsonId(const JsonValue* id_val) {
    if (!id_val || id_val->kind == JsonKind::Null) return "null";
    if (id_val->kind == JsonKind::String) return "\"" + JsonEscape(id_val->str_val) + "\"";
    if (id_val->kind == JsonKind::Number && !id_val->raw_token.empty()) return id_val->raw_token;
    if (id_val->kind == JsonKind::Number) return std::to_string(id_val->int_val);
    return "null";
}

std::string MakeJsonRpcError(const std::string& id_raw, int code, std::string_view message) {
    return "{\"jsonrpc\":\"2.0\",\"id\":" + id_raw +
           ",\"error\":{\"code\":" + std::to_string(code) +
           ",\"message\":\"" + JsonEscape(message) + "\"}}";
}

std::wstring ExpandEnvVarsWide(const std::wstring& raw) {
    if (raw.find(L'%') == std::wstring::npos) return raw;
    const DWORD needed = ExpandEnvironmentStringsW(raw.c_str(), nullptr, 0);
    if (needed == 0 || needed > 32768) return raw;
    std::wstring out(static_cast<size_t>(needed), L'\0');
    const DWORD got = ExpandEnvironmentStringsW(raw.c_str(), out.data(), needed);
    if (got == 0) return raw;
    while (!out.empty() && out.back() == L'\0') out.pop_back();
    return out;
}

std::string FormatFileTimeIso8601(uint64_t ft64) {
    if (ft64 == 0) return {};
    FILETIME ft{};
    ft.dwLowDateTime = static_cast<DWORD>(ft64 & 0xFFFFFFFFULL);
    ft.dwHighDateTime = static_cast<DWORD>((ft64 >> 32) & 0xFFFFFFFFULL);
    SYSTEMTIME st{};
    if (!FileTimeToSystemTime(&ft, &st)) return {};
    char buf[32]{};
    std::snprintf(buf, sizeof(buf), "%04u-%02u-%02uT%02u:%02u:%02uZ",
                  st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    return buf;
}

uint64_t FileTimeToU64(const FILETIME& ft) noexcept {
    return (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
}

bool ComputeFileSha256Utf8(const std::wstring& path, std::string& out_hex, uint64_t max_bytes = 512ULL * 1024 * 1024) {
    HANDLE hf = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER fsz{};
    if (!GetFileSizeEx(hf, &fsz) || static_cast<uint64_t>(fsz.QuadPart) > max_bytes) {
        CloseHandle(hf);
        return false;
    }

    BCRYPT_ALG_HANDLE hAlg = nullptr;
    BCRYPT_HASH_HANDLE hHash = nullptr;
    bool ok = false;
    if (BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_SHA256_ALGORITHM, nullptr, 0))) {
        DWORD obj_len = 0, cb = 0;
        if (BCRYPT_SUCCESS(BCryptGetProperty(hAlg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&obj_len), sizeof(obj_len), &cb, 0))) {
            std::vector<UCHAR> obj(obj_len);
            if (BCRYPT_SUCCESS(BCryptCreateHash(hAlg, &hHash, obj.data(), obj_len, nullptr, 0, 0))) {
                std::vector<UCHAR> buf(65536);
                DWORD got = 0;
                bool read_ok = true;
                while (ReadFile(hf, buf.data(), static_cast<DWORD>(buf.size()), &got, nullptr) && got > 0) {
                    if (!BCRYPT_SUCCESS(BCryptHashData(hHash, buf.data(), got, 0))) { read_ok = false; break; }
                }
                UCHAR digest[32]{};
                if (read_ok && BCRYPT_SUCCESS(BCryptFinishHash(hHash, digest, sizeof(digest), 0))) {
                    static constexpr char kHex[] = "0123456789abcdef";
                    out_hex.clear();
                    out_hex.reserve(64);
                    for (UCHAR b : digest) {
                        out_hex.push_back(kHex[(b >> 4) & 0xF]);
                        out_hex.push_back(kHex[b & 0xF]);
                    }
                    ok = true;
                }
                BCryptDestroyHash(hHash);
            }
        }
        BCryptCloseAlgorithmProvider(hAlg, 0);
    }
    CloseHandle(hf);
    return ok;
}

bool ComputeMemorySha256Utf8(const void* data, size_t len, std::string& out_hex) {
    BCRYPT_ALG_HANDLE hAlg = nullptr;
    BCRYPT_HASH_HANDLE hHash = nullptr;
    bool ok = false;
    if (BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_SHA256_ALGORITHM, nullptr, 0))) {
        DWORD obj_len = 0, cb = 0;
        if (BCRYPT_SUCCESS(BCryptGetProperty(hAlg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&obj_len), sizeof(obj_len), &cb, 0))) {
            std::vector<UCHAR> obj(obj_len);
            if (BCRYPT_SUCCESS(BCryptCreateHash(hAlg, &hHash, obj.data(), obj_len, nullptr, 0, 0))) {
                UCHAR digest[32]{};
                if (BCRYPT_SUCCESS(BCryptHashData(hHash, static_cast<PUCHAR>(const_cast<void*>(data)), static_cast<ULONG>(len), 0)) &&
                    BCRYPT_SUCCESS(BCryptFinishHash(hHash, digest, sizeof(digest), 0))) {
                    static constexpr char kHex[] = "0123456789abcdef";
                    out_hex.clear();
                    out_hex.reserve(64);
                    for (UCHAR b : digest) {
                        out_hex.push_back(kHex[(b >> 4) & 0xF]);
                        out_hex.push_back(kHex[b & 0xF]);
                    }
                    ok = true;
                }
                BCryptDestroyHash(hHash);
            }
        }
        BCryptCloseAlgorithmProvider(hAlg, 0);
    }
    return ok;
}

// Resolves sftp://..., webdav://..., or remote://<profile_name>/<remote_path> against configured profiles.
bool TryResolveAgentRemoteTarget(const std::wstring& raw_input,
                                 const std::vector<remote::RemoteProfile>& profiles,
                                 int& out_idx,
                                 std::wstring& out_remote_path) {
    out_idx = -1;
    out_remote_path.clear();
    if (raw_input.empty()) return false;

    const std::wstring low = core::ToLowerFast(raw_input);
    const bool is_named_scheme =
        (low.rfind(L"remote://", 0) == 0) ||
        (low.rfind(L"blink-remote://", 0) == 0);
    if (is_named_scheme) {
        const size_t pfx = (low.rfind(L"remote://", 0) == 0) ? 9 : 15;
        const std::wstring rest = raw_input.substr(pfx);
        const size_t slash = rest.find_first_of(L"/\\");
        const std::wstring prof_name = (slash == std::wstring::npos) ? rest : rest.substr(0, slash);
        const std::wstring sub = (slash == std::wstring::npos) ? L"/" : rest.substr(slash);
        const std::wstring low_name = core::ToLowerFast(prof_name);
        for (size_t i = 0; i < profiles.size(); ++i) {
            if (core::ToLowerFast(profiles[i].name) == low_name) {
                out_idx = static_cast<int>(i);
                out_remote_path = remote::NormalizeRemotePath(sub);
                return true;
            }
        }
        return false;
    }

    if (remote::IsRemoteLocationUri(raw_input)) {
        return remote::TryParseRemoteLocationUri(raw_input, profiles, -1, out_idx, out_remote_path);
    }
    return false;
}

const char* ProtocolLabelUtf8(remote::RemoteProtocol proto) noexcept {
    switch (proto) {
        case remote::RemoteProtocol::WebDav: return "WebDAV";
        case remote::RemoteProtocol::Sftp:   return "SFTP";
        case remote::RemoteProtocol::Smb:    return "SMB";
        default:                             return "WebDAV";
    }
}

std::wstring GetBlinkAppDataDir() {
    PWSTR appdata = nullptr;
    std::wstring dir;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &appdata)) && appdata) {
        dir = std::wstring(appdata) + L"\\BlinkV2";
        CoTaskMemFree(appdata);
        CreateDirectoryW(dir.c_str(), nullptr);
        return dir;
    }
    wchar_t tmp[MAX_PATH]{};
    const DWORD n = GetTempPathW(MAX_PATH, tmp);
    if (n > 0 && n < MAX_PATH) return std::wstring(tmp, n);
    return L".";
}

HWND FindActiveBlinkMainWindow(DWORD* out_pid = nullptr) {
    if (out_pid) *out_pid = 0;
    struct SearchCtx {
        HWND best_visible = nullptr;
        HWND best_any = nullptr;
    } sctx;

    EnumWindows([](HWND w, LPARAM lp) -> BOOL {
        auto* c = reinterpret_cast<SearchCtx*>(lp);
        wchar_t cls[64]{};
        if (GetClassNameW(w, cls, static_cast<int>(std::size(cls))) > 0 &&
            wcscmp(cls, L"BlinkV2MainWindowClass") == 0) {
            if (IsWindowVisible(w) && !c->best_visible) {
                c->best_visible = w;
            }
            if (!c->best_any) {
                c->best_any = w;
            }
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&sctx));

    HWND chosen = sctx.best_visible ? sctx.best_visible : sctx.best_any;
    if (chosen && out_pid) {
        GetWindowThreadProcessId(chosen, out_pid);
    }
    return chosen;
}

bool TryLaunchSiblingBlinkGui(const std::wstring& extra_args, DWORD wait_ms = 2500) {
    wchar_t self_exe[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, self_exe, MAX_PATH) == 0) return false;
    std::wstring exe_path(self_exe);
    const std::wstring low_self = core::ToLowerFast(exe_path);
    if (low_self.size() >= 12 && low_self.rfind(L"blinkctl.exe") == low_self.size() - 12) {
        const std::wstring dir = core::ParentDirectoryPath(exe_path);
        const std::wstring cand = core::JoinPath(dir, L"Blink.exe");
        if (GetFileAttributesW(cand.c_str()) != INVALID_FILE_ATTRIBUTES) {
            exe_path = cand;
        } else {
            return false;
        }
    }
    std::wstring cmd = L"\"" + exe_path + L"\"";
    if (!extra_args.empty()) cmd += L" " + extra_args;

    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe_path.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
        return false;
    }
    WaitForInputIdle(pi.hProcess, wait_ms);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

std::string DecodeTextBufferToUtf8(const std::string& raw_bytes, std::string& out_encoding, bool& out_is_binary) {
    out_is_binary = false;
    out_encoding = "utf-8";
    if (raw_bytes.empty()) return {};

    const auto* b = reinterpret_cast<const uint8_t*>(raw_bytes.data());
    const size_t n = raw_bytes.size();

    // UTF-8 BOM
    if (n >= 3 && b[0] == 0xEF && b[1] == 0xBB && b[2] == 0xBF) {
        out_encoding = "utf-8-bom";
        return raw_bytes.substr(3);
    }
    // UTF-16LE BOM
    if (n >= 2 && b[0] == 0xFF && b[1] == 0xFE) {
        out_encoding = "utf-16le";
        const size_t wchars = (n - 2) / 2;
        std::wstring ws(wchars, L'\0');
        if (wchars > 0) std::memcpy(ws.data(), b + 2, wchars * 2);
        return WideToUtf8(ws);
    }
    // UTF-16BE BOM
    if (n >= 2 && b[0] == 0xFE && b[1] == 0xFF) {
        out_encoding = "utf-16be";
        const size_t wchars = (n - 2) / 2;
        std::wstring ws(wchars, L'\0');
        for (size_t i = 0; i < wchars; ++i) {
            ws[i] = static_cast<wchar_t>((static_cast<uint16_t>(b[2 + i * 2]) << 8) |
                                         static_cast<uint16_t>(b[2 + i * 2 + 1]));
        }
        return WideToUtf8(ws);
    }

    // Check first 4 KB for binary null bytes
    const size_t probe_n = std::min<size_t>(n, 4096);
    for (size_t i = 0; i < probe_n; ++i) {
        if (b[i] == 0) {
            out_is_binary = true;
            out_encoding = "binary";
            return {};
        }
    }

    // Validate UTF-8 or fallback to ACP/GBK on localized Windows files
    const int wlen = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                         raw_bytes.data(), static_cast<int>(raw_bytes.size()),
                                         nullptr, 0);
    if (wlen > 0) {
        out_encoding = "utf-8";
        return raw_bytes;
    }

    const int acp_len = MultiByteToWideChar(CP_ACP, 0, raw_bytes.data(), static_cast<int>(raw_bytes.size()), nullptr, 0);
    if (acp_len > 0) {
        std::wstring ws(static_cast<size_t>(acp_len), L'\0');
        MultiByteToWideChar(CP_ACP, 0, raw_bytes.data(), static_cast<int>(raw_bytes.size()), ws.data(), acp_len);
        out_encoding = "ansi-acp";
        return WideToUtf8(ws);
    }
    return raw_bytes;
}

std::string BuildMcpToolsListJson() {
    std::ostringstream s;
    s << "{\"tools\":["
      << "{\"name\":\"blink_status\","
      << "\"description\":\"Get Blink version, BLK6 MFT/USN index status, fixed disk drives, and running Blink GUI window state.\","
      << "\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"

      << "{\"name\":\"blink_find\","
      << "\"description\":\"Sub-millisecond file and folder search powered by BLK6 index (supports Chinese Pinyin initials and ext: filters, with automatic live-walk fallback when root is specified).\","
      << "\"inputSchema\":{\"type\":\"object\",\"properties\":{"
      << "\"query\":{\"type\":\"string\",\"description\":\"Filename keyword, Chinese Pinyin initials, or ext:cpp;h filter\"},"
      << "\"root\":{\"type\":\"string\",\"description\":\"Optional directory prefix filter (e.g. D:\\\\Work)\"},"
      << "\"dirs_only\":{\"type\":\"boolean\"},"
      << "\"files_only\":{\"type\":\"boolean\"},"
      << "\"limit\":{\"type\":\"integer\",\"description\":\"Max hits (1..1000, default 100)\"}"
      << "},\"required\":[\"query\"]}},"

      << "{\"name\":\"blink_tree_size\","
      << "\"description\":\"Instant subfolder disk usage breakdown under a target directory.\","
      << "\"inputSchema\":{\"type\":\"object\",\"properties\":{"
      << "\"root\":{\"type\":\"string\",\"description\":\"Target local directory path\"},"
      << "\"top\":{\"type\":\"integer\",\"description\":\"Top N largest children (1..200, default 30)\"}"
      << "},\"required\":[\"root\"]}},"

      << "{\"name\":\"blink_list_dir\","
      << "\"description\":\"Live directory enumeration for any local path or configured remote storage URI (sftp://..., webdav://..., or remote://<profile_name>/path).\","
      << "\"inputSchema\":{\"type\":\"object\",\"properties\":{"
      << "\"path\":{\"type\":\"string\",\"description\":\"Local directory path or remote URI\"},"
      << "\"show_hidden\":{\"type\":\"boolean\"},"
      << "\"dirs_only\":{\"type\":\"boolean\"},"
      << "\"files_only\":{\"type\":\"boolean\"},"
      << "\"pattern\":{\"type\":\"string\",\"description\":\"Optional case-insensitive filename substring filter\"},"
      << "\"sort_by\":{\"type\":\"string\",\"enum\":[\"name\",\"size\",\"modified\"]},"
      << "\"descending\":{\"type\":\"boolean\"},"
      << "\"limit\":{\"type\":\"integer\",\"description\":\"Max entries to return (1..2000, default 200)\"}"
      << "},\"required\":[\"path\"]}},"

      << "{\"name\":\"blink_stat\","
      << "\"description\":\"Inspect detailed file or directory attributes, timestamps, and optional SHA-256 checksum for local or remote paths.\","
      << "\"inputSchema\":{\"type\":\"object\",\"properties\":{"
      << "\"path\":{\"type\":\"string\",\"description\":\"Local path or remote storage URI\"},"
      << "\"compute_sha256\":{\"type\":\"boolean\",\"description\":\"Compute WinCNG SHA-256 digest for files\"}"
      << "},\"required\":[\"path\"]}},"

      << "{\"name\":\"blink_read_text\","
      << "\"description\":\"Read a bounded UTF-8/UTF-16/ANSI text or source-code snippet by line range from a local or remote file (auto-rejects binary files).\","
      << "\"inputSchema\":{\"type\":\"object\",\"properties\":{"
      << "\"path\":{\"type\":\"string\",\"description\":\"Local file path or remote file URI\"},"
      << "\"start_line\":{\"type\":\"integer\",\"description\":\"1-based start line (default 1)\"},"
      << "\"max_lines\":{\"type\":\"integer\",\"description\":\"Number of lines to read (1..2000, default 200)\"},"
      << "\"max_bytes\":{\"type\":\"integer\",\"description\":\"Max bytes to sample (256..524288, default 65536)\"}"
      << "},\"required\":[\"path\"]}},"

      << "{\"name\":\"blink_list_remotes\","
      << "\"description\":\"List configured WebDAV, SFTP, and SMB remote storage profiles (sanitized without passwords) and mounted drive letters.\","
      << "\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"

      << "{\"name\":\"blink_get_workspace\","
      << "\"description\":\"Query the running Blink GUI window in real time for open tabs, split panes, active local/remote directory, and currently selected files.\","
      << "\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"

      << "{\"name\":\"blink_ui_action\","
      << "\"description\":\"Control the Blink GUI window: navigate/open a folder or remote URI, open a new tab, highlight/select a target file, trigger global search, or refresh active pane.\","
      << "\"inputSchema\":{\"type\":\"object\",\"properties\":{"
      << "\"action\":{\"type\":\"string\",\"enum\":[\"open\",\"new_tab\",\"select\",\"search\",\"refresh\"]},"
      << "\"target\":{\"type\":\"string\",\"description\":\"Target directory/file path, remote URI, or search query\"},"
      << "\"launch_if_closed\":{\"type\":\"boolean\",\"description\":\"Launch Blink.exe automatically if no window is open (default true)\"}"
      << "},\"required\":[\"action\"]}}"

      << "]}";
    return s.str();
}

} // namespace

const JsonValue* JsonValue::Find(std::string_view key) const noexcept {
    if (kind != JsonKind::Object) return nullptr;
    for (const auto& [k, v] : obj_val) {
        if (k == key) return &v;
    }
    return nullptr;
}

std::string JsonValue::GetString(std::string_view key, std::string_view def) const {
    const auto* v = Find(key);
    if (!v) return std::string(def);
    if (v->kind == JsonKind::String) return v->str_val;
    if (v->kind == JsonKind::Number && !v->raw_token.empty()) return v->raw_token;
    if (v->kind == JsonKind::Bool) return v->bool_val ? "true" : "false";
    return std::string(def);
}

int64_t JsonValue::GetInt(std::string_view key, int64_t def) const noexcept {
    const auto* v = Find(key);
    if (!v) return def;
    if (v->kind == JsonKind::Number) return v->int_val;
    if (v->kind == JsonKind::String && !v->str_val.empty()) {
        char* endp = nullptr;
        const long long parsed = std::strtoll(v->str_val.c_str(), &endp, 10);
        if (endp && *endp == '\0') return static_cast<int64_t>(parsed);
    }
    return def;
}

bool JsonValue::GetBool(std::string_view key, bool def) const noexcept {
    const auto* v = Find(key);
    if (!v) return def;
    if (v->kind == JsonKind::Bool) return v->bool_val;
    if (v->kind == JsonKind::Number) return v->int_val != 0;
    if (v->kind == JsonKind::String) {
        const std::string low = LowerAscii(v->str_val);
        if (low == "true" || low == "1" || low == "yes") return true;
        if (low == "false" || low == "0" || low == "no") return false;
    }
    return def;
}

bool ParseJson(std::string_view input, JsonValue& out, std::string* out_err) {
    // Strip UTF-8 BOM if present
    if (input.size() >= 3 &&
        static_cast<uint8_t>(input[0]) == 0xEF &&
        static_cast<uint8_t>(input[1]) == 0xBB &&
        static_cast<uint8_t>(input[2]) == 0xBF) {
        input.remove_prefix(3);
    }
    Rfc8259Parser p(input);
    std::string err;
    const bool ok = p.ParseRoot(out, err);
    if (!ok && out_err) *out_err = std::move(err);
    return ok;
}

std::string JsonEscape(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 12);
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20u) {
                    char buf[8]{};
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
    return out;
}

bool IsSafeAgentWorkspaceSnapshotPath(const std::wstring& path) {
    if (path.size() < 6 || path.find(L"..") != std::wstring::npos) return false;
    const std::wstring low = core::ToLowerFast(path);
    if (low.rfind(L".json") != low.size() - 5) return false;

    const std::wstring appdata_dir = core::ToLowerFast(GetBlinkAppDataDir());
    if (!appdata_dir.empty() && low.rfind(appdata_dir, 0) == 0) return true;

    wchar_t tmp[MAX_PATH]{};
    const DWORD tn = GetTempPathW(MAX_PATH, tmp);
    if (tn > 0 && tn < MAX_PATH) {
        const std::wstring low_tmp = core::ToLowerFast(std::wstring(tmp, tn));
        if (!low_tmp.empty() && low.rfind(low_tmp, 0) == 0) return true;
    }
    return false;
}

AgentContext::AgentContext(std::wstring idx_path)
    : index_path(idx_path.empty() ? core::ResolveBestIndexPath() : std::move(idx_path)) {}

bool AgentContext::EnsureIndexOpen() {
    if (index.IsOpen()) return true;
    if (index_path.empty()) index_path = core::ResolveBestIndexPath();
    return !index_path.empty() && index.Open(index_path);
}

std::vector<remote::RemoteProfile> AgentContext::EffectiveRemotes() const {
    if (has_remotes_override) return remotes_override;
    return remote::LoadRemoteProfiles();
}

bool InvokeAgentTool(const std::string& tool_name,
                     const JsonValue& args_obj,
                     AgentContext& ctx,
                     std::string& out_text_json,
                     bool& out_is_error) {
    out_is_error = false;
    out_text_json.clear();

    if (tool_name == "blink_status") {
        const bool idx_open = ctx.EnsureIndexOpen();
        DWORD win_pid = 0;
        const HWND win_hwnd = FindActiveBlinkMainWindow(&win_pid);
        const auto drives = core::EnumerateDrives();

        std::ostringstream s;
        s << "{\"version\":\"" << WideToUtf8(BLINK_VERSION_WSTR) << "\""
          << ",\"index\":{\"open\":" << (idx_open ? "true" : "false")
          << ",\"path\":\"" << JsonEscape(WideToUtf8(idx_open ? ctx.index.FilePath() : ctx.index_path)) << "\""
          << ",\"nodes\":" << (idx_open ? ctx.index.NodeCount() : 0)
          << ",\"volumes\":" << (idx_open ? ctx.index.VolumeCount() : 0)
          << ",\"mmap_open_ms\":" << (idx_open ? ctx.index.LastOpenMs() : 0.0)
          << ",\"last_usn\":" << (idx_open ? ctx.index.Header().last_usn : 0)
          << "}"
          << ",\"window\":{\"running\":" << (win_hwnd ? "true" : "false")
          << ",\"pid\":" << win_pid << "}"
          << ",\"drives\":[";
        for (size_t i = 0; i < drives.size(); ++i) {
            if (i > 0) s << ",";
            s << "{\"root\":\"" << JsonEscape(WideToUtf8(drives[i].root)) << "\""
              << ",\"label\":\"" << JsonEscape(WideToUtf8(drives[i].label)) << "\""
              << ",\"type\":\"" << JsonEscape(WideToUtf8(drives[i].type_text)) << "\""
              << ",\"total_bytes\":" << drives[i].total_bytes
              << ",\"free_bytes\":" << drives[i].free_bytes << "}";
        }
        s << "]}";
        out_text_json = s.str();
        return true;
    }

    if (tool_name == "blink_find") {
        const std::wstring query = Utf8ToWide(args_obj.GetString("query"));
        const std::wstring root = ExpandEnvVarsWide(Utf8ToWide(args_obj.GetString("root")));
        const bool dirs_only = args_obj.GetBool("dirs_only", false);
        const bool files_only = args_obj.GetBool("files_only", false);
        const uint32_t limit = static_cast<uint32_t>(std::clamp<int64_t>(args_obj.GetInt("limit", 100), 1, 1000));

        if (query.empty()) {
            out_is_error = true;
            out_text_json = "{\"error\":\"Parameter 'query' is required\"}";
            return true;
        }

        if (ctx.EnsureIndexOpen()) {
            core::BlkSearchQuery q{query, root, dirs_only, files_only, limit};
            const auto res = ctx.index.Search(q, &ctx.pool);
            std::ostringstream s;
            s << "{\"source\":\"blk6_index\""
              << ",\"total_matches\":" << res.total_matches
              << ",\"returned_count\":" << res.hits.size()
              << ",\"elapsed_ms\":" << res.elapsed_ms
              << ",\"hits\":[";
            for (size_t i = 0; i < res.hits.size(); ++i) {
                const auto& h = res.hits[i];
                const bool is_d = (h.flags & core::kBlkFlagDir) != 0;
                if (i > 0) s << ",";
                s << "{\"path\":\"" << JsonEscape(WideToUtf8(h.full_path)) << "\""
                  << ",\"name\":\"" << JsonEscape(WideToUtf8(h.name)) << "\""
                  << ",\"is_dir\":" << (is_d ? "true" : "false")
                  << ",\"size_bytes\":" << h.size_bytes
                  << ",\"modified_iso\":\"" << FormatFileTimeIso8601(h.modified_ft) << "\"}";
            }
            s << "]}";
            out_text_json = s.str();
            return true;
        }

        // Live bounded directory walk fallback when BLK6 index hasn't been built yet and root is specified
        if (!root.empty() && GetFileAttributesW(root.c_str()) != INVALID_FILE_ATTRIBUTES) {
            const auto t0 = std::chrono::steady_clock::now();
            const std::wstring q_low = core::ToLowerFast(query);
            const std::string q_ascii = LowerAscii(WideToUtf8(query));
            bool ext_mode = false;
            std::vector<std::wstring> ext_list;
            if (q_low.rfind(L"ext:", 0) == 0) {
                ext_mode = true;
                std::wstring rest = q_low.substr(4);
                size_t p = 0;
                while (p <= rest.size()) {
                    const size_t sep = rest.find_first_of(L";, ", p);
                    std::wstring tok = (sep == std::wstring::npos) ? rest.substr(p) : rest.substr(p, sep - p);
                    if (!tok.empty() && tok.front() == L'.') tok.erase(tok.begin());
                    if (!tok.empty()) ext_list.push_back(tok);
                    if (sep == std::wstring::npos) break;
                    p = sep + 1;
                }
            }

            struct WalkHit {
                std::wstring full_path;
                std::wstring name;
                bool is_dir = false;
                uint64_t size_bytes = 0;
                uint64_t modified_ft = 0;
            };
            std::vector<WalkHit> hits;
            uint32_t total_matches = 0;
            uint32_t visited = 0;
            std::vector<std::wstring> stack = {core::NormalizeDirectoryPath(root)};
            while (!stack.empty() && visited < 25000) {
                const std::wstring cur = std::move(stack.back());
                stack.pop_back();
                const auto listing = core::EnumerateDirectory(cur, true);
                for (const auto& e : listing.entries) {
                    if (++visited > 25000) break;
                    const std::wstring fp = core::JoinPath(cur, e.name);
                    if (e.is_directory && !e.is_reparse) stack.push_back(fp);
                    if (dirs_only && !e.is_directory) continue;
                    if (files_only && e.is_directory) continue;

                    bool matched = false;
                    if (ext_mode) {
                        for (const auto& x : ext_list) {
                            if (e.extension == x) { matched = true; break; }
                        }
                    } else if (e.name_lower.find(q_low) != std::wstring::npos) {
                        matched = true;
                    } else if (!q_ascii.empty()) {
                        const std::string py = core::ExtractPinyinInitialsUtf8(e.name);
                        if (!py.empty() && py.find(q_ascii) != std::string::npos) matched = true;
                    }
                    if (matched) {
                        ++total_matches;
                        if (hits.size() < limit) {
                            hits.push_back({fp, e.name, e.is_directory, e.size_bytes, e.modified_ft});
                        }
                    }
                }
            }
            const double ms = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - t0).count();
            std::ostringstream s;
            s << "{\"source\":\"live_walk\""
              << ",\"total_matches\":" << total_matches
              << ",\"returned_count\":" << hits.size()
              << ",\"elapsed_ms\":" << ms
              << ",\"hits\":[";
            for (size_t i = 0; i < hits.size(); ++i) {
                if (i > 0) s << ",";
                s << "{\"path\":\"" << JsonEscape(WideToUtf8(hits[i].full_path)) << "\""
                  << ",\"name\":\"" << JsonEscape(WideToUtf8(hits[i].name)) << "\""
                  << ",\"is_dir\":" << (hits[i].is_dir ? "true" : "false")
                  << ",\"size_bytes\":" << hits[i].size_bytes
                  << ",\"modified_iso\":\"" << FormatFileTimeIso8601(hits[i].modified_ft) << "\"}";
            }
            s << "]}";
            out_text_json = s.str();
            return true;
        }

        out_is_error = true;
        out_text_json = "{\"error\":\"BLK6 index is not built yet; pass 'root' to run live search or build the index first\"}";
        return true;
    }

    if (tool_name == "blink_tree_size") {
        const std::wstring root = ExpandEnvVarsWide(Utf8ToWide(args_obj.GetString("root")));
        const uint32_t top = static_cast<uint32_t>(std::clamp<int64_t>(args_obj.GetInt("top", 30), 1, 200));
        if (root.empty()) {
            out_is_error = true;
            out_text_json = "{\"error\":\"Parameter 'root' is required\"}";
            return true;
        }

        std::vector<core::BlkTreeSizeEntry> rows;
        std::string source = "blk6_index";
        if (ctx.EnsureIndexOpen()) {
            rows = ctx.index.TreeSizes(root, top);
        }
        if (rows.empty() && GetFileAttributesW(root.c_str()) != INVALID_FILE_ATTRIBUTES) {
            source = "live_scan";
            const auto listing = core::EnumerateDirectory(root, true);
            for (const auto& e : listing.entries) {
                const std::wstring fp = core::JoinPath(root, e.name);
                uint64_t sz = e.size_bytes;
                if (e.is_directory && !e.is_reparse) {
                    sz = core::ComputeFolderSizeRecursive(fp, nullptr, 30000);
                }
                rows.push_back({e.name, fp, sz, e.is_directory});
            }
            std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) {
                return a.size_bytes > b.size_bytes;
            });
            if (rows.size() > top) rows.resize(top);
        }

        std::ostringstream s;
        s << "{\"source\":\"" << source << "\",\"entries\":[";
        for (size_t i = 0; i < rows.size(); ++i) {
            if (i > 0) s << ",";
            s << "{\"path\":\"" << JsonEscape(WideToUtf8(rows[i].full_path)) << "\""
              << ",\"name\":\"" << JsonEscape(WideToUtf8(rows[i].name)) << "\""
              << ",\"is_dir\":" << (rows[i].is_dir ? "true" : "false")
              << ",\"size_bytes\":" << rows[i].size_bytes
              << ",\"size_human\":\"" << JsonEscape(WideToUtf8(core::FormatFileSize(rows[i].size_bytes))) << "\"}";
        }
        s << "]}";
        out_text_json = s.str();
        return true;
    }

    if (tool_name == "blink_list_dir") {
        const std::wstring raw_path = ExpandEnvVarsWide(Utf8ToWide(args_obj.GetString("path")));
        const bool show_hidden = args_obj.GetBool("show_hidden", true);
        const bool dirs_only = args_obj.GetBool("dirs_only", false);
        const bool files_only = args_obj.GetBool("files_only", false);
        const std::wstring pattern_low = core::ToLowerFast(Utf8ToWide(args_obj.GetString("pattern")));
        const std::string sort_by = LowerAscii(args_obj.GetString("sort_by", "name"));
        const bool descending = args_obj.GetBool("descending", false);
        const size_t limit = static_cast<size_t>(std::clamp<int64_t>(args_obj.GetInt("limit", 200), 1, 2000));

        if (raw_path.empty()) {
            out_is_error = true;
            out_text_json = "{\"error\":\"Parameter 'path' is required\"}";
            return true;
        }

        struct OutRow {
            std::wstring name;
            std::wstring path;
            bool is_dir = false;
            uint64_t size_bytes = 0;
            uint64_t modified_ft = 0;
        };
        std::vector<OutRow> rows;
        bool is_remote = false;
        std::wstring canonical_loc;
        double elapsed_ms = 0.0;

        const auto remotes = ctx.EffectiveRemotes();
        int ridx = -1;
        std::wstring rdir;
        if (TryResolveAgentRemoteTarget(raw_path, remotes, ridx, rdir)) {
            is_remote = true;
            const auto& prof = remotes[static_cast<size_t>(ridx)];
            const auto op = remote::RemoteList(prof, rdir);
            if (!op.ok) {
                out_is_error = true;
                out_text_json = "{\"error\":\"" + JsonEscape(WideToUtf8(op.message.empty() ? L"Remote listing failed" : op.message)) + "\"}";
                return true;
            }
            elapsed_ms = op.elapsed_ms;
            canonical_loc = remote::FormatRemoteLocationUri(prof, rdir);
            for (const auto& re : op.entries) {
                if (!show_hidden && !re.name.empty() && re.name.front() == L'.') continue;
                if (dirs_only && !re.is_directory) continue;
                if (files_only && re.is_directory) continue;
                if (!pattern_low.empty() && core::ToLowerFast(re.name).find(pattern_low) == std::wstring::npos) continue;
                rows.push_back({
                    re.name,
                    remote::FormatRemoteLocationUri(prof, re.remote_path),
                    re.is_directory,
                    re.size_bytes,
                    re.modified_ft
                });
            }
        } else {
            const std::wstring norm_dir = core::NormalizeDirectoryPath(raw_path);
            const auto listing = core::EnumerateDirectory(norm_dir, show_hidden);
            if (listing.win32_error != 0) {
                out_is_error = true;
                out_text_json = "{\"error\":\"" + JsonEscape(WideToUtf8(listing.error_message)) +
                                "\",\"win32_error\":" + std::to_string(listing.win32_error) + "}";
                return true;
            }
            elapsed_ms = listing.elapsed_ms;
            canonical_loc = listing.path;
            for (const auto& e : listing.entries) {
                if (dirs_only && !e.is_directory) continue;
                if (files_only && e.is_directory) continue;
                if (!pattern_low.empty() && e.name_lower.find(pattern_low) == std::wstring::npos) continue;
                rows.push_back({
                    e.name,
                    core::JoinPath(listing.path, e.name),
                    e.is_directory,
                    e.size_bytes,
                    e.modified_ft
                });
            }
        }

        std::sort(rows.begin(), rows.end(), [&](const OutRow& a, const OutRow& b) {
            if (a.is_dir != b.is_dir) return a.is_dir > b.is_dir;
            int cmp = 0;
            if (sort_by == "size") {
                cmp = (a.size_bytes < b.size_bytes) ? -1 : ((a.size_bytes > b.size_bytes) ? 1 : 0);
            } else if (sort_by == "modified") {
                cmp = (a.modified_ft < b.modified_ft) ? -1 : ((a.modified_ft > b.modified_ft) ? 1 : 0);
            }
            if (cmp == 0) cmp = core::CompareNaturalNames(a.name, b.name);
            return descending ? (cmp > 0) : (cmp < 0);
        });

        const size_t total_filtered = rows.size();
        if (rows.size() > limit) rows.resize(limit);

        std::ostringstream s;
        s << "{\"location\":\"" << JsonEscape(WideToUtf8(canonical_loc)) << "\""
          << ",\"is_remote\":" << (is_remote ? "true" : "false")
          << ",\"total_count\":" << total_filtered
          << ",\"returned_count\":" << rows.size()
          << ",\"elapsed_ms\":" << elapsed_ms
          << ",\"entries\":[";
        for (size_t i = 0; i < rows.size(); ++i) {
            if (i > 0) s << ",";
            s << "{\"name\":\"" << JsonEscape(WideToUtf8(rows[i].name)) << "\""
              << ",\"path\":\"" << JsonEscape(WideToUtf8(rows[i].path)) << "\""
              << ",\"is_dir\":" << (rows[i].is_dir ? "true" : "false")
              << ",\"size_bytes\":" << rows[i].size_bytes
              << ",\"modified_iso\":\"" << FormatFileTimeIso8601(rows[i].modified_ft) << "\"}";
        }
        s << "]}";
        out_text_json = s.str();
        return true;
    }

    if (tool_name == "blink_stat") {
        const std::wstring raw_path = ExpandEnvVarsWide(Utf8ToWide(args_obj.GetString("path")));
        const bool want_sha256 = args_obj.GetBool("compute_sha256", false);
        if (raw_path.empty()) {
            out_is_error = true;
            out_text_json = "{\"error\":\"Parameter 'path' is required\"}";
            return true;
        }

        const auto remotes = ctx.EffectiveRemotes();
        int ridx = -1;
        std::wstring rpath;
        if (TryResolveAgentRemoteTarget(raw_path, remotes, ridx, rpath)) {
            const auto& prof = remotes[static_cast<size_t>(ridx)];
            const std::wstring norm = remote::NormalizeRemotePath(rpath);
            if (norm == L"/") {
                std::ostringstream s;
                s << "{\"exists\":true,\"is_remote\":true,\"is_dir\":true,\"size_bytes\":0"
                  << ",\"name\":\"/\",\"path\":\"" << JsonEscape(WideToUtf8(remote::FormatRemoteLocationUri(prof, L"/"))) << "\"}";
                out_text_json = s.str();
                return true;
            }
            const size_t slash = norm.find_last_of(L'/');
            const std::wstring parent_dir = (slash == 0 || slash == std::wstring::npos) ? L"/" : norm.substr(0, slash);
            const std::wstring leaf = (slash == std::wstring::npos) ? norm : norm.substr(slash + 1);
            const auto op = remote::RemoteList(prof, parent_dir);
            if (!op.ok) {
                out_is_error = true;
                out_text_json = "{\"error\":\"" + JsonEscape(WideToUtf8(op.message)) + "\"}";
                return true;
            }
            for (const auto& re : op.entries) {
                if (re.name == leaf || core::ToLowerFast(re.name) == core::ToLowerFast(leaf)) {
                    std::string sha_hex;
                    if (want_sha256 && !re.is_directory && re.size_bytes <= 64ULL * 1024 * 1024) {
                        std::string bytes;
                        if (remote::RemoteDownloadToMemory(prof, re.remote_path, bytes, 64ULL * 1024 * 1024).ok) {
                            ComputeMemorySha256Utf8(bytes.data(), bytes.size(), sha_hex);
                        }
                    }
                    std::ostringstream s;
                    s << "{\"exists\":true,\"is_remote\":true"
                      << ",\"name\":\"" << JsonEscape(WideToUtf8(re.name)) << "\""
                      << ",\"path\":\"" << JsonEscape(WideToUtf8(remote::FormatRemoteLocationUri(prof, re.remote_path))) << "\""
                      << ",\"is_dir\":" << (re.is_directory ? "true" : "false")
                      << ",\"size_bytes\":" << re.size_bytes
                      << ",\"size_human\":\"" << JsonEscape(WideToUtf8(core::FormatFileSize(re.size_bytes))) << "\""
                      << ",\"modified_iso\":\"" << FormatFileTimeIso8601(re.modified_ft) << "\"";
                    if (!sha_hex.empty()) s << ",\"sha256\":\"" << sha_hex << "\"";
                    s << "}";
                    out_text_json = s.str();
                    return true;
                }
            }
            out_text_json = "{\"exists\":false,\"is_remote\":true,\"path\":\"" + JsonEscape(WideToUtf8(raw_path)) + "\"}";
            return true;
        }

        WIN32_FILE_ATTRIBUTE_DATA fad{};
        if (!GetFileAttributesExW(raw_path.c_str(), GetFileExInfoStandard, &fad)) {
            out_text_json = "{\"exists\":false,\"is_remote\":false,\"path\":\"" + JsonEscape(WideToUtf8(raw_path)) + "\"}";
            return true;
        }
        const uint64_t sz = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
        const bool is_dir = (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        const bool is_ro = (fad.dwFileAttributes & FILE_ATTRIBUTE_READONLY) != 0;
        const bool is_hid = (fad.dwFileAttributes & FILE_ATTRIBUTE_HIDDEN) != 0;
        const bool is_rep = (fad.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;

        std::wstring parent_d, leaf_n;
        core::SplitRevealTarget(raw_path, parent_d, leaf_n);

        std::string sha_hex;
        if (want_sha256 && !is_dir) {
            ComputeFileSha256Utf8(raw_path, sha_hex);
        }

        std::ostringstream s;
        s << "{\"exists\":true,\"is_remote\":false"
          << ",\"name\":\"" << JsonEscape(WideToUtf8(leaf_n.empty() ? raw_path : leaf_n)) << "\""
          << ",\"path\":\"" << JsonEscape(WideToUtf8(raw_path)) << "\""
          << ",\"is_dir\":" << (is_dir ? "true" : "false")
          << ",\"size_bytes\":" << sz
          << ",\"size_human\":\"" << JsonEscape(WideToUtf8(core::FormatFileSize(sz))) << "\""
          << ",\"modified_iso\":\"" << FormatFileTimeIso8601(FileTimeToU64(fad.ftLastWriteTime)) << "\""
          << ",\"created_iso\":\"" << FormatFileTimeIso8601(FileTimeToU64(fad.ftCreationTime)) << "\""
          << ",\"readonly\":" << (is_ro ? "true" : "false")
          << ",\"hidden\":" << (is_hid ? "true" : "false")
          << ",\"reparse_point\":" << (is_rep ? "true" : "false");
        if (!sha_hex.empty()) s << ",\"sha256\":\"" << sha_hex << "\"";
        s << "}";
        out_text_json = s.str();
        return true;
    }

    if (tool_name == "blink_read_text") {
        const std::wstring raw_path = ExpandEnvVarsWide(Utf8ToWide(args_obj.GetString("path")));
        const int64_t start_line = std::max<int64_t>(1, args_obj.GetInt("start_line", 1));
        const int64_t max_lines = std::clamp<int64_t>(args_obj.GetInt("max_lines", 200), 1, 2000);
        const size_t max_bytes = static_cast<size_t>(std::clamp<int64_t>(args_obj.GetInt("max_bytes", 65536), 256, 524288));

        if (raw_path.empty()) {
            out_is_error = true;
            out_text_json = "{\"error\":\"Parameter 'path' is required\"}";
            return true;
        }

        std::string raw_bytes;
        uint64_t file_total_bytes = 0;
        bool truncated_bytes = false;

        const auto remotes = ctx.EffectiveRemotes();
        int ridx = -1;
        std::wstring rpath;
        if (TryResolveAgentRemoteTarget(raw_path, remotes, ridx, rpath)) {
            const auto& prof = remotes[static_cast<size_t>(ridx)];
            const auto dl = remote::RemoteDownloadToMemory(prof, rpath, raw_bytes, static_cast<uint64_t>(max_bytes));
            if (!dl.ok) {
                out_is_error = true;
                out_text_json = "{\"error\":\"" + JsonEscape(WideToUtf8(dl.message.empty() ? L"Failed to read remote file" : dl.message)) + "\"}";
                return true;
            }
            file_total_bytes = raw_bytes.size();
        } else {
            HANDLE hf = CreateFileW(raw_path.c_str(), GENERIC_READ,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (hf == INVALID_HANDLE_VALUE) {
                out_is_error = true;
                out_text_json = "{\"error\":\"File not found or inaccessible\"}";
                return true;
            }
            LARGE_INTEGER fsz{};
            GetFileSizeEx(hf, &fsz);
            file_total_bytes = static_cast<uint64_t>(std::max<LONGLONG>(0, fsz.QuadPart));
            const DWORD want = static_cast<DWORD>(std::min<uint64_t>(file_total_bytes, max_bytes));
            raw_bytes.resize(want);
            DWORD got = 0;
            if (want > 0 && ReadFile(hf, raw_bytes.data(), want, &got, nullptr)) {
                raw_bytes.resize(got);
            } else {
                raw_bytes.clear();
            }
            CloseHandle(hf);
            truncated_bytes = (file_total_bytes > raw_bytes.size());
        }

        std::string encoding;
        bool is_binary = false;
        const std::string utf8_text = DecodeTextBufferToUtf8(raw_bytes, encoding, is_binary);
        if (is_binary) {
            std::ostringstream s;
            s << "{\"path\":\"" << JsonEscape(WideToUtf8(raw_path)) << "\""
              << ",\"is_binary\":true,\"file_bytes\":" << file_total_bytes
              << ",\"encoding\":\"binary\",\"text\":\"\"}";
            out_text_json = s.str();
            return true;
        }

        std::vector<std::string_view> lines;
        size_t p = 0;
        const std::string_view sv(utf8_text);
        while (p <= sv.size()) {
            const size_t nl = sv.find('\n', p);
            if (nl == std::string_view::npos) {
                std::string_view rem = sv.substr(p);
                if (!rem.empty() && rem.back() == '\r') rem.remove_suffix(1);
                if (!rem.empty() || p == 0) lines.push_back(rem);
                break;
            }
            std::string_view ln = sv.substr(p, nl - p);
            if (!ln.empty() && ln.back() == '\r') ln.remove_suffix(1);
            lines.push_back(ln);
            p = nl + 1;
            if (p == sv.size()) break;
        }

        const int64_t total_lines = static_cast<int64_t>(lines.size());
        const int64_t s_idx = std::min<int64_t>(total_lines, start_line - 1);
        const int64_t e_idx = std::min<int64_t>(total_lines, s_idx + max_lines);
        std::string sliced;
        for (int64_t i = s_idx; i < e_idx; ++i) {
            if (i > s_idx) sliced.push_back('\n');
            sliced.append(lines[static_cast<size_t>(i)]);
        }

        std::ostringstream s;
        s << "{\"path\":\"" << JsonEscape(WideToUtf8(raw_path)) << "\""
          << ",\"is_binary\":false"
          << ",\"encoding\":\"" << encoding << "\""
          << ",\"file_bytes\":" << file_total_bytes
          << ",\"truncated_bytes\":" << (truncated_bytes ? "true" : "false")
          << ",\"start_line\":" << (s_idx + 1)
          << ",\"end_line\":" << e_idx
          << ",\"total_lines_in_sample\":" << total_lines
          << ",\"text\":\"" << JsonEscape(sliced) << "\"}";
        out_text_json = s.str();
        return true;
    }

    if (tool_name == "blink_list_remotes") {
        const auto remotes = ctx.EffectiveRemotes();
        const auto mounted = remote::ListMountedRemoteDrives();
        std::ostringstream s;
        s << "{\"count\":" << remotes.size() << ",\"remotes\":[";
        for (size_t i = 0; i < remotes.size(); ++i) {
            const auto& rp = remotes[i];
            std::wstring mdrv;
            for (const auto& m : mounted) {
                if (m.profile_name == rp.name) { mdrv = m.drive_letter; break; }
            }
            if (i > 0) s << ",";
            s << "{\"index\":" << i
              << ",\"name\":\"" << JsonEscape(WideToUtf8(rp.name)) << "\""
              << ",\"protocol\":\"" << ProtocolLabelUtf8(rp.protocol) << "\""
              << ",\"endpoint\":\"" << JsonEscape(WideToUtf8(rp.endpoint)) << "\""
              << ",\"port\":" << rp.port
              << ",\"username\":\"" << JsonEscape(WideToUtf8(rp.username)) << "\""
              << ",\"remote_root\":\"" << JsonEscape(WideToUtf8(rp.remote_root)) << "\""
              << ",\"root_uri\":\"" << JsonEscape(WideToUtf8(remote::FormatRemoteLocationUri(rp, rp.remote_root))) << "\""
              << ",\"named_uri\":\"" << JsonEscape("remote://" + WideToUtf8(rp.name) + WideToUtf8(remote::NormalizeRemotePath(rp.remote_root))) << "\""
              << ",\"mounted_drive\":\"" << JsonEscape(WideToUtf8(mdrv)) << "\"}";
        }
        s << "]}";
        out_text_json = s.str();
        return true;
    }

    if (tool_name == "blink_get_workspace") {
        DWORD win_pid = 0;
        if (HWND hwnd = FindActiveBlinkMainWindow(&win_pid)) {
            const std::wstring snap_file = GetBlinkAppDataDir() + L"\\agent_ws_" +
                std::to_wstring(GetCurrentProcessId()) + L"_" +
                std::to_wstring(GetTickCount64()) + L".json";
            DeleteFileW(snap_file.c_str());

            COPYDATASTRUCT cds{};
            cds.dwData = kCopyDataDumpWorkspaceJson;
            cds.cbData = static_cast<DWORD>((snap_file.size() + 1) * sizeof(wchar_t));
            cds.lpData = const_cast<wchar_t*>(snap_file.c_str());
            DWORD_PTR res = 0;
            if (SendMessageTimeoutW(hwnd, WM_COPYDATA, 0, reinterpret_cast<LPARAM>(&cds),
                                    SMTO_ABORTIFHUNG, 1500, &res) && res == TRUE) {
                std::ifstream fin(snap_file, std::ios::binary);
                if (fin) {
                    std::string snap((std::istreambuf_iterator<char>(fin)),
                                     std::istreambuf_iterator<char>());
                    fin.close();
                    DeleteFileW(snap_file.c_str());
                    if (!snap.empty()) {
                        out_text_json = std::move(snap);
                        return true;
                    }
                }
            }
            DeleteFileW(snap_file.c_str());
        }

        // Graceful offline fallback from persisted session settings when Blink GUI is not running
        const auto saved = core::LoadSettings();
        std::ostringstream s;
        s << "{\"window_running\":false,\"active_tab\":" << saved.session_active_tab
          << ",\"split_pane\":" << (saved.split_pane ? "true" : "false")
          << ",\"saved_session_tabs\":[";
        for (size_t i = 0; i < saved.session_tabs.size(); ++i) {
            if (i > 0) s << ",";
            s << "\"" << JsonEscape(WideToUtf8(saved.session_tabs[i])) << "\"";
        }
        s << "]}";
        out_text_json = s.str();
        return true;
    }

    if (tool_name == "blink_ui_action") {
        const std::string action = LowerAscii(args_obj.GetString("action"));
        std::wstring target = ExpandEnvVarsWide(Utf8ToWide(args_obj.GetString("target")));
        const bool launch_if_closed = args_obj.GetBool("launch_if_closed", true);

        // Allow remote://<profile_name>/path shorthand in UI navigation too!
        int ridx = -1;
        std::wstring rdir;
        const auto remotes = ctx.EffectiveRemotes();
        if (!target.empty() && TryResolveAgentRemoteTarget(target, remotes, ridx, rdir)) {
            target = remote::FormatRemoteLocationUri(remotes[static_cast<size_t>(ridx)], rdir);
        }

        uint32_t code = 0;
        std::wstring payload = target;
        if (action == "open") {
            code = kCopyDataOpenPath;
        } else if (action == "new_tab" || action == "new-tab") {
            code = kCopyDataOpenNewTab;
            if (ridx >= 0) {
                payload = L"R|" + std::to_wstring(ridx) + L"|" + rdir;
            } else {
                payload = L"L|" + target;
            }
        } else if (action == "select") {
            code = kCopyDataSelectTarget;
        } else if (action == "search") {
            code = kCopyDataGlobalSearch;
        } else if (action == "refresh") {
            code = kCopyDataRefreshActivePane;
        } else {
            out_is_error = true;
            out_text_json = "{\"error\":\"Unknown action; expected open, new_tab, select, search, or refresh\"}";
            return true;
        }

        DWORD win_pid = 0;
        HWND hwnd = FindActiveBlinkMainWindow(&win_pid);
        if (!hwnd && launch_if_closed) {
            TryLaunchSiblingBlinkGui(L"");
            for (int retry = 0; retry < 15 && !hwnd; ++retry) {
                Sleep(100);
                hwnd = FindActiveBlinkMainWindow(&win_pid);
            }
        }
        if (!hwnd) {
            out_is_error = true;
            out_text_json = "{\"ok\":false,\"error\":\"Blink GUI window is not running\"}";
            return true;
        }

        if (win_pid != 0) AllowSetForegroundWindow(win_pid);
        COPYDATASTRUCT cds{};
        cds.dwData = code;
        cds.cbData = static_cast<DWORD>((payload.size() + 1) * sizeof(wchar_t));
        cds.lpData = const_cast<wchar_t*>(payload.c_str());
        DWORD_PTR res = 0;
        const bool sent = SendMessageTimeoutW(hwnd, WM_COPYDATA, 0, reinterpret_cast<LPARAM>(&cds),
                                              SMTO_ABORTIFHUNG, 1800, &res) && (res == TRUE);
        std::ostringstream s;
        s << "{\"ok\":" << (sent ? "true" : "false")
          << ",\"action\":\"" << JsonEscape(action) << "\""
          << ",\"target\":\"" << JsonEscape(WideToUtf8(target)) << "\""
          << ",\"window_pid\":" << win_pid << "}";
        out_is_error = !sent;
        out_text_json = s.str();
        return true;
    }

    return false;
}

bool HandleMcpJsonRpcMessage(std::string_view raw_json,
                             AgentContext& ctx,
                             std::string& out_response_json) {
    out_response_json.clear();
    JsonValue root;
    std::string parse_err;
    if (!ParseJson(raw_json, root, &parse_err) || root.kind != JsonKind::Object) {
        out_response_json = MakeJsonRpcError("null", -32700, "Parse error: " + parse_err);
        return true;
    }

    const JsonValue* id_ptr = root.Find("id");
    const bool is_notification = (id_ptr == nullptr);
    const std::string id_raw = SerializeJsonId(id_ptr);
    const std::string method = root.GetString("method");

    // JSON-RPC 2.0 Notifications (e.g. notifications/initialized, notifications/cancelled) MUST NOT emit a response.
    if (is_notification) {
        return false;
    }

    if (method.empty()) {
        out_response_json = MakeJsonRpcError(id_raw, -32600, "Invalid Request: missing method");
        return true;
    }

    if (method == "initialize") {
        std::string client_proto = "2024-11-05";
        if (const auto* params = root.Find("params")) {
            const std::string req_p = params->GetString("protocolVersion");
            if (req_p == "2025-03-26" || req_p == "2024-11-05") {
                client_proto = req_p;
            }
        }
        out_response_json =
            "{\"jsonrpc\":\"2.0\",\"id\":" + id_raw +
            ",\"result\":{\"protocolVersion\":\"" + client_proto + "\","
            "\"capabilities\":{\"tools\":{\"listChanged\":false}},"
            "\"serverInfo\":{\"name\":\"blink-agent\",\"version\":\"" + WideToUtf8(BLINK_VERSION_WSTR) + "\"},"
            "\"instructions\":\"Blink native Windows file manager MCP bridge: sub-millisecond BLK6 MFT search, live local & WebDAV/SFTP remote directory/file inspection, and real-time Blink GUI workspace sync.\"}}";
        return true;
    }

    if (method == "ping") {
        out_response_json = "{\"jsonrpc\":\"2.0\",\"id\":" + id_raw + ",\"result\":{}}";
        return true;
    }

    if (method == "resources/list") {
        out_response_json = "{\"jsonrpc\":\"2.0\",\"id\":" + id_raw + ",\"result\":{\"resources\":[]}}";
        return true;
    }

    if (method == "prompts/list") {
        out_response_json = "{\"jsonrpc\":\"2.0\",\"id\":" + id_raw + ",\"result\":{\"prompts\":[]}}";
        return true;
    }

    if (method == "tools/list") {
        out_response_json = "{\"jsonrpc\":\"2.0\",\"id\":" + id_raw + ",\"result\":" + BuildMcpToolsListJson() + "}";
        return true;
    }

    if (method == "tools/call") {
        const auto* params = root.Find("params");
        if (!params || params->kind != JsonKind::Object) {
            out_response_json = MakeJsonRpcError(id_raw, -32602, "Invalid params: expected object");
            return true;
        }
        const std::string tool_name = params->GetString("name");
        if (tool_name.empty()) {
            out_response_json = MakeJsonRpcError(id_raw, -32602, "Invalid params: missing tool name");
            return true;
        }
        JsonValue empty_args;
        empty_args.kind = JsonKind::Object;
        const auto* args_ptr = params->Find("arguments");
        const JsonValue& eff_args = (args_ptr && args_ptr->kind == JsonKind::Object) ? *args_ptr : empty_args;

        std::string tool_text;
        bool is_tool_err = false;
        if (!InvokeAgentTool(tool_name, eff_args, ctx, tool_text, is_tool_err)) {
            out_response_json = MakeJsonRpcError(id_raw, -32602, "Unknown tool: " + tool_name);
            return true;
        }
        out_response_json =
            "{\"jsonrpc\":\"2.0\",\"id\":" + id_raw +
            ",\"result\":{\"content\":[{\"type\":\"text\",\"text\":\"" + JsonEscape(tool_text) + "\"}],"
            "\"isError\":" + (is_tool_err ? "true" : "false") + "}}";
        return true;
    }

    out_response_json = MakeJsonRpcError(id_raw, -32601, "Method not found: " + method);
    return true;
}

int ProcessMcpStream(std::istream& in, std::ostream& out, AgentContext& ctx) {
    while (true) {
        int ch = in.peek();
        while (ch != EOF && (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n')) {
            in.get();
            ch = in.peek();
        }
        if (ch == EOF) break;

        if (ch == '{') {
            // Line-delimited JSON-RPC 2.0 (MCP 2024-11-05 / 2025-03-26 stdio transport)
            std::string line;
            if (!std::getline(in, line)) break;
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty()) continue;

            std::string resp;
            if (HandleMcpJsonRpcMessage(line, ctx, resp) && !resp.empty()) {
                out << resp << "\n";
                out.flush();
            }
        } else {
            // LSP / Content-Length header framing ("Content-Length: <bytes>\r\n\r\n<payload>")
            size_t content_len = 0;
            bool got_len = false;
            std::string hdr_line;
            while (std::getline(in, hdr_line)) {
                if (!hdr_line.empty() && hdr_line.back() == '\r') hdr_line.pop_back();
                if (hdr_line.empty()) break; // End of headers
                const std::string low_h = LowerAscii(hdr_line);
                if (low_h.rfind("content-length:", 0) == 0) {
                    const std::string num_s = hdr_line.substr(15);
                    const unsigned long long parsed = std::strtoull(num_s.c_str(), nullptr, 10);
                    if (parsed > 0 && parsed <= 16ULL * 1024 * 1024) {
                        content_len = static_cast<size_t>(parsed);
                        got_len = true;
                    }
                }
            }
            if (!got_len || content_len == 0) break;

            std::string payload(content_len, '\0');
            in.read(payload.data(), static_cast<std::streamsize>(content_len));
            if (static_cast<size_t>(in.gcount()) != content_len) break;

            std::string resp;
            if (HandleMcpJsonRpcMessage(payload, ctx, resp) && !resp.empty()) {
                out << "Content-Length: " << resp.size() << "\r\n\r\n" << resp;
                out.flush();
            }
        }
    }
    return 0;
}

namespace {

// Ensures STD_INPUT_HANDLE / STD_OUTPUT_HANDLE / STD_ERROR_HANDLE are attached and bound to CRT streams
// even when invoked inside standalone Blink.exe (SUBSYSTEM:WINDOWS).
void EnsureConsoleOrPipeStdioBound() {
    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    HANDLE hIn  = GetStdHandle(STD_INPUT_HANDLE);
    const bool has_valid_out = (hOut != nullptr && hOut != INVALID_HANDLE_VALUE);
    const bool has_valid_in  = (hIn != nullptr && hIn != INVALID_HANDLE_VALUE);

    if (!has_valid_out || !has_valid_in) {
        AttachConsole(ATTACH_PARENT_PROCESS);
    }

    if (!has_valid_in) {
        FILE* dummy = nullptr;
        freopen_s(&dummy, "CONIN$", "rb", stdin);
    } else if (_fileno(stdin) < 0) {
        const int fd = _open_osfhandle(reinterpret_cast<intptr_t>(hIn), _O_RDONLY | _O_BINARY);
        if (fd >= 0) _dup2(fd, 0);
    } else {
        _setmode(_fileno(stdin), _O_BINARY);
    }

    if (!has_valid_out) {
        FILE* dummy = nullptr;
        freopen_s(&dummy, "CONOUT$", "wb", stdout);
        freopen_s(&dummy, "CONOUT$", "wb", stderr);
    } else if (_fileno(stdout) < 0) {
        const int fd = _open_osfhandle(reinterpret_cast<intptr_t>(hOut), _O_WRONLY | _O_BINARY);
        if (fd >= 0) _dup2(fd, 1);
    } else {
        _setmode(_fileno(stdout), _O_BINARY);
    }

    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
    std::ios::sync_with_stdio(true);
}

// Raw Win32 HANDLE binary streambuf so MCP pipe I/O in SUBSYSTEM:WINDOWS Blink.exe works with 100% reliability
class WinHandleInBuf : public std::streambuf {
public:
    explicit WinHandleInBuf(HANDLE h) : h_(h) {}
protected:
    int_type underflow() override {
        if (gptr() < egptr()) return traits_type::to_int_type(*gptr());
        if (!h_ || h_ == INVALID_HANDLE_VALUE) return traits_type::eof();
        DWORD got = 0;
        if (!ReadFile(h_, buf_, sizeof(buf_), &got, nullptr) || got == 0) {
            return traits_type::eof();
        }
        setg(buf_, buf_, buf_ + got);
        return traits_type::to_int_type(*gptr());
    }
private:
    HANDLE h_ = INVALID_HANDLE_VALUE;
    char buf_[8192]{};
};

class WinHandleOutBuf : public std::streambuf {
public:
    explicit WinHandleOutBuf(HANDLE h) : h_(h) {}
protected:
    int_type overflow(int_type ch) override {
        if (ch == traits_type::eof()) return sync() == 0 ? 0 : traits_type::eof();
        const char c = static_cast<char>(ch);
        DWORD wr = 0;
        if (!h_ || h_ == INVALID_HANDLE_VALUE || !WriteFile(h_, &c, 1, &wr, nullptr) || wr != 1) {
            return traits_type::eof();
        }
        return ch;
    }
    std::streamsize xsputn(const char* s, std::streamsize count) override {
        if (!h_ || h_ == INVALID_HANDLE_VALUE || count <= 0) return 0;
        std::streamsize total = 0;
        while (total < count) {
            const DWORD chunk = static_cast<DWORD>(std::min<std::streamsize>(count - total, 65536));
            DWORD wr = 0;
            if (!WriteFile(h_, s + total, chunk, &wr, nullptr) || wr == 0) break;
            total += wr;
        }
        return total;
    }
    int sync() override { return 0; }
private:
    HANDLE h_ = INVALID_HANDLE_VALUE;
};

} // namespace

int RunMcpStdioServer(const std::wstring& index_path) {
    HANDLE hIn = GetStdHandle(STD_INPUT_HANDLE);
    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    if (!hIn || hIn == INVALID_HANDLE_VALUE || !hOut || hOut == INVALID_HANDLE_VALUE) {
        if (AttachConsole(ATTACH_PARENT_PROCESS)) {
            if (!hIn || hIn == INVALID_HANDLE_VALUE) {
                hIn = CreateFileW(L"CONIN$", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                  nullptr, OPEN_EXISTING, 0, nullptr);
            }
            if (!hOut || hOut == INVALID_HANDLE_VALUE) {
                hOut = CreateFileW(L"CONOUT$", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                   nullptr, OPEN_EXISTING, 0, nullptr);
            }
        }
    }
    if (!hIn || hIn == INVALID_HANDLE_VALUE || !hOut || hOut == INVALID_HANDLE_VALUE) {
        return 1;
    }
    WinHandleInBuf in_buf(hIn);
    WinHandleOutBuf out_buf(hOut);
    std::istream in_stream(&in_buf);
    std::ostream out_stream(&out_buf);
    AgentContext ctx(index_path);
    return ProcessMcpStream(in_stream, out_stream, ctx);
}

int RunAgentCli(const std::vector<std::wstring>& args) {
    EnsureConsoleOrPipeStdioBound();

    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    WinHandleOutBuf out_buf(hOut);
    std::ostream out(&out_buf);

    if (args.empty() || args[0] == L"--help" || args[0] == L"-h" || args[0] == L"help") {
        out << "blinkctl / Blink --agent (" << WideToUtf8(BLINK_VERSION_WSTR) << ") - Native File Index, Remote Storage & GUI Workspace Agent Bridge\n"
            << "Commands:\n"
            << "  status [--index <file>]\n"
            << "  build [--root <dir> ...] [--out <file>]\n"
            << "  find <query> [--root <dir>] [--limit N] [--dirs] [--files] [--index <file>] [--json]\n"
            << "  ls <path_or_remote_uri> [--limit N] [--sort name|size|modified] [--desc] [--dirs] [--files] [--pattern <s >] [--json]\n"
            << "  tree-size <dir> [--top N] [--index <file>] [--json]\n"
            << "  stat <path_or_remote_uri> [--sha256]\n"
            << "  read <path_or_remote_uri> [--start N] [--lines N] [--json]\n"
            << "  remotes\n"
            << "  workspace\n"
            << "  ui <open|new-tab|select|search|refresh> [target]\n"
            << "  mcp [--index <file>]\n";
        out.flush();
        return 0;
    }

    const std::wstring cmd = args[0];
    std::wstring index_path = core::ResolveBestIndexPath();
    std::wstring root_filter;
    std::wstring pattern;
    std::wstring sort_by = L"name";
    std::vector<std::wstring> build_roots;
    bool json_out = false;
    bool dirs_only = false;
    bool files_only = false;
    bool desc = false;
    bool sha256 = false;
    int64_t limit = 100;
    int64_t start_line = 1;
    int64_t max_lines = 200;
    std::vector<std::wstring> pos;

    for (size_t i = 1; i < args.size(); ++i) {
        const std::wstring& a = args[i];
        if (a == L"--json") json_out = true;
        else if (a == L"--dirs") dirs_only = true;
        else if (a == L"--files") files_only = true;
        else if (a == L"--desc") desc = true;
        else if (a == L"--sha256") sha256 = true;
        else if ((a == L"--index" || a == L"--out") && i + 1 < args.size()) index_path = args[++i];
        else if (a == L"--root" && i + 1 < args.size()) {
            root_filter = args[++i];
            build_roots.push_back(root_filter);
        } else if (a == L"--pattern" && i + 1 < args.size()) {
            pattern = args[++i];
        } else if (a == L"--sort" && i + 1 < args.size()) {
            sort_by = args[++i];
        } else if ((a == L"--limit" || a == L"--top") && i + 1 < args.size()) {
            limit = std::max<int64_t>(1, _wtoi64(args[++i].c_str()));
        } else if (a == L"--start" && i + 1 < args.size()) {
            start_line = std::max<int64_t>(1, _wtoi64(args[++i].c_str()));
        } else if (a == L"--lines" && i + 1 < args.size()) {
            max_lines = std::max<int64_t>(1, _wtoi64(args[++i].c_str()));
        } else {
            pos.push_back(a);
        }
    }

    if (cmd == L"mcp" || cmd == L"--mcp") {
        return RunMcpStdioServer(index_path);
    }

    if (cmd == L"build") {
        if (build_roots.empty()) {
            for (const auto& d : core::EnumerateDrives()) {
                if (d.drive_type == DRIVE_FIXED) build_roots.push_back(d.root);
            }
        }
        core::ThreadPool pool;
        const auto st = core::BuildBlkIndex(build_roots, index_path, &pool, true);
        if (!st.error.empty()) {
            out << "{\"ok\":false,\"error\":\"" << JsonEscape(WideToUtf8(st.error)) << "\"}\n";
            out.flush();
            return 1;
        }
        out << "{\"ok\":true,\"nodes\":" << st.node_count
            << ",\"volumes\":" << st.volume_count
            << ",\"used_mft\":" << (st.used_mft ? "true" : "false")
            << ",\"scan_ms\":" << st.scan_ms
            << ",\"write_ms\":" << st.write_ms
            << ",\"file_bytes\":" << st.index_file_bytes
            << ",\"output\":\"" << JsonEscape(WideToUtf8(st.output_path)) << "\"}\n";
        out.flush();
        return 0;
    }

    AgentContext ctx(index_path);
    auto make_obj = []() {
        JsonValue v;
        v.kind = JsonKind::Object;
        return v;
    };
    auto set_str = [](JsonValue& o, const char* k, const std::wstring& w) {
        JsonValue sv; sv.kind = JsonKind::String; sv.str_val = WideToUtf8(w);
        o.obj_val.emplace_back(k, std::move(sv));
    };
    auto set_bool = [](JsonValue& o, const char* k, bool b) {
        JsonValue bv; bv.kind = JsonKind::Bool; bv.bool_val = b;
        o.obj_val.emplace_back(k, std::move(bv));
    };
    auto set_int = [](JsonValue& o, const char* k, int64_t iv) {
        JsonValue nv; nv.kind = JsonKind::Number; nv.int_val = iv; nv.is_int = true;
        o.obj_val.emplace_back(k, std::move(nv));
    };

    std::string res_json;
    bool is_err = false;

    if (cmd == L"status") {
        InvokeAgentTool("blink_status", make_obj(), ctx, res_json, is_err);
        out << res_json << "\n";
        return is_err ? 1 : 0;
    }

    if (cmd == L"remotes") {
        InvokeAgentTool("blink_list_remotes", make_obj(), ctx, res_json, is_err);
        out << res_json << "\n";
        return is_err ? 1 : 0;
    }

    if (cmd == L"workspace") {
        InvokeAgentTool("blink_get_workspace", make_obj(), ctx, res_json, is_err);
        out << res_json << "\n";
        return is_err ? 1 : 0;
    }

    if (cmd == L"stat") {
        if (pos.empty()) return 1;
        auto a = make_obj();
        set_str(a, "path", pos[0]);
        set_bool(a, "compute_sha256", sha256);
        InvokeAgentTool("blink_stat", a, ctx, res_json, is_err);
        out << res_json << "\n";
        return is_err ? 1 : 0;
    }

    if (cmd == L"ls" || cmd == L"list") {
        const std::wstring target = pos.empty() ? L"." : pos[0];
        auto a = make_obj();
        set_str(a, "path", target);
        set_str(a, "pattern", pattern);
        set_str(a, "sort_by", sort_by);
        set_bool(a, "descending", desc);
        set_bool(a, "dirs_only", dirs_only);
        set_bool(a, "files_only", files_only);
        set_int(a, "limit", limit == 100 ? 200 : limit);
        InvokeAgentTool("blink_list_dir", a, ctx, res_json, is_err);
        if (json_out || is_err) {
            out << res_json << "\n";
        } else {
            JsonValue parsed;
            if (ParseJson(res_json, parsed)) {
                if (const auto* arr = parsed.Find("entries"); arr && arr->kind == JsonKind::Array) {
                    for (const auto& item : arr->arr_val) {
                        out << (item.GetBool("is_dir") ? "[DIR]\t" : "     \t")
                            << item.GetInt("size_bytes") << "\t"
                            << item.GetString("name") << "\n";
                    }
                }
            }
        }
        return is_err ? 1 : 0;
    }

    if (cmd == L"read") {
        if (pos.empty()) return 1;
        auto a = make_obj();
        set_str(a, "path", pos[0]);
        set_int(a, "start_line", start_line);
        set_int(a, "max_lines", max_lines);
        InvokeAgentTool("blink_read_text", a, ctx, res_json, is_err);
        if (json_out || is_err) {
            out << res_json << "\n";
        } else {
            JsonValue parsed;
            if (ParseJson(res_json, parsed)) {
                out << parsed.GetString("text") << "\n";
            }
        }
        return is_err ? 1 : 0;
    }

    if (cmd == L"find") {
        std::wstring qtext;
        for (size_t i = 0; i < pos.size(); ++i) {
            if (i > 0) qtext.push_back(L' ');
            qtext += pos[i];
        }
        auto a = make_obj();
        set_str(a, "query", qtext);
        set_str(a, "root", root_filter);
        set_bool(a, "dirs_only", dirs_only);
        set_bool(a, "files_only", files_only);
        set_int(a, "limit", limit);
        InvokeAgentTool("blink_find", a, ctx, res_json, is_err);
        if (json_out || is_err) {
            out << res_json << "\n";
        } else {
            JsonValue parsed;
            if (ParseJson(res_json, parsed)) {
                out << "# " << parsed.GetInt("total_matches") << " matches (" << parsed.GetString("source") << ")\n";
                if (const auto* arr = parsed.Find("hits"); arr && arr->kind == JsonKind::Array) {
                    for (const auto& h : arr->arr_val) {
                        out << h.GetString("path") << "\n";
                    }
                }
            }
        }
        return is_err ? 1 : 0;
    }

    if (cmd == L"tree-size") {
        if (pos.empty()) return 1;
        auto a = make_obj();
        set_str(a, "root", pos[0]);
        set_int(a, "top", limit == 100 ? 30 : limit);
        InvokeAgentTool("blink_tree_size", a, ctx, res_json, is_err);
        if (json_out || is_err) {
            out << res_json << "\n";
        } else {
            JsonValue parsed;
            if (ParseJson(res_json, parsed)) {
                if (const auto* arr = parsed.Find("entries"); arr && arr->kind == JsonKind::Array) {
                    for (const auto& r : arr->arr_val) {
                        out << r.GetString("size_human") << "\t" << r.GetString("path") << "\n";
                    }
                }
            }
        }
        return is_err ? 1 : 0;
    }

    if (cmd == L"ui") {
        if (pos.empty()) return 1;
        auto a = make_obj();
        set_str(a, "action", pos[0]);
        if (pos.size() >= 2) {
            std::wstring tgt;
            for (size_t i = 1; i < pos.size(); ++i) {
                if (i > 1) tgt.push_back(L' ');
                tgt += pos[i];
            }
            set_str(a, "target", tgt);
        }
        InvokeAgentTool("blink_ui_action", a, ctx, res_json, is_err);
        out << res_json << "\n";
        return is_err ? 1 : 0;
    }

    out << "{\"error\":\"Unknown subcommand: " << JsonEscape(WideToUtf8(cmd)) << "\"}\n";
    return 1;
}

} // namespace blink::agent

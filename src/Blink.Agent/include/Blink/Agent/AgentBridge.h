#pragma once

#include "Blink/Core/BlkIndex.h"
#include "Blink/Core/ThreadPool.h"
#include "Blink/Remote/RemoteClient.h"

#include <cstdint>
#include <iosfwd>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <windows.h>

namespace blink::agent {

// Shared WM_COPYDATA command codes between Blink.exe GUI window and Agent CLI / MCP server
inline constexpr uint32_t kCopyDataOpenPath          = 0x424C4B31u;
inline constexpr uint32_t kCopyDataGlobalSearch      = 0x424C4B32u;
inline constexpr uint32_t kCopyDataSelectTarget      = 0x424C4B33u;
inline constexpr uint32_t kCopyDataOpenNewTab        = 0x424C4B34u;
inline constexpr uint32_t kCopyDataDumpWorkspaceJson = 0x424C4B35u;
inline constexpr uint32_t kCopyDataRefreshActivePane = 0x424C4B36u;

enum class JsonKind : uint8_t {
    Null = 0,
    Bool,
    Number,
    String,
    Array,
    Object
};

struct JsonValue {
    JsonKind kind = JsonKind::Null;
    bool bool_val = false;
    double num_val = 0.0;
    int64_t int_val = 0;
    bool is_int = false;
    std::string raw_token; // Preserves exact JSON representation for numbers/IDs
    std::string str_val;
    std::vector<JsonValue> arr_val;
    std::vector<std::pair<std::string, JsonValue>> obj_val;

    const JsonValue* Find(std::string_view key) const noexcept;
    std::string GetString(std::string_view key, std::string_view def = {}) const;
    int64_t GetInt(std::string_view key, int64_t def = 0) const noexcept;
    bool GetBool(std::string_view key, bool def = false) const noexcept;
};

// Complete RFC 8259 JSON parser (supports \uXXXX + UTF-16 surrogate pairs, nested objects/arrays, numbers, booleans).
bool ParseJson(std::string_view input, JsonValue& out, std::string* out_err = nullptr);

// Escapes UTF-8 text for safe embedding inside a JSON string literal (without surrounding quotes).
std::string JsonEscape(std::string_view s);

// Validates that a requested workspace snapshot path resides inside %TEMP% or %LOCALAPPDATA%\BlinkV2 and ends with .json.
bool IsSafeAgentWorkspaceSnapshotPath(const std::wstring& path);

struct AgentContext {
    std::wstring index_path;
    core::ThreadPool pool;
    core::BlkIndex index;
    bool has_remotes_override = false;
    std::vector<remote::RemoteProfile> remotes_override;

    explicit AgentContext(std::wstring idx_path = L"");
    bool EnsureIndexOpen();
    std::vector<remote::RemoteProfile> EffectiveRemotes() const;
};

// Executes a single MCP tool by name with parsed JSON object arguments, returning UTF-8 JSON payload text.
// Sets out_is_error = true on domain/execution errors (e.g. path not found), or returns false if tool_name is unknown.
bool InvokeAgentTool(const std::string& tool_name,
                     const JsonValue& args_obj,
                     AgentContext& ctx,
                     std::string& out_text_json,
                     bool& out_is_error);

// Handles a single JSON-RPC 2.0 / MCP request message.
// Returns true if out_response_json contains a JSON-RPC reply to emit; false for JSON-RPC notifications (no reply).
bool HandleMcpJsonRpcMessage(std::string_view raw_json,
                             AgentContext& ctx,
                             std::string& out_response_json);

// Processes an entire MCP stream, auto-detecting both `Content-Length:` framing and newline-delimited JSON-RPC.
int ProcessMcpStream(std::istream& in, std::ostream& out, AgentContext& ctx);

// Runs the stdio MCP server using raw Win32 STD_INPUT_HANDLE / STD_OUTPUT_HANDLE pipes (works in both CONSOLE and WIN32 subsystems).
int RunMcpStdioServer(const std::wstring& index_path = L"");

// Unified CLI runner for both `blinkctl <subcmd> ...` and `Blink.exe --agent <subcmd> ...`.
int RunAgentCli(const std::vector<std::wstring>& args);

} // namespace blink::agent

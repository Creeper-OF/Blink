#pragma once

#include "Blink/Remote/ShareServer.h"

#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

namespace blink::remote {

// Computes lowercase hex SHA-256 digest of a UTF-8 byte string using Windows native WinCNG (bcrypt).
std::string ComputeSha256Hex(const std::string& data);

// Pure-logic anti-broadcast-storm filter (unit-testable without sockets).
// Guards against multi-device echo loops using 4 layers:
//   1. Origin device ID check
//   2. Per-origin monotonic sequence number deduplication
//   3. Content SHA-256 hash deduplication + remote-apply suppression window
//   4. Minimum outbound broadcast cooldown
class ClipboardStormGuard {
public:
    explicit ClipboardStormGuard(std::string local_device_id);

    // Returns true if a local clipboard change (<= 256 KB UTF-8) should be broadcast, and outputs (seq, sha256).
    bool ShouldBroadcastLocal(const std::string& utf8_text, uint64_t now_ms,
                              uint64_t& out_seq, std::string& out_hash);

    // Returns true if an incoming remote packet is novel and should be applied locally.
    bool ShouldAcceptRemote(const std::string& origin_id, uint64_t seq,
                            const std::string& content_hash, uint64_t now_ms);

    const std::string& LocalDeviceId() const noexcept { return local_id_; }

private:
    std::string local_id_;
    uint64_t local_seq_ = 0;
    uint64_t last_broadcast_ms_ = 0;
    uint64_t suppress_until_ms_ = 0;
    std::string last_sent_hash_;
    std::string last_applied_remote_hash_;
    std::unordered_map<std::string, uint64_t> peer_last_seq_;
};

struct ClipboardPeerInfo {
    std::wstring device_id;
    std::wstring device_name;
    std::wstring ip;
    uint16_t port = 52442;
    uint64_t last_seen_ms = 0;
};

using RemoteClipboardCallback = std::function<void(const std::wstring& sender_name, const std::wstring& text)>;

// Starts/updates the LAN UDP + TCP (256 KB reliable channel) clipboard sync service on clipboard_port.
bool StartOrUpdateClipboardSync(const ShareConfig& cfg, RemoteClipboardCallback on_remote_text,
                                std::wstring* out_err = nullptr);
void StopClipboardSync();
bool IsClipboardSyncRunning();
std::wstring GetClipboardSyncLastError();

// Proactively sends a LAN discovery heartbeat so paired Blink peers appear immediately.
void ProbeClipboardPeers();
std::vector<ClipboardPeerInfo> GetOnlineClipboardPeers();

// Called when local Windows clipboard text changes (WM_CLIPBOARDUPDATE).
void NotifyLocalClipboardText(const std::wstring& text);

} // namespace blink::remote

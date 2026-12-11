#pragma once

#include "Blink/Remote/ShareServer.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>
#include <windows.h>

namespace blink::remote {

// Computes lowercase hex SHA-256 digest using Windows native WinCNG (bcrypt).
std::string ComputeSha256Hex(const void* data, size_t len);
std::string ComputeSha256Hex(const std::string& data);

// White-background composited 16x16 RGB mean digest (768 bytes) for anti-reencode echo suppression.
using ImageDigest768 = std::array<uint8_t, 768>;
ImageDigest768 ComputeWhiteComposited16x16RgbDigest(const uint8_t* bgra, uint32_t width, uint32_t height);
bool IsSameImageDigest(const ImageDigest768& a, const ImageDigest768& b) noexcept;

// Pure-logic anti-broadcast-storm filter (unit-testable without sockets).
// Guards against multi-device echo loops for both text (BLINK_CLIP_V1, <= 256 KB) and
// screenshot/image (BLINK_CLIP_IMG_V1, <= 16 MB) channels:
//   1. Origin persistent device_id check
//   2. Shared per-origin monotonic sequence number deduplication
//   3. Content SHA-256 hash + 16x16 RGB pixel digest anti-reencode deduplication + 1500ms suppression window
//   4. Minimum 250ms outbound broadcast cooldown
class ClipboardStormGuard {
public:
    explicit ClipboardStormGuard(std::string local_device_id);

    void SetLocalDeviceId(std::string local_device_id);
    const std::string& LocalDeviceId() const noexcept { return local_id_; }

    // Text channel (<= 256 KB UTF-8).
    bool ShouldBroadcastLocal(const std::string& utf8_text, uint64_t now_ms,
                              uint64_t& out_seq, std::string& out_hash);

    // Screenshot / image channel (<= 16 MB raw encoded PNG/JPEG/WebP bytes).
    bool ShouldBroadcastLocalImage(const std::string& raw_image_bytes,
                                   const ImageDigest768& digest,
                                   uint64_t now_ms,
                                   uint64_t& out_seq,
                                   std::string& out_hash);

    // Returns true if an incoming remote text/image packet is novel and should be applied locally.
    bool ShouldAcceptRemote(const std::string& origin_id, uint64_t seq,
                            const std::string& content_hash, uint64_t now_ms);

    // Records the decoded pixel digest of a newly accepted remote image so OS clipboard re-encoding never echoes back.
    void RecordRemoteImageDigest(const ImageDigest768& digest, uint64_t now_ms) noexcept;

private:
    std::string local_id_;
    uint64_t local_seq_ = 0;
    uint64_t last_broadcast_ms_ = 0;
    uint64_t suppress_until_ms_ = 0;
    std::string last_sent_hash_;
    std::string last_applied_remote_hash_;
    bool has_last_sent_img_digest_ = false;
    bool has_last_remote_img_digest_ = false;
    ImageDigest768 last_sent_img_digest_{};
    ImageDigest768 last_remote_img_digest_{};
    std::unordered_map<std::string, uint64_t> peer_last_seq_;
};

struct ClipboardPeerInfo {
    std::wstring device_id;
    std::wstring device_name;
    std::wstring ip;
    uint16_t port = 52442;
    uint64_t last_seen_ms = 0;
};

struct ClipboardImagePayload {
    std::string mime = "image/png"; // "image/png", "image/jpeg", or "image/webp"
    uint32_t width = 0;
    uint32_t height = 0;
    std::string encoded_bytes;      // Raw binary PNG/JPEG/WebP bytes (zero Base64)
    ImageDigest768 digest{};
};

// WIC + Win32 clipboard image helpers (reads ONLY native "PNG" or CF_DIB via EnumClipboardFormats; NEVER requests CF_DIBV5).
bool EncodeBgraToWireImage(const uint8_t* bgra, uint32_t width, uint32_t height,
                           ClipboardImagePayload& out_payload,
                           bool force_jpeg = false);
bool DecodeWireImageToBgra(const void* data, size_t len,
                           uint32_t& out_w, uint32_t& out_h,
                           std::vector<uint8_t>& out_bgra);
bool DecodeCfDibBytesToBgra(const void* dib_data, size_t dib_size,
                            uint32_t& out_w, uint32_t& out_h,
                            std::vector<uint8_t>& out_bgra);
std::vector<uint8_t> BuildCfDibBytesFromBgra(const uint8_t* bgra, uint32_t width, uint32_t height);

enum class LocalClipboardKind : uint8_t {
    None = 0,
    FilesSkipped, // CF_HDROP present (local/remote file copy — do not broadcast over text/screenshot channel)
    Text,
    Image
};

// Zero-lock (<0.01ms) format availability probe for context menu paste actions.
void QueryWindowsClipboardDirectPasteFormats(bool& out_has_hdrop,
                                             bool& out_has_image,
                                             bool& out_has_text) noexcept;

// Reads current Windows clipboard safely in one OpenClipboard session (EnumClipboardFormats, zero CF_DIBV5).
LocalClipboardKind ReadWindowsClipboardForSync(HWND owner_hwnd,
                                               std::wstring& out_text,
                                               ClipboardImagePayload& out_image);

// Lossless direct paste-to-file reader (always outputs lossless image/png up to 64 MB or full UTF-16 text up to 64 MB).
LocalClipboardKind ReadWindowsClipboardForDirectPaste(HWND owner_hwnd,
                                                      bool prefer_text_only,
                                                      std::wstring& out_text,
                                                      ClipboardImagePayload& out_png_image);

bool WriteRemoteImageToWindowsClipboard(HWND owner_hwnd,
                                        const void* encoded_bytes,
                                        size_t encoded_len,
                                        const std::string& mime);

using RemoteClipboardCallback = std::function<void(const std::wstring& sender_name, const std::wstring& text)>;
using RemoteClipboardImageCallback = std::function<void(const std::wstring& sender_name,
                                                        const std::string& mime,
                                                        uint32_t width,
                                                        uint32_t height,
                                                        std::string&& raw_image_bytes)>;

// Starts/updates the LAN UDP + TCP (256 KB text + 16 MB BLINK_CLIP_IMG_V1 image) clipboard sync service on clipboard_port.
bool StartOrUpdateClipboardSync(const ShareConfig& cfg,
                                RemoteClipboardCallback on_remote_text,
                                std::wstring* out_err = nullptr,
                                RemoteClipboardImageCallback on_remote_image = nullptr);
void StopClipboardSync();
bool IsClipboardSyncRunning();
std::wstring GetClipboardSyncLastError();

// Proactively sends a LAN discovery heartbeat so paired Blink peers appear immediately.
void ProbeClipboardPeers();
std::vector<ClipboardPeerInfo> GetOnlineClipboardPeers();

// Called when local Windows clipboard text or screenshot/image changes.
void NotifyLocalClipboardText(const std::wstring& text);
void NotifyLocalClipboardImage(ClipboardImagePayload payload);

} // namespace blink::remote

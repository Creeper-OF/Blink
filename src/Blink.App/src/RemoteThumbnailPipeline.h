#pragma once

#include "Blink/Core/FileBrowser.h"
#include "Blink/Remote/RemoteClient.h"
#include "Blink/UI/IconPainter.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace blink::app {

inline std::wstring ExtractLowerExtFromName(const std::wstring& name_or_path) {
    const size_t dot = name_or_path.find_last_of(L'.');
    if (dot == std::wstring::npos || dot + 1 >= name_or_path.size()) return {};
    return core::ToLowerFast(name_or_path.substr(dot + 1));
}

// Unified 3-stage LAN/WAN remote media thumbnail pipeline shared by UI rendering, scroll-ahead prefetching,
// and BlinkTests integration verification:
//   1) 0-network verified local saved copy fast-path
//   2) Blink Dual-End WebDAV direct thumbnail (?blink_thumb=<px>) over persistent HTTP/1.1 Keep-Alive
//   3) Partial-range header fast-path (128 KB EXIF APP1 IFD1 + outer IFD0 orientation for images;
//      256 KB-1.5 MiB ID3v2/FLAC cover extraction for audio; pooled SFTP/WebDAV Range proxy for video)
inline bool FetchRemoteEntryThumbnail(
    const remote::RemoteProfile& prof,
    const std::wstring& full_path,
    const std::wstring& file_name,
    core::FileCategory category,
    uint64_t size_bytes,
    uint64_t modified_ft,
    int target_px,
    uint32_t& out_w,
    uint32_t& out_h,
    std::vector<uint8_t>& out_bgra,
    uint64_t* out_wire_bytes = nullptr,
    bool* out_header_fast_hit = nullptr) {
    if (out_wire_bytes) *out_wire_bytes = 0;
    if (out_header_fast_hit) *out_header_fast_hit = false;

    // 1. 0-network fast path if already saved locally!
    std::wstring saved_local;
    if (remote::ResolveVerifiedSavedRemoteFile(prof, full_path, size_bytes, modified_ft, saved_local)) {
        if (category == core::FileCategory::Image &&
            ui::ExtractImageThumbnailFromFile(saved_local, out_w, out_h, out_bgra)) {
            return true;
        }
        if (category == core::FileCategory::Audio &&
            ui::ExtractAudioCoverThumbnailFromFile(saved_local, out_w, out_h, out_bgra)) {
            return true;
        }
        if (category == core::FileCategory::Video &&
            ui::ExtractVideoThumbnailFromUrl(saved_local, 320, out_w, out_h, out_bgra)) {
            return true;
        }
    }

    // 2. Blink Dual-End WebDAV Fast Thumbnail Direct-Out (?blink_thumb=<px>)
    if (prof.protocol == remote::RemoteProtocol::WebDav) {
        const auto bt = remote::WebDavFetchBlinkThumbnail(prof, full_path, target_px);
        if (bt.outcome == remote::WebDavThumbFetchOutcome::Hit) {
            if (out_wire_bytes) *out_wire_bytes += bt.image_bytes.size();
            const bool ok = ui::ExtractImageThumbnailFromMemory(
                bt.image_bytes.data(), bt.image_bytes.size(), out_w, out_h, out_bgra);
            if (ok && out_header_fast_hit) *out_header_fast_hit = true;
            return ok;
        }
        if (bt.outcome == remote::WebDavThumbFetchOutcome::NoThumbOnServer) {
            return false;
        }
    }

    // 3. Client-side partial-range & streaming pipeline (SFTP or 3rd-party WebDAV NAS)
    if (category == core::FileCategory::Video) {
        const std::wstring url = remote::RegisterRemoteStreamUrl(prof, full_path, file_name, size_bytes);
        if (url.empty()) return false;
        return ui::ExtractVideoThumbnailFromUrl(url, 320, out_w, out_h, out_bgra);
    }

    if (category == core::FileCategory::Audio) {
        const std::wstring ext = ExtractLowerExtFromName(file_name.empty() ? full_path : file_name);
        if (ext != L"mp3" && ext != L"flac") return false;

        constexpr size_t kInitialAudioHdrBytes = 262144; // 256 KB covers >95% of embedded MP3/FLAC album art
        const auto hdr = remote::RemoteReadHeaderBytes(prof, full_path, kInitialAudioHdrBytes, size_bytes);
        if (out_wire_bytes) *out_wire_bytes += hdr.bytes.size();
        if (!hdr.ok || hdr.bytes.empty()) return false;

        std::vector<uint8_t> cover_bytes;
        if (core::ExtractAudioEmbeddedCoverBytes(
                reinterpret_cast<const uint8_t*>(hdr.bytes.data()), hdr.bytes.size(), cover_bytes) &&
            !cover_bytes.empty()) {
            const bool ok = ui::ExtractImageThumbnailFromMemory(
                cover_bytes.data(), cover_bytes.size(), out_w, out_h, out_bgra);
            if (ok && out_header_fast_hit) *out_header_fast_hit = true;
            return ok;
        }

        // Expand once up to 1.5 MiB via zero-redundancy tail range / SFTP read when tag exceeds 256 KB
        if (!hdr.is_complete_file && hdr.bytes.size() >= 10) {
            bool has_larger_tag = false;
            const auto* b = reinterpret_cast<const uint8_t*>(hdr.bytes.data());
            if (std::memcmp(b, "ID3", 3) == 0) {
                const uint32_t id3_sz =
                    ((static_cast<uint32_t>(b[6] & 0x7Fu) << 21) |
                     (static_cast<uint32_t>(b[7] & 0x7Fu) << 14) |
                     (static_cast<uint32_t>(b[8] & 0x7Fu) << 7) |
                     static_cast<uint32_t>(b[9] & 0x7Fu)) + 10u;
                has_larger_tag = (id3_sz > kInitialAudioHdrBytes && id3_sz <= 1572864u);
            } else if (std::memcmp(b, "fLaC", 4) == 0) {
                has_larger_tag = true;
            }
            if (has_larger_tag) {
                const auto hdr_big = remote::RemoteReadHeaderBytes(prof, full_path, 1572864, size_bytes);
                if (out_wire_bytes) *out_wire_bytes += hdr_big.bytes.size();
                if (hdr_big.ok && !hdr_big.bytes.empty() &&
                    core::ExtractAudioEmbeddedCoverBytes(
                        reinterpret_cast<const uint8_t*>(hdr_big.bytes.data()), hdr_big.bytes.size(), cover_bytes) &&
                    !cover_bytes.empty()) {
                    const bool ok = ui::ExtractImageThumbnailFromMemory(
                        cover_bytes.data(), cover_bytes.size(), out_w, out_h, out_bgra);
                    if (ok && out_header_fast_hit) *out_header_fast_hit = true;
                    return ok;
                }
            }
        }
        return false;
    }

    if (category == core::FileCategory::Image) {
        constexpr size_t kFastImageHeaderBytes = 131072; // 128 KB
        constexpr uint64_t kMaxRemoteImgBytes = 32ULL * 1024ULL * 1024ULL;
        const std::wstring ext = ExtractLowerExtFromName(file_name.empty() ? full_path : file_name);
        const bool is_non_exif_fmt =
            (ext == L"png" || ext == L"gif" || ext == L"bmp" || ext == L"webp" || ext == L"ico");

        const auto keep_going = [](uint64_t /*done*/, uint64_t /*total*/) -> bool {
            return !ui::IsCurrentThumbnailJobCancelled();
        };

        // Fast bypass: formats lacking JPEG EXIF APP1 IFD1 thumbnails (> 128 KB) stream directly in 1 shot (0 redundant bytes)
        if (is_non_exif_fmt && size_bytes > kFastImageHeaderBytes) {
            if (size_bytes > kMaxRemoteImgBytes || ui::IsCurrentThumbnailJobCancelled()) return false;
            std::string img_bytes;
            if (!remote::RemoteDownloadToMemory(prof, full_path, img_bytes, kMaxRemoteImgBytes, keep_going).ok ||
                img_bytes.empty()) {
                return false;
            }
            if (out_wire_bytes) *out_wire_bytes += img_bytes.size();
            return ui::ExtractImageThumbnailFromMemory(img_bytes.data(), img_bytes.size(), out_w, out_h, out_bgra);
        }

        // Zero-redundancy 128 KB header probe + seamless in-place tail resume for > 128 KB non-EXIF JPEGs!
        bool decoded_from_exif = false;
        const auto rr = remote::RemoteReadHeaderOrResumeFull(
            prof, full_path, kFastImageHeaderBytes, kMaxRemoteImgBytes, size_bytes,
            [&](const std::string& hdr_bytes, bool is_complete, uint64_t /*total_sz*/) -> bool {
                if (is_complete || ui::IsCurrentThumbnailJobCancelled()) return false;
                if (is_non_exif_fmt) return true; // Unknown size_bytes turned out > 128 KB non-EXIF: resume tail
                if (!hdr_bytes.empty() &&
                    ui::ExtractImageThumbnailFromHeaderBytes(
                        hdr_bytes.data(), hdr_bytes.size(), false, out_w, out_h, out_bgra)) {
                    decoded_from_exif = true;
                    return false; // EXIF IFD1 hit! Close handle immediately without downloading tail!
                }
                return !ui::IsCurrentThumbnailJobCancelled(); // Seamlessly continue reading [128 KB .. EOF) if still in viewport!
            },
            keep_going);
        if (out_wire_bytes) *out_wire_bytes += rr.wire_bytes_transferred;
        if (decoded_from_exif) {
            if (out_header_fast_hit) *out_header_fast_hit = true;
            return true;
        }
        if (rr.cancelled || !rr.ok || rr.bytes.empty() || !rr.is_complete_file) {
            return false;
        }
        if (rr.stopped_after_header) {
            const bool ok = ui::ExtractImageThumbnailFromHeaderBytes(
                rr.bytes.data(), rr.bytes.size(), true, out_w, out_h, out_bgra);
            if (ok && out_header_fast_hit) *out_header_fast_hit = true;
            return ok;
        }
        return ui::ExtractImageThumbnailFromMemory(rr.bytes.data(), rr.bytes.size(), out_w, out_h, out_bgra);
    }

    return false;
}

} // namespace blink::app

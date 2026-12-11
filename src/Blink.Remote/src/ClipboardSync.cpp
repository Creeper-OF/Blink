#include "Blink/Remote/ClipboardSync.h"
#include "RemoteInternal.h"

#include <bcrypt.h>
#include <objbase.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace blink::remote {

namespace {

using Microsoft::WRL::ComPtr;

constexpr size_t kClipMaxTextPayloadBytes = 256 * 1024;          // 256 KB max UTF-8 / BLINK_CLIP_V1 frame limit
constexpr size_t kClipMaxImageFrameBytes = 16 * 1024 * 1024;     // 16 MB max BLINK_CLIP_IMG_V1 frame limit
constexpr size_t kClipMaxImageRawBytes = kClipMaxImageFrameBytes - 256;
constexpr size_t kClipUdpDirectThreshold = 1400;                 // <= 1400 B text goes via fast UDP
constexpr size_t kClipUdpFallbackMaxBytes = 56 * 1024;           // Fallback to UDP only for text <= 56 KB
constexpr int kClipTcpConnectTimeoutMs = 2000;                   // 2000ms TCP connect timeout
constexpr DWORD kClipTcpIoTimeoutMs = 15000;                     // 15000ms connected SO_RCVTIMEO / SO_SNDTIMEO

struct ScopedComInit {
    HRESULT hr = E_FAIL;
    ScopedComInit() noexcept {
        hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    }
    ~ScopedComInit() {
        if (hr == S_OK || hr == S_FALSE) {
            CoUninitialize();
        }
    }
};

ComPtr<IWICImagingFactory> CreateWicFactory() {
    ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory2, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) {
        CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
    }
    return wic;
}

std::string CleanLowerDeviceId(const std::wstring& raw_w) {
    std::string s = detail::WideToUtf8(raw_w);
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if (c == '|' || c == '\r' || c == '\n' || c == ' ' || c == '\t') continue;
        if (c >= 'A' && c <= 'Z') out.push_back(static_cast<char>(c - 'A' + 'a'));
        else out.push_back(c);
    }
    return out;
}

std::string ResolvePersistentLocalDeviceId(const ShareConfig& cfg) {
    std::string id = CleanLowerDeviceId(cfg.device_id);
    if (!id.empty()) return id;
    static std::once_flag once;
    static std::string cached;
    std::call_once(once, []() {
        cached = CleanLowerDeviceId(LoadShareConfig().device_id);
        if (cached.empty()) {
            cached = CleanLowerDeviceId(GenerateShareToken()).substr(0, 16);
        }
    });
    return cached;
}

std::string LowerHexAscii(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

bool EncodeWicContainer(IWICImagingFactory* wic,
                        const uint8_t* pixels,
                        uint32_t width,
                        uint32_t height,
                        uint32_t stride,
                        const WICPixelFormatGUID& src_pf,
                        const GUID& container_guid,
                        float jpeg_quality,
                        std::string& out_bytes,
                        size_t max_out_bytes = kClipMaxImageFrameBytes) {
    out_bytes.clear();
    if (!wic || !pixels || width == 0 || height == 0) return false;

    ComPtr<IStream> stream;
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &stream)) || !stream) return false;

    ComPtr<IWICBitmapEncoder> enc;
    if (FAILED(wic->CreateEncoder(container_guid, nullptr, &enc)) || !enc) return false;
    if (FAILED(enc->Initialize(stream.Get(), WICBitmapEncoderNoCache))) return false;

    ComPtr<IWICBitmapFrameEncode> frame;
    ComPtr<IPropertyBag2> props;
    if (FAILED(enc->CreateNewFrame(&frame, &props)) || !frame) return false;
    if (container_guid == GUID_ContainerFormatJpeg && props) {
        PROPBAG2 opt{};
        wchar_t qname[] = L"ImageQuality";
        opt.pstrName = qname;
        VARIANT var{};
        VariantInit(&var);
        var.vt = VT_R4;
        var.fltVal = std::clamp(jpeg_quality, 0.40f, 0.98f);
        props->Write(1, &opt, &var);
    }
    if (FAILED(frame->Initialize(props.Get()))) return false;
    if (FAILED(frame->SetSize(width, height))) return false;

    WICPixelFormatGUID target_pf = src_pf;
    if (FAILED(frame->SetPixelFormat(&target_pf))) return false;

    const UINT buf_size = stride * height;
    if (target_pf == src_pf) {
        if (FAILED(frame->WritePixels(height, stride, buf_size, const_cast<BYTE*>(pixels)))) {
            return false;
        }
    } else {
        ComPtr<IWICBitmap> mem_bmp;
        if (FAILED(wic->CreateBitmapFromMemory(width, height, src_pf, stride, buf_size,
                                               const_cast<BYTE*>(pixels), &mem_bmp)) || !mem_bmp) {
            return false;
        }
        ComPtr<IWICFormatConverter> conv;
        if (FAILED(wic->CreateFormatConverter(&conv)) || !conv) return false;
        if (FAILED(conv->Initialize(mem_bmp.Get(), target_pf, WICBitmapDitherTypeNone,
                                    nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
            return false;
        }
        if (FAILED(frame->WriteSource(conv.Get(), nullptr))) return false;
    }
    if (FAILED(frame->Commit()) || FAILED(enc->Commit())) return false;

    STATSTG st{};
    if (FAILED(stream->Stat(&st, STATFLAG_NONAME)) || st.cbSize.QuadPart == 0 ||
        static_cast<uint64_t>(st.cbSize.QuadPart) > static_cast<uint64_t>(max_out_bytes)) {
        return false;
    }
    HGLOBAL hg = nullptr;
    if (FAILED(GetHGlobalFromStream(stream.Get(), &hg)) || !hg) return false;
    const void* ptr = GlobalLock(hg);
    if (!ptr) return false;
    out_bytes.assign(static_cast<const char*>(ptr), static_cast<size_t>(st.cbSize.QuadPart));
    GlobalUnlock(hg);
    return !out_bytes.empty();
}

} // namespace

std::string ComputeSha256Hex(const void* data, size_t len) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    uint8_t digest[32]{};
    bool ok = false;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0) {
        if (BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) == 0) {
            static const uint8_t kDummy = 0;
            PUCHAR ptr = (len > 0 && data != nullptr)
                ? reinterpret_cast<PUCHAR>(const_cast<void*>(data))
                : const_cast<PUCHAR>(&kDummy);
            if (BCryptHashData(hash, ptr, static_cast<ULONG>(len), 0) == 0 &&
                BCryptFinishHash(hash, digest, sizeof(digest), 0) == 0) {
                ok = true;
            }
            BCryptDestroyHash(hash);
        }
        BCryptCloseAlgorithmProvider(alg, 0);
    }
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out(64, '0');
    if (ok) {
        for (size_t i = 0; i < 32; ++i) {
            out[i * 2] = kHex[(digest[i] >> 4) & 0xF];
            out[i * 2 + 1] = kHex[digest[i] & 0xF];
        }
    }
    return out;
}

std::string ComputeSha256Hex(const std::string& data) {
    return ComputeSha256Hex(data.data(), data.size());
}

ImageDigest768 ComputeWhiteComposited16x16RgbDigest(const uint8_t* bgra, uint32_t width, uint32_t height) {
    ImageDigest768 out{};
    out.fill(255);
    if (!bgra || width == 0 || height == 0) return out;

    for (uint32_t gy = 0; gy < 16; ++gy) {
        const uint32_t y0 = (gy * height) / 16;
        const uint32_t y1 = std::min<uint32_t>(height, std::max<uint32_t>(y0 + 1, ((gy + 1) * height) / 16));
        for (uint32_t gx = 0; gx < 16; ++gx) {
            const uint32_t x0 = (gx * width) / 16;
            const uint32_t x1 = std::min<uint32_t>(width, std::max<uint32_t>(x0 + 1, ((gx + 1) * width) / 16));
            uint64_t sum_r = 0, sum_g = 0, sum_b = 0;
            uint64_t cnt = 0;
            for (uint32_t y = y0; y < y1; ++y) {
                const uint8_t* row = bgra + static_cast<size_t>(y) * width * 4;
                for (uint32_t x = x0; x < x1; ++x) {
                    const uint8_t* px = row + static_cast<size_t>(x) * 4;
                    const uint32_t b = px[0];
                    const uint32_t g = px[1];
                    const uint32_t r = px[2];
                    const uint32_t a = px[3];
                    const uint32_t inv_a = 255u - a;
                    sum_r += (r * a + 255u * inv_a + 127u) / 255u;
                    sum_g += (g * a + 255u * inv_a + 127u) / 255u;
                    sum_b += (b * a + 255u * inv_a + 127u) / 255u;
                    ++cnt;
                }
            }
            const size_t idx = (static_cast<size_t>(gy) * 16 + gx) * 3;
            if (cnt > 0) {
                out[idx + 0] = static_cast<uint8_t>((sum_r + cnt / 2) / cnt);
                out[idx + 1] = static_cast<uint8_t>((sum_g + cnt / 2) / cnt);
                out[idx + 2] = static_cast<uint8_t>((sum_b + cnt / 2) / cnt);
            }
        }
    }
    return out;
}

bool IsSameImageDigest(const ImageDigest768& a, const ImageDigest768& b) noexcept {
    uint32_t diff_sum = 0;
    for (size_t i = 0; i < 768; ++i) {
        diff_sum += static_cast<uint32_t>(std::abs(static_cast<int>(a[i]) - static_cast<int>(b[i])));
    }
    return diff_sum <= (4u * 768u); // mean(|A_i - B_i|) <= 4.0
}

ClipboardStormGuard::ClipboardStormGuard(std::string local_device_id)
    : local_id_(std::move(local_device_id)) {}

void ClipboardStormGuard::SetLocalDeviceId(std::string local_device_id) {
    if (!local_device_id.empty()) {
        local_id_ = std::move(local_device_id);
    }
}

bool ClipboardStormGuard::ShouldBroadcastLocal(const std::string& utf8_text, uint64_t now_ms,
                                               uint64_t& out_seq, std::string& out_hash) {
    if (utf8_text.empty() || utf8_text.size() > kClipMaxTextPayloadBytes) return false;
    const std::string h = ComputeSha256Hex(utf8_text);
    if (h == last_applied_remote_hash_ || now_ms < suppress_until_ms_) {
        return false;
    }
    if (h == last_sent_hash_) {
        return false;
    }
    if (last_broadcast_ms_ > 0 && now_ms < last_broadcast_ms_ + 250) {
        return false;
    }
    ++local_seq_;
    last_sent_hash_ = h;
    has_last_remote_img_digest_ = false;
    has_last_sent_img_digest_ = false;
    last_broadcast_ms_ = now_ms;
    out_seq = local_seq_;
    out_hash = h;
    return true;
}

bool ClipboardStormGuard::ShouldBroadcastLocalImage(const std::string& raw_image_bytes,
                                                    const ImageDigest768& digest,
                                                    uint64_t now_ms,
                                                    uint64_t& out_seq,
                                                    std::string& out_hash) {
    if (raw_image_bytes.empty() || raw_image_bytes.size() > kClipMaxImageRawBytes) return false;
    const std::string h = ComputeSha256Hex(raw_image_bytes);
    if (now_ms < suppress_until_ms_ || h == last_applied_remote_hash_) {
        return false;
    }
    if (has_last_remote_img_digest_ && IsSameImageDigest(digest, last_remote_img_digest_)) {
        return false;
    }
    if (h == last_sent_hash_ || (has_last_sent_img_digest_ && IsSameImageDigest(digest, last_sent_img_digest_))) {
        return false;
    }
    if (last_broadcast_ms_ > 0 && now_ms < last_broadcast_ms_ + 250) {
        return false;
    }
    ++local_seq_;
    last_sent_hash_ = h;
    last_sent_img_digest_ = digest;
    has_last_sent_img_digest_ = true;
    has_last_remote_img_digest_ = false;
    last_broadcast_ms_ = now_ms;
    out_seq = local_seq_;
    out_hash = h;
    return true;
}

bool ClipboardStormGuard::ShouldAcceptRemote(const std::string& origin_id, uint64_t seq,
                                             const std::string& content_hash, uint64_t now_ms) {
    if (origin_id.empty() || origin_id == local_id_) return false;
    auto it = peer_last_seq_.find(origin_id);
    if (it != peer_last_seq_.end() && seq <= it->second) {
        return false;
    }
    peer_last_seq_[origin_id] = seq;
    if (content_hash.empty() || content_hash == last_sent_hash_ || content_hash == last_applied_remote_hash_) {
        return false;
    }
    last_applied_remote_hash_ = content_hash;
    last_sent_hash_ = content_hash;
    has_last_remote_img_digest_ = false;
    suppress_until_ms_ = now_ms + 1500;
    return true;
}

void ClipboardStormGuard::RecordRemoteImageDigest(const ImageDigest768& digest, uint64_t now_ms) noexcept {
    last_remote_img_digest_ = digest;
    last_sent_img_digest_ = digest;
    has_last_remote_img_digest_ = true;
    has_last_sent_img_digest_ = true;
    suppress_until_ms_ = now_ms + 1500;
}

bool DecodeWireImageToBgra(const void* data, size_t len,
                           uint32_t& out_w, uint32_t& out_h,
                           std::vector<uint8_t>& out_bgra) {
    out_w = 0;
    out_h = 0;
    out_bgra.clear();
    if (!data || len == 0 || len > kClipMaxImageFrameBytes) return false;

    ScopedComInit com;
    auto wic = CreateWicFactory();
    if (!wic) return false;

    ComPtr<IWICStream> stream;
    if (FAILED(wic->CreateStream(&stream)) || !stream) return false;
    if (FAILED(stream->InitializeFromMemory(
            reinterpret_cast<WICInProcPointer>(const_cast<void*>(data)),
            static_cast<DWORD>(len)))) {
        return false;
    }

    ComPtr<IWICBitmapDecoder> dec;
    if (FAILED(wic->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnLoad, &dec)) || !dec) {
        return false;
    }
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(dec->GetFrame(0, &frame)) || !frame) return false;

    UINT w = 0, h = 0;
    if (FAILED(frame->GetSize(&w, &h)) || w == 0 || h == 0 || w > 16384 || h > 16384) return false;
    const uint64_t total_px_bytes = static_cast<uint64_t>(w) * h * 4ULL;
    if (total_px_bytes > 256ULL * 1024ULL * 1024ULL) return false;

    ComPtr<IWICFormatConverter> conv;
    if (FAILED(wic->CreateFormatConverter(&conv)) || !conv) return false;
    if (FAILED(conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppBGRA,
                                WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
        return false;
    }

    out_bgra.resize(static_cast<size_t>(total_px_bytes));
    if (FAILED(conv->CopyPixels(nullptr, w * 4, static_cast<UINT>(out_bgra.size()), out_bgra.data()))) {
        out_bgra.clear();
        return false;
    }
    out_w = w;
    out_h = h;
    return true;
}

bool EncodeBgraToWireImage(const uint8_t* bgra, uint32_t width, uint32_t height,
                           ClipboardImagePayload& out_payload,
                           bool force_jpeg) {
    out_payload = {};
    if (!bgra || width == 0 || height == 0 || width > 16384 || height > 16384) return false;

    ScopedComInit com;
    auto wic = CreateWicFactory();
    if (!wic) return false;

    out_payload.width = width;
    out_payload.height = height;
    out_payload.digest = ComputeWhiteComposited16x16RgbDigest(bgra, width, height);

    if (!force_jpeg) {
        std::string png_bytes;
        if (EncodeWicContainer(wic.Get(), bgra, width, height, width * 4,
                               GUID_WICPixelFormat32bppBGRA, GUID_ContainerFormatPng,
                               1.0f, png_bytes) &&
            png_bytes.size() <= kClipMaxImageRawBytes) {
            out_payload.mime = "image/png";
            out_payload.encoded_bytes = std::move(png_bytes);
            return true;
        }
    }

    // Fallback to white-composited 24-bit BGR -> JPEG when PNG > 16 MB or force_jpeg == true
    const size_t bgr_stride = (static_cast<size_t>(width) * 3 + 3) & ~static_cast<size_t>(3);
    std::vector<uint8_t> bgr(bgr_stride * height, 255);
    for (uint32_t y = 0; y < height; ++y) {
        const uint8_t* srow = bgra + static_cast<size_t>(y) * width * 4;
        uint8_t* drow = bgr.data() + static_cast<size_t>(y) * bgr_stride;
        for (uint32_t x = 0; x < width; ++x) {
            const uint32_t b = srow[x * 4 + 0];
            const uint32_t g = srow[x * 4 + 1];
            const uint32_t r = srow[x * 4 + 2];
            const uint32_t a = srow[x * 4 + 3];
            const uint32_t inv_a = 255u - a;
            drow[x * 3 + 0] = static_cast<uint8_t>((b * a + 255u * inv_a + 127u) / 255u);
            drow[x * 3 + 1] = static_cast<uint8_t>((g * a + 255u * inv_a + 127u) / 255u);
            drow[x * 3 + 2] = static_cast<uint8_t>((r * a + 255u * inv_a + 127u) / 255u);
        }
    }

    for (float q : {0.90f, 0.78f, 0.62f}) {
        std::string jpg_bytes;
        if (EncodeWicContainer(wic.Get(), bgr.data(), width, height, static_cast<uint32_t>(bgr_stride),
                               GUID_WICPixelFormat24bppBGR, GUID_ContainerFormatJpeg,
                               q, jpg_bytes) &&
            jpg_bytes.size() <= kClipMaxImageRawBytes) {
            out_payload.mime = "image/jpeg";
            out_payload.encoded_bytes = std::move(jpg_bytes);
            return true;
        }
    }
    return false;
}

bool DecodeCfDibBytesToBgra(const void* dib_data, size_t dib_size,
                            uint32_t& out_w, uint32_t& out_h,
                            std::vector<uint8_t>& out_bgra) {
    out_w = 0;
    out_h = 0;
    out_bgra.clear();
    if (!dib_data || dib_size < sizeof(BITMAPINFOHEADER)) return false;

    const auto* base = static_cast<const uint8_t*>(dib_data);
    BITMAPINFOHEADER bih{};
    std::memcpy(&bih, base, sizeof(BITMAPINFOHEADER));
    if (bih.biSize < sizeof(BITMAPINFOHEADER) || bih.biSize > dib_size) return false;
    if (bih.biWidth <= 0 || bih.biWidth > 16384 || bih.biHeight == 0 || std::abs(bih.biHeight) > 16384) {
        return false;
    }

    const uint32_t w = static_cast<uint32_t>(bih.biWidth);
    const uint32_t h = static_cast<uint32_t>(std::abs(bih.biHeight));
    const bool top_down = (bih.biHeight < 0);
    if (static_cast<uint64_t>(w) * h * 4ULL > 256ULL * 1024ULL * 1024ULL) return false;

    size_t pixel_offset = bih.biSize;
    uint32_t r_mask = 0x00FF0000u, g_mask = 0x0000FF00u, b_mask = 0x000000FFu;
    if (bih.biCompression == BI_BITFIELDS) {
        if (bih.biSize == sizeof(BITMAPINFOHEADER)) {
            if (pixel_offset + 12 > dib_size) return false;
            std::memcpy(&r_mask, base + pixel_offset + 0, 4);
            std::memcpy(&g_mask, base + pixel_offset + 4, 4);
            std::memcpy(&b_mask, base + pixel_offset + 8, 4);
            pixel_offset += 12;
        } else if (bih.biSize >= sizeof(BITMAPINFOHEADER) + 12) {
            std::memcpy(&r_mask, base + sizeof(BITMAPINFOHEADER) + 0, 4);
            std::memcpy(&g_mask, base + sizeof(BITMAPINFOHEADER) + 4, 4);
            std::memcpy(&b_mask, base + sizeof(BITMAPINFOHEADER) + 8, 4);
        }
    }
    uint32_t clr_count = bih.biClrUsed;
    if (clr_count == 0 && bih.biBitCount <= 8) {
        clr_count = 1u << bih.biBitCount;
    }
    pixel_offset += static_cast<size_t>(clr_count) * 4;
    if (pixel_offset >= dib_size) return false;

    if (bih.biBitCount == 32 && (bih.biCompression == BI_RGB || bih.biCompression == BI_BITFIELDS)) {
        const size_t row_bytes = static_cast<size_t>(w) * 4;
        if (pixel_offset + row_bytes * h > dib_size) return false;
        out_bgra.resize(row_bytes * h);

        auto mask_shift = [](uint32_t m) -> int {
            if (m == 0) return 0;
            int s = 0;
            while ((m & 1u) == 0u && s < 32) { m >>= 1u; ++s; }
            return s;
        };
        const bool standard_bgrx = (bih.biCompression == BI_RGB) ||
                                   (r_mask == 0x00FF0000u && g_mask == 0x0000FF00u && b_mask == 0x000000FFu);
        const int r_sh = mask_shift(r_mask);
        const int g_sh = mask_shift(g_mask);
        const int b_sh = mask_shift(b_mask);

        bool any_alpha = false;
        for (uint32_t y = 0; y < h; ++y) {
            const uint32_t sy = top_down ? y : (h - 1 - y);
            const uint8_t* srow = base + pixel_offset + static_cast<size_t>(sy) * row_bytes;
            uint8_t* drow = out_bgra.data() + static_cast<size_t>(y) * row_bytes;
            if (standard_bgrx) {
                std::memcpy(drow, srow, row_bytes);
                if (!any_alpha) {
                    for (size_t i = 3; i < row_bytes; i += 4) {
                        if (drow[i] != 0) { any_alpha = true; break; }
                    }
                }
            } else {
                for (uint32_t x = 0; x < w; ++x) {
                    uint32_t px = 0;
                    std::memcpy(&px, srow + x * 4, 4);
                    drow[x * 4 + 0] = static_cast<uint8_t>((px & b_mask) >> b_sh);
                    drow[x * 4 + 1] = static_cast<uint8_t>((px & g_mask) >> g_sh);
                    drow[x * 4 + 2] = static_cast<uint8_t>((px & r_mask) >> r_sh);
                    drow[x * 4 + 3] = 255;
                }
                any_alpha = true;
            }
        }
        if (!any_alpha) {
            for (size_t i = 3; i < out_bgra.size(); i += 4) {
                out_bgra[i] = 255;
            }
        }
        out_w = w;
        out_h = h;
        return true;
    }

    if (bih.biBitCount == 24 && bih.biCompression == BI_RGB) {
        const size_t src_stride = (static_cast<size_t>(w) * 3 + 3) & ~static_cast<size_t>(3);
        if (pixel_offset + src_stride * h > dib_size) return false;
        out_bgra.resize(static_cast<size_t>(w) * h * 4);
        for (uint32_t y = 0; y < h; ++y) {
            const uint32_t sy = top_down ? y : (h - 1 - y);
            const uint8_t* srow = base + pixel_offset + static_cast<size_t>(sy) * src_stride;
            uint8_t* drow = out_bgra.data() + static_cast<size_t>(y) * w * 4;
            for (uint32_t x = 0; x < w; ++x) {
                drow[x * 4 + 0] = srow[x * 3 + 0];
                drow[x * 4 + 1] = srow[x * 3 + 1];
                drow[x * 4 + 2] = srow[x * 3 + 2];
                drow[x * 4 + 3] = 255;
            }
        }
        out_w = w;
        out_h = h;
        return true;
    }

    // Fallback GDI conversion for 1/4/8/16-bit palette DIBs
    HDC screen_dc = GetDC(nullptr);
    if (!screen_dc) return false;
    BITMAPINFO dst_bi{};
    dst_bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    dst_bi.bmiHeader.biWidth = static_cast<LONG>(w);
    dst_bi.bmiHeader.biHeight = -static_cast<LONG>(h); // top-down output
    dst_bi.bmiHeader.biPlanes = 1;
    dst_bi.bmiHeader.biBitCount = 32;
    dst_bi.bmiHeader.biCompression = BI_RGB;
    void* section_bits = nullptr;
    HBITMAP hbmp = CreateDIBSection(screen_dc, &dst_bi, DIB_RGB_COLORS, &section_bits, nullptr, 0);
    bool ok = false;
    if (hbmp && section_bits) {
        HDC mem_dc = CreateCompatibleDC(screen_dc);
        if (mem_dc) {
            HGDIOBJ old_obj = SelectObject(mem_dc, hbmp);
            const int lines = StretchDIBits(
                mem_dc, 0, 0, static_cast<int>(w), static_cast<int>(h),
                0, 0, static_cast<int>(w), static_cast<int>(h),
                base + pixel_offset, reinterpret_cast<const BITMAPINFO*>(base),
                DIB_RGB_COLORS, SRCCOPY);
            if (lines > 0) {
                out_bgra.resize(static_cast<size_t>(w) * h * 4);
                std::memcpy(out_bgra.data(), section_bits, out_bgra.size());
                for (size_t i = 3; i < out_bgra.size(); i += 4) out_bgra[i] = 255;
                out_w = w;
                out_h = h;
                ok = true;
            }
            SelectObject(mem_dc, old_obj);
            DeleteDC(mem_dc);
        }
    }
    if (hbmp) DeleteObject(hbmp);
    ReleaseDC(nullptr, screen_dc);
    return ok;
}

std::vector<uint8_t> BuildCfDibBytesFromBgra(const uint8_t* bgra, uint32_t width, uint32_t height) {
    std::vector<uint8_t> out;
    if (!bgra || width == 0 || height == 0) return out;

    const size_t row_bytes = static_cast<size_t>(width) * 4;
    const size_t img_bytes = row_bytes * height;
    out.resize(sizeof(BITMAPINFOHEADER) + img_bytes);

    BITMAPINFOHEADER bih{};
    bih.biSize = sizeof(BITMAPINFOHEADER);
    bih.biWidth = static_cast<LONG>(width);
    bih.biHeight = static_cast<LONG>(height); // Standard bottom-up CF_DIB for maximum Win32 compatibility
    bih.biPlanes = 1;
    bih.biBitCount = 32;
    bih.biCompression = BI_RGB;
    bih.biSizeImage = static_cast<DWORD>(img_bytes);
    std::memcpy(out.data(), &bih, sizeof(bih));

    // Composite over white for legacy GDI CF_DIB readers while full alpha is preserved in "PNG"
    uint8_t* dst_base = out.data() + sizeof(BITMAPINFOHEADER);
    for (uint32_t y = 0; y < height; ++y) {
        const uint8_t* srow = bgra + static_cast<size_t>(height - 1 - y) * row_bytes;
        uint8_t* drow = dst_base + static_cast<size_t>(y) * row_bytes;
        for (uint32_t x = 0; x < width; ++x) {
            const uint32_t b = srow[x * 4 + 0];
            const uint32_t g = srow[x * 4 + 1];
            const uint32_t r = srow[x * 4 + 2];
            const uint32_t a = srow[x * 4 + 3];
            const uint32_t inv_a = 255u - a;
            drow[x * 4 + 0] = static_cast<uint8_t>((b * a + 255u * inv_a + 127u) / 255u);
            drow[x * 4 + 1] = static_cast<uint8_t>((g * a + 255u * inv_a + 127u) / 255u);
            drow[x * 4 + 2] = static_cast<uint8_t>((r * a + 255u * inv_a + 127u) / 255u);
            drow[x * 4 + 3] = 255;
        }
    }
    return out;
}

LocalClipboardKind ReadWindowsClipboardForSync(HWND owner_hwnd,
                                               std::wstring& out_text,
                                               ClipboardImagePayload& out_image) {
    out_text.clear();
    out_image = {};

    const UINT cf_png = RegisterClipboardFormatW(L"PNG");
    const UINT cf_png_mime = RegisterClipboardFormatW(L"image/png");

    bool opened = false;
    for (int retry = 0; retry < 5; ++retry) {
        if (OpenClipboard(owner_hwnd)) { opened = true; break; }
        Sleep(12);
    }
    if (!opened) return LocalClipboardKind::None;

    // Inspect ONLY actually present formats via EnumClipboardFormats(0) — NEVER request CF_DIBV5!
    bool has_hdrop = false;
    bool has_dib = false;
    bool has_unicode_text = false;
    UINT matched_png_fmt = 0;
    for (UINT fmt = EnumClipboardFormats(0); fmt != 0; fmt = EnumClipboardFormats(fmt)) {
        if (fmt == CF_HDROP) has_hdrop = true;
        else if (fmt == cf_png && matched_png_fmt == 0) matched_png_fmt = cf_png;
        else if (fmt == cf_png_mime && matched_png_fmt == 0) matched_png_fmt = cf_png_mime;
        else if (fmt == CF_DIB) has_dib = true;
        else if (fmt == CF_UNICODETEXT) has_unicode_text = true;
    }

    if (has_hdrop) {
        CloseClipboard();
        return LocalClipboardKind::FilesSkipped;
    }

    std::string raw_png_copy;
    std::vector<uint8_t> raw_dib_copy;
    std::wstring text_copy;

    if (matched_png_fmt != 0) {
        if (HANDLE h = GetClipboardData(matched_png_fmt)) {
            const SIZE_T sz = GlobalSize(h);
            if (sz > 0 && sz <= kClipMaxImageFrameBytes * 2) {
                if (const void* ptr = GlobalLock(h)) {
                    raw_png_copy.assign(static_cast<const char*>(ptr), sz);
                    GlobalUnlock(h);
                }
            }
        }
    }
    if (raw_png_copy.empty() && has_dib) {
        if (HANDLE h = GetClipboardData(CF_DIB)) {
            const SIZE_T sz = GlobalSize(h);
            if (sz >= sizeof(BITMAPINFOHEADER) && sz <= 256ULL * 1024ULL * 1024ULL) {
                if (const void* ptr = GlobalLock(h)) {
                    raw_dib_copy.resize(sz);
                    std::memcpy(raw_dib_copy.data(), ptr, sz);
                    GlobalUnlock(h);
                }
            }
        }
    }
    if (raw_png_copy.empty() && raw_dib_copy.empty() && has_unicode_text) {
        if (HANDLE h = GetClipboardData(CF_UNICODETEXT)) {
            if (const wchar_t* p = static_cast<const wchar_t*>(GlobalLock(h))) {
                const SIZE_T max_wchars = GlobalSize(h) / sizeof(wchar_t);
                size_t len = 0;
                while (len < max_wchars && len <= kClipMaxTextPayloadBytes && p[len] != L'\0') {
                    ++len;
                }
                if (len > 0 && len <= kClipMaxTextPayloadBytes) {
                    text_copy.assign(p, len);
                }
                GlobalUnlock(h);
            }
        }
    }

    CloseClipboard();

    // Decode / encode outside OpenClipboard so we never hold the global Windows clipboard lock during WIC work!
    if (!raw_png_copy.empty()) {
        // Trim any trailing zero padding from GlobalSize(HGLOBAL) allocation granularity using PNG IEND chunk if present
        if (raw_png_copy.size() >= 12) {
            for (size_t pos = raw_png_copy.size() - 8; pos >= 8; --pos) {
                if (std::memcmp(raw_png_copy.data() + pos, "IEND\xAE\x42\x60\x82", 8) == 0) {
                    raw_png_copy.resize(pos + 8);
                    break;
                }
                if (raw_png_copy.size() - pos > 64) break;
            }
        }
        uint32_t w = 0, h = 0;
        std::vector<uint8_t> bgra;
        if (DecodeWireImageToBgra(raw_png_copy.data(), raw_png_copy.size(), w, h, bgra)) {
            if (raw_png_copy.size() <= kClipMaxImageRawBytes) {
                out_image.mime = "image/png";
                out_image.width = w;
                out_image.height = h;
                out_image.digest = ComputeWhiteComposited16x16RgbDigest(bgra.data(), w, h);
                out_image.encoded_bytes = std::move(raw_png_copy);
                return LocalClipboardKind::Image;
            }
            if (EncodeBgraToWireImage(bgra.data(), w, h, out_image, true)) {
                return LocalClipboardKind::Image;
            }
        }
    }

    if (!raw_dib_copy.empty()) {
        uint32_t w = 0, h = 0;
        std::vector<uint8_t> bgra;
        if (DecodeCfDibBytesToBgra(raw_dib_copy.data(), raw_dib_copy.size(), w, h, bgra) &&
            EncodeBgraToWireImage(bgra.data(), w, h, out_image, false)) {
            return LocalClipboardKind::Image;
        }
    }

    if (!text_copy.empty()) {
        out_text = std::move(text_copy);
        return LocalClipboardKind::Text;
    }
    return LocalClipboardKind::None;
}

void QueryWindowsClipboardDirectPasteFormats(bool& out_has_hdrop,
                                             bool& out_has_image,
                                             bool& out_has_text) noexcept {
    const UINT cf_png = RegisterClipboardFormatW(L"PNG");
    const UINT cf_png_mime = RegisterClipboardFormatW(L"image/png");
    const UINT cf_cida = RegisterClipboardFormatW(L"Shell IDList Array");
    out_has_hdrop = IsClipboardFormatAvailable(CF_HDROP) != FALSE ||
                    (cf_cida != 0 && IsClipboardFormatAvailable(cf_cida) != FALSE);
    out_has_image = (cf_png != 0 && IsClipboardFormatAvailable(cf_png) != FALSE) ||
                    (cf_png_mime != 0 && IsClipboardFormatAvailable(cf_png_mime) != FALSE) ||
                    IsClipboardFormatAvailable(CF_DIB) != FALSE;
    out_has_text = IsClipboardFormatAvailable(CF_UNICODETEXT) != FALSE;
}

LocalClipboardKind ReadWindowsClipboardForDirectPaste(HWND owner_hwnd,
                                                      bool prefer_text_only,
                                                      std::wstring& out_text,
                                                      ClipboardImagePayload& out_png_image) {
    out_text.clear();
    out_png_image = {};

    const UINT cf_png = RegisterClipboardFormatW(L"PNG");
    const UINT cf_png_mime = RegisterClipboardFormatW(L"image/png");

    bool opened = false;
    for (int retry = 0; retry < 5; ++retry) {
        if (OpenClipboard(owner_hwnd)) { opened = true; break; }
        Sleep(12);
    }
    if (!opened) return LocalClipboardKind::None;

    bool has_dib = false;
    bool has_unicode_text = false;
    UINT matched_png_fmt = 0;
    for (UINT fmt = EnumClipboardFormats(0); fmt != 0; fmt = EnumClipboardFormats(fmt)) {
        if (fmt == cf_png && matched_png_fmt == 0) matched_png_fmt = cf_png;
        else if (fmt == cf_png_mime && matched_png_fmt == 0) matched_png_fmt = cf_png_mime;
        else if (fmt == CF_DIB) has_dib = true;
        else if (fmt == CF_UNICODETEXT) has_unicode_text = true;
    }

    constexpr size_t kMaxDirectSaveBytes = 64ULL * 1024ULL * 1024ULL; // 64 MB ceiling
    std::string raw_png_copy;
    std::vector<uint8_t> raw_dib_copy;
    std::wstring text_copy;

    if (!prefer_text_only) {
        if (matched_png_fmt != 0) {
            if (HANDLE h = GetClipboardData(matched_png_fmt)) {
                const SIZE_T sz = GlobalSize(h);
                if (sz > 0 && sz <= kMaxDirectSaveBytes) {
                    if (const void* ptr = GlobalLock(h)) {
                        raw_png_copy.assign(static_cast<const char*>(ptr), sz);
                        GlobalUnlock(h);
                    }
                }
            }
        }
        if (raw_png_copy.empty() && has_dib) {
            if (HANDLE h = GetClipboardData(CF_DIB)) {
                const SIZE_T sz = GlobalSize(h);
                if (sz >= sizeof(BITMAPINFOHEADER) && sz <= 256ULL * 1024ULL * 1024ULL) {
                    if (const void* ptr = GlobalLock(h)) {
                        raw_dib_copy.resize(sz);
                        std::memcpy(raw_dib_copy.data(), ptr, sz);
                        GlobalUnlock(h);
                    }
                }
            }
        }
    }

    if ((prefer_text_only || (raw_png_copy.empty() && raw_dib_copy.empty())) && has_unicode_text) {
        if (HANDLE h = GetClipboardData(CF_UNICODETEXT)) {
            if (const wchar_t* p = static_cast<const wchar_t*>(GlobalLock(h))) {
                const SIZE_T max_wchars = std::min<SIZE_T>(GlobalSize(h) / sizeof(wchar_t), kMaxDirectSaveBytes / sizeof(wchar_t));
                size_t len = 0;
                while (len < max_wchars && p[len] != L'\0') {
                    ++len;
                }
                if (len > 0) {
                    text_copy.assign(p, len);
                }
                GlobalUnlock(h);
            }
        }
    }

    CloseClipboard();

    if (!raw_png_copy.empty()) {
        if (raw_png_copy.size() >= 12) {
            for (size_t pos = raw_png_copy.size() - 8; pos >= 8; --pos) {
                if (std::memcmp(raw_png_copy.data() + pos, "IEND\xAE\x42\x60\x82", 8) == 0) {
                    raw_png_copy.resize(pos + 8);
                    break;
                }
                if (raw_png_copy.size() - pos > 64) break;
            }
        }
        uint32_t w = 0, h = 0;
        std::vector<uint8_t> bgra;
        if (DecodeWireImageToBgra(raw_png_copy.data(), raw_png_copy.size(), w, h, bgra)) {
            if (raw_png_copy.size() >= 8 &&
                std::memcmp(raw_png_copy.data(), "\x89PNG\r\n\x1a\n", 8) == 0) {
                out_png_image.mime = "image/png";
                out_png_image.width = w;
                out_png_image.height = h;
                out_png_image.encoded_bytes = std::move(raw_png_copy);
                return LocalClipboardKind::Image;
            }
            ScopedComInit com;
            auto wic = CreateWicFactory();
            std::string png_out;
            if (wic && EncodeWicContainer(wic.Get(), bgra.data(), w, h, w * 4,
                                          GUID_WICPixelFormat32bppBGRA, GUID_ContainerFormatPng,
                                          1.0f, png_out, kMaxDirectSaveBytes)) {
                out_png_image.mime = "image/png";
                out_png_image.width = w;
                out_png_image.height = h;
                out_png_image.encoded_bytes = std::move(png_out);
                return LocalClipboardKind::Image;
            }
        }
    }

    if (!raw_dib_copy.empty()) {
        uint32_t w = 0, h = 0;
        std::vector<uint8_t> bgra;
        if (DecodeCfDibBytesToBgra(raw_dib_copy.data(), raw_dib_copy.size(), w, h, bgra)) {
            ScopedComInit com;
            auto wic = CreateWicFactory();
            std::string png_out;
            if (wic && EncodeWicContainer(wic.Get(), bgra.data(), w, h, w * 4,
                                          GUID_WICPixelFormat32bppBGRA, GUID_ContainerFormatPng,
                                          1.0f, png_out, kMaxDirectSaveBytes)) {
                out_png_image.mime = "image/png";
                out_png_image.width = w;
                out_png_image.height = h;
                out_png_image.encoded_bytes = std::move(png_out);
                return LocalClipboardKind::Image;
            }
        }
    }

    if (!text_copy.empty()) {
        out_text = std::move(text_copy);
        return LocalClipboardKind::Text;
    }
    return LocalClipboardKind::None;
}

bool WriteRemoteImageToWindowsClipboard(HWND owner_hwnd,
                                        const void* encoded_bytes,
                                        size_t encoded_len,
                                        const std::string& mime) {
    uint32_t w = 0, h = 0;
    std::vector<uint8_t> bgra;
    if (!DecodeWireImageToBgra(encoded_bytes, encoded_len, w, h, bgra)) {
        return false;
    }

    std::string png_bytes;
    if (mime == "image/png") {
        png_bytes.assign(static_cast<const char*>(encoded_bytes), encoded_len);
    } else {
        ScopedComInit com;
        auto wic = CreateWicFactory();
        if (!wic || !EncodeWicContainer(wic.Get(), bgra.data(), w, h, w * 4,
                                        GUID_WICPixelFormat32bppBGRA, GUID_ContainerFormatPng,
                                        1.0f, png_bytes)) {
            return false;
        }
    }

    const std::vector<uint8_t> dib_bytes = BuildCfDibBytesFromBgra(bgra.data(), w, h);
    if (png_bytes.empty() || dib_bytes.empty()) return false;

    const UINT cf_png = RegisterClipboardFormatW(L"PNG");
    bool opened = false;
    for (int retry = 0; retry < 5; ++retry) {
        if (OpenClipboard(owner_hwnd)) { opened = true; break; }
        Sleep(12);
    }
    if (!opened) return false;

    EmptyClipboard();
    bool wrote_any = false;

    if (cf_png != 0) {
        if (HGLOBAL h_png = GlobalAlloc(GMEM_MOVEABLE, png_bytes.size())) {
            if (void* p = GlobalLock(h_png)) {
                std::memcpy(p, png_bytes.data(), png_bytes.size());
                GlobalUnlock(h_png);
                if (SetClipboardData(cf_png, h_png)) wrote_any = true;
                else GlobalFree(h_png);
            } else {
                GlobalFree(h_png);
            }
        }
    }
    if (HGLOBAL h_dib = GlobalAlloc(GMEM_MOVEABLE, dib_bytes.size())) {
        if (void* p = GlobalLock(h_dib)) {
            std::memcpy(p, dib_bytes.data(), dib_bytes.size());
            GlobalUnlock(h_dib);
            if (SetClipboardData(CF_DIB, h_dib)) wrote_any = true;
            else GlobalFree(h_dib);
        } else {
            GlobalFree(h_dib);
        }
    }

    CloseClipboard();
    return wrote_any;
}

namespace {

constexpr const char* kClipPrefix = "BLINK_CLIP_V1|";
constexpr const char* kClipImgPrefix = "BLINK_CLIP_IMG_V1|";
constexpr size_t kClipImgPrefixLen = 18;
constexpr const char* kClipHelloPrefix = "BLINK_CLIP_HELLO|";
constexpr const char* kClipHelloAckPrefix = "BLINK_CLIP_HELLO_ACK|";
constexpr uint64_t kPeerTtlMs = 20000;

struct OutboundClipJob {
    bool valid = false;
    bool is_image = false;
    std::string packet;
    size_t raw_text_len = 0;
    uint16_t port = 52442;
    std::wstring bind_ip;
    std::vector<ClipboardPeerInfo> peers;
};

std::mutex g_clip_mu;
std::atomic<bool> g_clip_running{false};
std::atomic<int> g_clip_active_workers{0};
std::thread g_clip_thread;
std::thread g_clip_tcp_thread;
std::thread g_clip_send_thread;
std::mutex g_clip_send_mu;
std::condition_variable g_clip_send_cv;
OutboundClipJob g_pending_outbound;
SOCKET g_clip_sock = INVALID_SOCKET;
SOCKET g_clip_tcp_sock = INVALID_SOCKET;
ShareConfig g_clip_cfg;
uint16_t g_clip_port = 0;
RemoteClipboardCallback g_clip_cb;
RemoteClipboardImageCallback g_clip_img_cb;
std::wstring g_clip_last_err;
ClipboardStormGuard g_guard(detail::WideToUtf8(GenerateShareToken()).substr(0, 16));
std::unordered_map<std::string, ClipboardPeerInfo> g_clip_peers;

struct WorkerCounterGuard {
    WorkerCounterGuard() { g_clip_active_workers.fetch_add(1, std::memory_order_relaxed); }
    ~WorkerCounterGuard() { g_clip_active_workers.fetch_sub(1, std::memory_order_relaxed); }
};

std::string RoomHash(const ShareConfig& cfg) {
    if (cfg.clipboard_room_key.empty()) return "public";
    return ComputeSha256Hex("blink-room:" + detail::WideToUtf8(cfg.clipboard_room_key)).substr(0, 16);
}

std::string SanitizedDeviceName(const ShareConfig& cfg) {
    std::string dev = detail::WideToUtf8(cfg.device_name.empty() ? L"Blink-PC" : cfg.device_name);
    for (char& ch : dev) {
        if (ch == '|' || ch == '\r' || ch == '\n') ch = '_';
    }
    return dev;
}

uint32_t PrefixMaskHost(uint8_t plen) {
    const uint8_t p = (plen >= 1 && plen <= 32) ? plen : 24;
    return (p >= 32) ? 0xFFFFFFFFu : (0xFFFFFFFFu << (32 - p));
}

bool ParseIpv4ToHost(const std::wstring& ip, uint32_t& out_h) {
    in_addr a{};
    if (InetPtonW(AF_INET, ip.c_str(), &a) != 1) return false;
    out_h = ntohl(a.s_addr);
    return true;
}

std::wstring PickLocalIpForPeer(const ShareConfig& cfg, const sockaddr_in* peer_addr) {
    if (!cfg.bind_ip.empty()) return PickPrimaryLanIp(cfg.bind_ip);
    if (peer_addr != nullptr) {
        const uint32_t peer_h = ntohl(peer_addr->sin_addr.s_addr);
        if ((peer_h >> 24) != 127) {
            for (const auto& ad : EnumerateLanAdapters()) {
                if (ad.is_virtual) continue;
                uint32_t ad_h = 0;
                if (!ParseIpv4ToHost(ad.ip, ad_h)) continue;
                const uint32_t m = PrefixMaskHost(ad.prefix_len);
                if ((ad_h & m) == (peer_h & m)) return ad.ip;
            }
        }
    }
    return PickPrimaryLanIp(cfg.bind_ip);
}

std::string BuildHelloPacket(const ShareConfig& cfg, bool is_ack, const sockaddr_in* to_peer = nullptr) {
    const std::string pref_ip = detail::WideToUtf8(PickLocalIpForPeer(cfg, to_peer));
    return std::string(is_ack ? kClipHelloAckPrefix : kClipHelloPrefix) +
           g_guard.LocalDeviceId() + "|" +
           RoomHash(cfg) + "|" +
           SanitizedDeviceName(cfg) + "|" +
           pref_ip + "|" +
           std::to_string(cfg.clipboard_port);
}

void SendUdpPacketToPeer(const std::string& pkt, const std::wstring& target_ip, uint16_t port,
                         const std::wstring& bind_ip) {
    if (target_ip.empty() || port == 0 || pkt.size() > 65000) return;
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return;
    if (!bind_ip.empty() && !target_ip.starts_with(L"127.")) {
        sockaddr_in loc{};
        loc.sin_family = AF_INET;
        loc.sin_port = 0;
        if (InetPtonW(AF_INET, bind_ip.c_str(), &loc.sin_addr) == 1) {
            bind(s, reinterpret_cast<const sockaddr*>(&loc), sizeof(loc));
        }
    }
    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(port);
    if (InetPtonW(AF_INET, target_ip.c_str(), &dst.sin_addr) == 1) {
        sendto(s, pkt.data(), static_cast<int>(pkt.size()), 0,
               reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
    }
    closesocket(s);
}

void BroadcastUdpPacket(const std::string& pkt, uint16_t port, const std::wstring& preferred_bind_ip,
                        const std::vector<ClipboardPeerInfo>& known_peers) {
    if (pkt.size() > 65000) return;
    const auto adapters = EnumerateLanAdapters();

    auto send_on = [&](const std::wstring& bind_ip, const std::wstring& bcast_ip) {
        SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (s == INVALID_SOCKET) return;
        BOOL bcast = TRUE;
        setsockopt(s, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&bcast), sizeof(bcast));
        if (!bind_ip.empty()) {
            sockaddr_in loc{};
            loc.sin_family = AF_INET;
            loc.sin_port = 0;
            if (InetPtonW(AF_INET, bind_ip.c_str(), &loc.sin_addr) == 1) {
                bind(s, reinterpret_cast<const sockaddr*>(&loc), sizeof(loc));
            }
        }
        sockaddr_in dst{};
        dst.sin_family = AF_INET;
        dst.sin_port = htons(port);
        dst.sin_addr.s_addr = INADDR_BROADCAST;
        sendto(s, pkt.data(), static_cast<int>(pkt.size()), 0, reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));

        std::wstring eff_bcast = bcast_ip;
        if (eff_bcast.empty() && !bind_ip.empty()) {
            for (const auto& ad : adapters) {
                if (ad.ip == bind_ip && !ad.broadcast_ip.empty()) {
                    eff_bcast = ad.broadcast_ip;
                    break;
                }
            }
            if (eff_bcast.empty()) {
                eff_bcast = ComputeDirectedBroadcastIp(bind_ip, 24);
            }
        }
        if (!eff_bcast.empty() && eff_bcast != L"255.255.255.255") {
            in_addr sub_bin{};
            if (InetPtonW(AF_INET, eff_bcast.c_str(), &sub_bin) == 1) {
                sockaddr_in sub{};
                sub.sin_family = AF_INET;
                sub.sin_port = htons(port);
                sub.sin_addr = sub_bin;
                sendto(s, pkt.data(), static_cast<int>(pkt.size()), 0, reinterpret_cast<const sockaddr*>(&sub), sizeof(sub));
            }
        }
        closesocket(s);
    };

    if (!preferred_bind_ip.empty()) {
        send_on(preferred_bind_ip, L"");
    } else {
        bool sent_phys = false;
        for (const auto& a : adapters) {
            if (!a.is_virtual) {
                send_on(a.ip, a.broadcast_ip);
                sent_phys = true;
            }
        }
        if (!sent_phys) send_on(L"", L"");
    }

    for (const auto& peer : known_peers) {
        SendUdpPacketToPeer(pkt, peer.ip, peer.port, preferred_bind_ip);
    }
}

bool SendAllTcp(SOCKET s, const char* data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        const int n = send(s, data + sent, static_cast<int>(std::min<size_t>(len - sent, 65536)), 0);
        if (n <= 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

bool RecvExactTcp(SOCKET s, char* dst, size_t len) {
    size_t got = 0;
    while (got < len) {
        const int n = recv(s, dst + got, static_cast<int>(std::min<size_t>(len - got, 65536)), 0);
        if (n <= 0) return false;
        got += static_cast<size_t>(n);
    }
    return true;
}

bool SendTcpFrameToPeer(const std::string& pkt, size_t max_allowed_bytes,
                        const std::wstring& target_ip, uint16_t port,
                        const std::wstring& bind_ip) {
    if (target_ip.empty() || port == 0 || pkt.empty() || pkt.size() > max_allowed_bytes) {
        return false;
    }
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return false;

    if (!bind_ip.empty() && !target_ip.starts_with(L"127.")) {
        sockaddr_in loc{};
        loc.sin_family = AF_INET;
        loc.sin_port = 0;
        if (InetPtonW(AF_INET, bind_ip.c_str(), &loc.sin_addr) == 1) {
            bind(s, reinterpret_cast<const sockaddr*>(&loc), sizeof(loc));
        }
    }

    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(port);
    if (InetPtonW(AF_INET, target_ip.c_str(), &dst.sin_addr) != 1) {
        closesocket(s);
        return false;
    }

    u_long nonblock = 1;
    ioctlsocket(s, FIONBIO, &nonblock);
    const int rc = connect(s, reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
    bool connected = (rc == 0);
    if (!connected && WSAGetLastError() == WSAEWOULDBLOCK) {
        fd_set wfds{};
        FD_ZERO(&wfds);
        FD_SET(s, &wfds);
        timeval tv{};
        tv.tv_sec = kClipTcpConnectTimeoutMs / 1000;
        tv.tv_usec = (kClipTcpConnectTimeoutMs % 1000) * 1000;
        if (select(0, nullptr, &wfds, nullptr, &tv) > 0) {
            int so_err = 0;
            int opt_len = sizeof(so_err);
            if (getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&so_err), &opt_len) == 0 && so_err == 0) {
                connected = true;
            }
        }
    }
    if (!connected) {
        closesocket(s);
        return false;
    }

    nonblock = 0;
    ioctlsocket(s, FIONBIO, &nonblock);
    DWORD io_to = kClipTcpIoTimeoutMs;
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&io_to), sizeof(io_to));
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&io_to), sizeof(io_to));
    BOOL nodelay = TRUE;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));

    const uint32_t flen = static_cast<uint32_t>(pkt.size());
    const uint8_t hdr[4] = {
        static_cast<uint8_t>((flen >> 24) & 0xFFu),
        static_cast<uint8_t>((flen >> 16) & 0xFFu),
        static_cast<uint8_t>((flen >> 8) & 0xFFu),
        static_cast<uint8_t>(flen & 0xFFu)
    };
    const bool ok = SendAllTcp(s, reinterpret_cast<const char*>(hdr), 4) &&
                    SendAllTcp(s, pkt.data(), pkt.size());
    shutdown(s, SD_SEND);
    if (ok) {
        // Drain up to 120ms for peer EOF so Winsock never aborts in-flight receive buffers with TCP RST
        fd_set rfds{};
        FD_ZERO(&rfds);
        FD_SET(s, &rfds);
        timeval drain_tv{0, 120000};
        if (select(0, &rfds, nullptr, nullptr, &drain_tv) > 0) {
            char sink[64];
            recv(s, sink, sizeof(sink), 0);
        }
    }
    closesocket(s);
    return ok;
}

void PruneExpiredPeersLocked(uint64_t now_ms) {
    for (auto it = g_clip_peers.begin(); it != g_clip_peers.end(); ) {
        if (now_ms > it->second.last_seen_ms && (now_ms - it->second.last_seen_ms) > kPeerTtlMs) {
            it = g_clip_peers.erase(it);
        } else {
            ++it;
        }
    }
}

void RefreshKnownPeerLocked(const std::string& origin_id, const std::string& sender_name,
                            const std::wstring& src_ip, uint16_t default_port) {
    if (origin_id.empty() || origin_id == g_guard.LocalDeviceId() || src_ip.empty()) return;
    auto it = g_clip_peers.find(origin_id);
    if (it == g_clip_peers.end()) {
        ClipboardPeerInfo info;
        info.device_id = detail::Utf8ToWide(origin_id);
        info.device_name = detail::Utf8ToWide(sender_name.empty() ? "Blink-PC" : sender_name);
        info.ip = src_ip;
        info.port = default_port;
        info.last_seen_ms = GetTickCount64();
        g_clip_peers[origin_id] = std::move(info);
    } else {
        it->second.ip = src_ip;
        if (!sender_name.empty()) {
            it->second.device_name = detail::Utf8ToWide(sender_name);
        }
        it->second.last_seen_ms = GetTickCount64();
    }
}

void ProcessClipTextPayload(const std::string& pkt, const std::wstring& src_ip) {
    if (!g_clip_running.load()) return;
    if (!pkt.starts_with(kClipPrefix)) return;

    // Format: BLINK_CLIP_V1|<origin_id>|<seq>|<sha256>|<room_hash>|<sender_name>|<utf8_text>
    std::vector<std::string> fields;
    fields.reserve(5);
    size_t pos = std::strlen(kClipPrefix);
    for (int i = 0; i < 5; ++i) {
        const size_t bar = pkt.find('|', pos);
        if (bar == std::string::npos) { fields.clear(); break; }
        fields.push_back(pkt.substr(pos, bar - pos));
        pos = bar + 1;
    }
    if (fields.size() != 5 || pos >= pkt.size()) return;
    const std::string text_utf8 = pkt.substr(pos);
    if (text_utf8.empty() || text_utf8.size() > kClipMaxTextPayloadBytes) return;

    const std::string& origin_id = fields[0];
    const uint64_t seq = _strtoui64(fields[1].c_str(), nullptr, 10);
    const std::string sha = LowerHexAscii(fields[2]);
    const std::string& room = fields[3];
    const std::string& sender = fields[4];

    if (ComputeSha256Hex(text_utf8) != sha) return;

    RemoteClipboardCallback cb;
    bool accept = false;
    {
        std::lock_guard<std::mutex> lock(g_clip_mu);
        if (!g_clip_cfg.clipboard_sync_enabled) return;
        if (room != RoomHash(g_clip_cfg)) return;

        RefreshKnownPeerLocked(origin_id, sender, src_ip, g_clip_cfg.clipboard_port);
        accept = g_guard.ShouldAcceptRemote(origin_id, seq, sha, GetTickCount64());
        if (accept) cb = g_clip_cb;
    }
    if (accept && cb) {
        cb(detail::Utf8ToWide(sender), detail::Utf8ToWide(text_utf8));
    }
}

void ProcessClipImagePayload(const std::string& pkt, const std::wstring& src_ip) {
    if (!g_clip_running.load()) return;
    if (pkt.size() <= kClipImgPrefixLen || std::memcmp(pkt.data(), kClipImgPrefix, kClipImgPrefixLen) != 0) {
        return;
    }

    // Wire format:
    // BLINK_CLIP_IMG_V1|<origin_id>|<seq>|<sha256_hex>|<room_hash>|<sender_name>|<mime>|<width>x<height>|<raw_image_bytes>
    std::string fields[7];
    size_t pos = kClipImgPrefixLen; // right after 1st '|'
    for (int i = 0; i < 7; ++i) {
        const size_t bar = pkt.find('|', pos);
        if (bar == std::string::npos) return;
        fields[i] = pkt.substr(pos, bar - pos);
        pos = bar + 1;
    }
    if (pos >= pkt.size()) return;

    const std::string& origin_id = fields[0];
    const uint64_t seq = _strtoui64(fields[1].c_str(), nullptr, 10);
    const std::string sha = LowerHexAscii(fields[2]);
    const std::string& room = fields[3];
    const std::string& sender = fields[4];
    const std::string& mime = fields[5];
    const std::string& dim_spec = fields[6];

    if (sha.size() != 64) return;
    if (mime != "image/png" && mime != "image/jpeg" && mime != "image/webp") return;

    size_t xpos = dim_spec.find('x');
    if (xpos == std::string::npos) xpos = dim_spec.find('X');
    if (xpos == std::string::npos || xpos == 0 || xpos + 1 >= dim_spec.size()) return;
    const uint32_t adv_w = static_cast<uint32_t>(std::strtoul(dim_spec.substr(0, xpos).c_str(), nullptr, 10));
    const uint32_t adv_h = static_cast<uint32_t>(std::strtoul(dim_spec.substr(xpos + 1).c_str(), nullptr, 10));
    if (adv_w == 0 || adv_h == 0 || adv_w > 16384 || adv_h > 16384) return;

    const char* raw_ptr = pkt.data() + pos;
    const size_t raw_len = pkt.size() - pos;
    if (raw_len == 0 || raw_len > kClipMaxImageRawBytes) return;
    if (ComputeSha256Hex(raw_ptr, raw_len) != sha) return;

    // Pre-check room & duplicate before WIC decode to save CPU on duplicates
    {
        std::lock_guard<std::mutex> lock(g_clip_mu);
        if (!g_clip_cfg.clipboard_sync_enabled) return;
        if (room != RoomHash(g_clip_cfg)) return;
        if (origin_id.empty() || origin_id == g_guard.LocalDeviceId()) return;
    }

    uint32_t dec_w = 0, dec_h = 0;
    std::vector<uint8_t> bgra;
    if (!DecodeWireImageToBgra(raw_ptr, raw_len, dec_w, dec_h, bgra)) return;
    const ImageDigest768 digest = ComputeWhiteComposited16x16RgbDigest(bgra.data(), dec_w, dec_h);
    bgra.clear();
    bgra.shrink_to_fit();

    RemoteClipboardImageCallback img_cb;
    bool accept = false;
    {
        std::lock_guard<std::mutex> lock(g_clip_mu);
        if (!g_clip_cfg.clipboard_sync_enabled || room != RoomHash(g_clip_cfg)) return;
        RefreshKnownPeerLocked(origin_id, sender, src_ip, g_clip_cfg.clipboard_port);
        const uint64_t now_ms = GetTickCount64();
        accept = g_guard.ShouldAcceptRemote(origin_id, seq, sha, now_ms);
        if (accept) {
            g_guard.RecordRemoteImageDigest(digest, now_ms);
            img_cb = g_clip_img_cb;
        }
    }
    if (accept && img_cb) {
        std::string raw_bytes(raw_ptr, raw_len);
        img_cb(detail::Utf8ToWide(sender), mime, dec_w, dec_h, std::move(raw_bytes));
    }
}

void HandleIncomingClipTcpClient(SOCKET cli, sockaddr_in from) {
    WorkerCounterGuard guard;
    DWORD rcv_to = kClipTcpIoTimeoutMs;
    setsockopt(cli, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&rcv_to), sizeof(rcv_to));
    setsockopt(cli, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&rcv_to), sizeof(rcv_to));

    uint8_t hdr[4]{};
    if (!RecvExactTcp(cli, reinterpret_cast<char*>(hdr), 4)) {
        closesocket(cli);
        return;
    }
    const uint32_t frame_len = (static_cast<uint32_t>(hdr[0]) << 24) |
                               (static_cast<uint32_t>(hdr[1]) << 16) |
                               (static_cast<uint32_t>(hdr[2]) << 8) |
                               static_cast<uint32_t>(hdr[3]);
    if (frame_len == 0 || frame_len > kClipMaxImageFrameBytes) {
        closesocket(cli);
        return;
    }

    // 18-byte magic pre-read: keeps BLINK_CLIP_V1| text strictly bounded to 256 KB while allowing 16 MB images!
    const uint32_t pre_len = std::min<uint32_t>(frame_len, static_cast<uint32_t>(kClipImgPrefixLen));
    char pre[18]{};
    if (!RecvExactTcp(cli, pre, pre_len)) {
        closesocket(cli);
        return;
    }

    const size_t txt_pref_len = std::strlen(kClipPrefix);
    const bool is_text_frame = (pre_len >= txt_pref_len && std::memcmp(pre, kClipPrefix, txt_pref_len) == 0);
    const bool is_img_frame = (pre_len == kClipImgPrefixLen && std::memcmp(pre, kClipImgPrefix, kClipImgPrefixLen) == 0);

    if (!is_text_frame && !is_img_frame) {
        closesocket(cli);
        return;
    }
    if (is_text_frame && frame_len > kClipMaxTextPayloadBytes) {
        closesocket(cli);
        return;
    }

    std::string payload(frame_len, '\0');
    std::memcpy(payload.data(), pre, pre_len);
    const bool got_rest = (frame_len == pre_len) ||
                          RecvExactTcp(cli, payload.data() + pre_len, frame_len - pre_len);
    closesocket(cli);
    if (!got_rest || !g_clip_running.load()) return;

    wchar_t src_ip_buf[64]{};
    std::wstring src_ip;
    if (InetNtopW(AF_INET, &from.sin_addr, src_ip_buf, 64)) {
        src_ip = src_ip_buf;
    }
    if (is_img_frame) {
        ProcessClipImagePayload(payload, src_ip);
    } else {
        ProcessClipTextPayload(payload, src_ip);
    }
}

void ClipOutboundSenderProc() {
    while (g_clip_running.load()) {
        OutboundClipJob job;
        {
            std::unique_lock<std::mutex> lk(g_clip_send_mu);
            g_clip_send_cv.wait(lk, []() {
                return !g_clip_running.load() || g_pending_outbound.valid;
            });
            if (!g_clip_running.load()) break;
            job = std::move(g_pending_outbound);
            g_pending_outbound.valid = false;
        }
        if (!job.valid || job.packet.empty()) continue;

        if (job.is_image) {
            for (const auto& peer : job.peers) {
                if (!g_clip_running.load()) break;
                SendTcpFrameToPeer(job.packet, kClipMaxImageFrameBytes, peer.ip, peer.port, job.bind_ip);
            }
        } else {
            bool any_failed = job.peers.empty();
            for (const auto& peer : job.peers) {
                if (!g_clip_running.load()) return;
                if (!SendTcpFrameToPeer(job.packet, kClipMaxTextPayloadBytes, peer.ip, peer.port, job.bind_ip)) {
                    any_failed = true;
                }
            }
            if (any_failed && job.raw_text_len <= kClipUdpFallbackMaxBytes && g_clip_running.load()) {
                BroadcastUdpPacket(job.packet, job.port, job.bind_ip, job.peers);
            }
        }
    }
}

void EnqueueOutboundClipJob(OutboundClipJob&& job) {
    {
        std::lock_guard<std::mutex> lk(g_clip_send_mu);
        job.valid = true;
        g_pending_outbound = std::move(job); // latest-wins slot prevents stale multi-MB queue buildup
    }
    g_clip_send_cv.notify_one();
}

void ClipTcpAcceptProc() {
    while (g_clip_running.load()) {
        SOCKET ls = INVALID_SOCKET;
        {
            std::lock_guard<std::mutex> lock(g_clip_mu);
            ls = g_clip_tcp_sock;
        }
        if (ls == INVALID_SOCKET) break;

        fd_set rfds{};
        FD_ZERO(&rfds);
        FD_SET(ls, &rfds);
        timeval tv{0, 250000};
        if (select(0, &rfds, nullptr, nullptr, &tv) <= 0) continue;

        sockaddr_in from{};
        int fromlen = sizeof(from);
        SOCKET cli = accept(ls, reinterpret_cast<sockaddr*>(&from), &fromlen);
        if (cli == INVALID_SOCKET) continue;

        if (g_clip_active_workers.load(std::memory_order_relaxed) >= 16) {
            closesocket(cli);
            continue;
        }
        std::thread(HandleIncomingClipTcpClient, cli, from).detach();
    }
}

void ClipListenerProc() {
    std::vector<char> buf(64 * 1024);
    uint64_t last_hello_ms = 0;

    while (g_clip_running.load()) {
        const uint64_t now = GetTickCount64();
        if (last_hello_ms == 0 || now - last_hello_ms >= 4000) {
            last_hello_ms = now;
            ProbeClipboardPeers();
        }

        SOCKET s = INVALID_SOCKET;
        {
            std::lock_guard<std::mutex> lock(g_clip_mu);
            s = g_clip_sock;
            PruneExpiredPeersLocked(now);
        }
        if (s == INVALID_SOCKET) break;

        fd_set rfds{};
        FD_ZERO(&rfds);
        FD_SET(s, &rfds);
        timeval tv{0, 250000};
        if (select(0, &rfds, nullptr, nullptr, &tv) <= 0) continue;

        sockaddr_in from{};
        int fromlen = sizeof(from);
        const int n = recvfrom(s, buf.data(), static_cast<int>(buf.size() - 1), 0,
                               reinterpret_cast<sockaddr*>(&from), &fromlen);
        if (n <= 0) continue;
        std::string pkt(buf.data(), static_cast<size_t>(n));

        wchar_t src_ip_buf[64]{};
        std::wstring src_ip;
        if (InetNtopW(AF_INET, &from.sin_addr, src_ip_buf, 64)) {
            src_ip = src_ip_buf;
        }

        const bool is_hello = pkt.starts_with(kClipHelloPrefix);
        const bool is_ack = pkt.starts_with(kClipHelloAckPrefix);
        if (is_hello || is_ack) {
            const size_t pref_len = std::strlen(is_hello ? kClipHelloPrefix : kClipHelloAckPrefix);
            std::vector<std::string> fields;
            size_t pos = pref_len;
            while (pos <= pkt.size()) {
                const size_t bar = pkt.find('|', pos);
                if (bar == std::string::npos) {
                    fields.push_back(pkt.substr(pos));
                    break;
                }
                fields.push_back(pkt.substr(pos, bar - pos));
                pos = bar + 1;
            }
            if (fields.size() >= 5) {
                const std::string& origin_id = fields[0];
                const std::string& room = fields[1];
                const std::string& dev_name = fields[2];
                const std::string& adv_ip = fields[3];
                const uint16_t peer_port = static_cast<uint16_t>(std::atoi(fields[4].c_str()));

                if (!origin_id.empty() && origin_id != g_guard.LocalDeviceId()) {
                    const std::wstring adv_ip_w = (!adv_ip.empty() && adv_ip != "127.0.0.1")
                        ? detail::Utf8ToWide(adv_ip)
                        : std::wstring{};
                    std::wstring ack_ip = SelectReachablePeerIp(src_ip, adv_ip_w, EnumerateLanAdapters());
                    if (ack_ip.empty()) ack_ip = src_ip;

                    std::string ack_pkt;
                    std::wstring bind_ip_copy;
                    uint16_t reply_port = peer_port ? peer_port : 52442;
                    {
                        std::lock_guard<std::mutex> lock(g_clip_mu);
                        if (g_clip_cfg.clipboard_sync_enabled && room == RoomHash(g_clip_cfg)) {
                            ClipboardPeerInfo info;
                            info.device_id = detail::Utf8ToWide(origin_id);
                            info.device_name = detail::Utf8ToWide(dev_name.empty() ? "Blink-PC" : dev_name);
                            info.ip = ack_ip;
                            info.port = reply_port;
                            info.last_seen_ms = GetTickCount64();
                            g_clip_peers[origin_id] = std::move(info);
                            if (is_hello) {
                                ack_pkt = BuildHelloPacket(g_clip_cfg, true, &from);
                                bind_ip_copy = g_clip_cfg.bind_ip;
                            }
                        }
                    }
                    if (!ack_pkt.empty() && !ack_ip.empty()) {
                        SendUdpPacketToPeer(ack_pkt, ack_ip, reply_port, bind_ip_copy);
                    }
                }
            }
            continue;
        }

        ProcessClipTextPayload(pkt, src_ip);
    }
}

} // namespace

void StopClipboardSync() {
    g_clip_running.store(false);
    g_clip_send_cv.notify_all();
    {
        std::lock_guard<std::mutex> lock(g_clip_mu);
        if (g_clip_sock != INVALID_SOCKET) {
            closesocket(g_clip_sock);
            g_clip_sock = INVALID_SOCKET;
        }
        if (g_clip_tcp_sock != INVALID_SOCKET) {
            closesocket(g_clip_tcp_sock);
            g_clip_tcp_sock = INVALID_SOCKET;
        }
        g_clip_port = 0;
        g_clip_peers.clear();
    }
    {
        std::lock_guard<std::mutex> lk(g_clip_send_mu);
        g_pending_outbound = {};
    }
    if (g_clip_thread.joinable()) g_clip_thread.join();
    if (g_clip_tcp_thread.joinable()) g_clip_tcp_thread.join();
    if (g_clip_send_thread.joinable()) g_clip_send_thread.join();
    for (int wait_i = 0; wait_i < 25 && g_clip_active_workers.load(std::memory_order_relaxed) > 0; ++wait_i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
}

bool StartOrUpdateClipboardSync(const ShareConfig& cfg,
                                RemoteClipboardCallback on_remote_text,
                                std::wstring* out_err,
                                RemoteClipboardImageCallback on_remote_image) {
    if (!cfg.clipboard_sync_enabled) {
        StopClipboardSync();
        {
            std::lock_guard<std::mutex> lock(g_clip_mu);
            g_clip_last_err.clear();
        }
        return true;
    }
    if (!detail::EnsureNetStackInit()) {
        std::wstring err = L"Winsock 初始化失败";
        {
            std::lock_guard<std::mutex> lock(g_clip_mu);
            g_clip_last_err = err;
        }
        if (out_err) *out_err = err;
        return false;
    }

    const std::string resolved_dev_id = ResolvePersistentLocalDeviceId(cfg);
    bool need_rebind = false;
    bool room_changed = false;
    {
        std::lock_guard<std::mutex> lock(g_clip_mu);
        g_clip_cb = std::move(on_remote_text);
        g_clip_img_cb = std::move(on_remote_image);
        g_guard.SetLocalDeviceId(resolved_dev_id);
        need_rebind = (!g_clip_running.load() || g_clip_port != cfg.clipboard_port);
        room_changed = (RoomHash(g_clip_cfg) != RoomHash(cfg));
        if (!need_rebind) {
            g_clip_cfg = cfg;
            if (room_changed) g_clip_peers.clear();
            g_clip_last_err.clear();
        }
    }
    if (!need_rebind) {
        ProbeClipboardPeers();
        return true;
    }

    const auto saved_cb = [&]() {
        std::lock_guard<std::mutex> lock(g_clip_mu);
        return std::make_pair(g_clip_cb, g_clip_img_cb);
    }();
    StopClipboardSync();

    SOCKET s_udp = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s_udp == INVALID_SOCKET) {
        std::wstring err = L"创建 UDP 套接字失败";
        {
            std::lock_guard<std::mutex> lock(g_clip_mu);
            g_clip_last_err = err;
        }
        if (out_err) *out_err = err;
        return false;
    }
    BOOL reuse = TRUE;
    BOOL bcast = TRUE;
    setsockopt(s_udp, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));
    setsockopt(s_udp, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&bcast), sizeof(bcast));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(cfg.clipboard_port);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(s_udp, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
        const int wsa_err = WSAGetLastError();
        closesocket(s_udp);
        std::wstring err = L"UDP 端口 " + std::to_wstring(cfg.clipboard_port) +
                           L" 绑定失败 (WSA " + std::to_wstring(wsa_err) + L")";
        {
            std::lock_guard<std::mutex> lock(g_clip_mu);
            g_clip_last_err = err;
        }
        if (out_err) *out_err = err;
        return false;
    }

    SOCKET s_tcp = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s_tcp == INVALID_SOCKET) {
        closesocket(s_udp);
        std::wstring err = L"创建剪贴板 TCP 套接字失败";
        {
            std::lock_guard<std::mutex> lock(g_clip_mu);
            g_clip_last_err = err;
        }
        if (out_err) *out_err = err;
        return false;
    }
    setsockopt(s_tcp, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));
    if (bind(s_tcp, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0 ||
        listen(s_tcp, SOMAXCONN) != 0) {
        const int wsa_err = WSAGetLastError();
        closesocket(s_tcp);
        closesocket(s_udp);
        std::wstring err = L"剪贴板 TCP 端口 " + std::to_wstring(cfg.clipboard_port) +
                           L" 绑定失败 (WSA " + std::to_wstring(wsa_err) + L")";
        {
            std::lock_guard<std::mutex> lock(g_clip_mu);
            g_clip_last_err = err;
        }
        if (out_err) *out_err = err;
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(g_clip_mu);
        g_clip_cfg = cfg;
        g_clip_cb = saved_cb.first;
        g_clip_img_cb = saved_cb.second;
        g_guard = ClipboardStormGuard(resolved_dev_id);
        g_clip_sock = s_udp;
        g_clip_tcp_sock = s_tcp;
        g_clip_port = cfg.clipboard_port;
        g_clip_last_err.clear();
        g_clip_running.store(true);
    }
    g_clip_thread = std::thread(ClipListenerProc);
    g_clip_tcp_thread = std::thread(ClipTcpAcceptProc);
    g_clip_send_thread = std::thread(ClipOutboundSenderProc);
    ProbeClipboardPeers();
    return true;
}

bool IsClipboardSyncRunning() { return g_clip_running.load(); }

std::wstring GetClipboardSyncLastError() {
    std::lock_guard<std::mutex> lock(g_clip_mu);
    return g_clip_last_err;
}

void ProbeClipboardPeers() {
    if (!g_clip_running.load()) return;
    std::string pkt;
    uint16_t port = 52442;
    std::wstring bind_ip;
    std::vector<ClipboardPeerInfo> peers;
    {
        std::lock_guard<std::mutex> lock(g_clip_mu);
        if (!g_clip_cfg.clipboard_sync_enabled) return;
        pkt = BuildHelloPacket(g_clip_cfg, false);
        port = g_clip_cfg.clipboard_port;
        bind_ip = g_clip_cfg.bind_ip;
        for (const auto& kv : g_clip_peers) peers.push_back(kv.second);
    }
    BroadcastUdpPacket(pkt, port, bind_ip, peers);
}

std::vector<ClipboardPeerInfo> GetOnlineClipboardPeers() {
    std::lock_guard<std::mutex> lock(g_clip_mu);
    PruneExpiredPeersLocked(GetTickCount64());
    std::vector<ClipboardPeerInfo> out;
    out.reserve(g_clip_peers.size());
    for (const auto& kv : g_clip_peers) out.push_back(kv.second);
    std::sort(out.begin(), out.end(), [](const ClipboardPeerInfo& a, const ClipboardPeerInfo& b) {
        return a.device_name < b.device_name;
    });
    return out;
}

void NotifyLocalClipboardText(const std::wstring& text) {
    if (!g_clip_running.load() || text.empty()) return;
    const std::string utf8 = detail::WideToUtf8(text);
    if (utf8.empty() || utf8.size() > kClipMaxTextPayloadBytes) return;

    OutboundClipJob job;
    job.is_image = false;
    job.raw_text_len = utf8.size();
    {
        std::lock_guard<std::mutex> lock(g_clip_mu);
        if (!g_clip_cfg.clipboard_sync_enabled) return;
        const std::string room = RoomHash(g_clip_cfg);
        const std::string sender = SanitizedDeviceName(g_clip_cfg);
        const size_t est_hdr = std::strlen(kClipPrefix) + g_guard.LocalDeviceId().size() +
                               20 + 64 + room.size() + sender.size() + 6;
        if (est_hdr + utf8.size() > kClipMaxTextPayloadBytes) return;

        uint64_t seq = 0;
        std::string sha;
        if (!g_guard.ShouldBroadcastLocal(utf8, GetTickCount64(), seq, sha)) return;
        job.packet = std::string(kClipPrefix) + g_guard.LocalDeviceId() + "|" + std::to_string(seq) + "|" +
                     sha + "|" + room + "|" + sender + "|" + utf8;
        if (job.packet.size() > kClipMaxTextPayloadBytes) return;
        job.port = g_clip_cfg.clipboard_port;
        job.bind_ip = g_clip_cfg.bind_ip;
        PruneExpiredPeersLocked(GetTickCount64());
        for (const auto& kv : g_clip_peers) job.peers.push_back(kv.second);
    }

    if (utf8.size() <= kClipUdpDirectThreshold) {
        BroadcastUdpPacket(job.packet, job.port, job.bind_ip, job.peers);
        return;
    }
    EnqueueOutboundClipJob(std::move(job));
}

void NotifyLocalClipboardImage(ClipboardImagePayload payload) {
    if (!g_clip_running.load() || payload.encoded_bytes.empty() ||
        payload.width == 0 || payload.height == 0) {
        return;
    }
    if (payload.mime != "image/png" && payload.mime != "image/jpeg" && payload.mime != "image/webp") {
        return;
    }

    OutboundClipJob job;
    job.is_image = true;
    {
        std::lock_guard<std::mutex> lock(g_clip_mu);
        if (!g_clip_cfg.clipboard_sync_enabled) return;
        PruneExpiredPeersLocked(GetTickCount64());
        if (g_clip_peers.empty()) return;

        const std::string room = RoomHash(g_clip_cfg);
        const std::string sender = SanitizedDeviceName(g_clip_cfg);
        const std::string dims = std::to_string(payload.width) + "x" + std::to_string(payload.height);

        uint64_t seq = 0;
        std::string sha;
        if (!g_guard.ShouldBroadcastLocalImage(payload.encoded_bytes, payload.digest,
                                               GetTickCount64(), seq, sha)) {
            return;
        }

        std::string hdr = std::string(kClipImgPrefix) +
                          g_guard.LocalDeviceId() + "|" +
                          std::to_string(seq) + "|" +
                          sha + "|" +
                          room + "|" +
                          sender + "|" +
                          payload.mime + "|" +
                          dims + "|";
        if (hdr.size() + payload.encoded_bytes.size() > kClipMaxImageFrameBytes) {
            return;
        }
        job.packet.reserve(hdr.size() + payload.encoded_bytes.size());
        job.packet.append(hdr);
        job.packet.append(payload.encoded_bytes);
        job.port = g_clip_cfg.clipboard_port;
        job.bind_ip = g_clip_cfg.bind_ip;
        for (const auto& kv : g_clip_peers) job.peers.push_back(kv.second);
    }
    EnqueueOutboundClipJob(std::move(job));
}

} // namespace blink::remote

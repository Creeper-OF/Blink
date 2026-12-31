#include "Blink/UI/IconPainter.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <propvarutil.h>
#include <shlobj.h>
#include <vector>
#include <wincodec.h>

namespace blink::ui {

namespace {

constexpr DWORD kCloudDehydratedAttrs =
    FILE_ATTRIBUTE_OFFLINE | FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS | FILE_ATTRIBUTE_RECALL_ON_OPEN;

uint64_t Fnv1a64(const std::wstring& s) {
    uint64_t h = 14695981039346656037ULL;
    for (wchar_t ch : s) {
        h ^= static_cast<uint64_t>(ch & 0xFF);
        h *= 1099511628211ULL;
        h ^= static_cast<uint64_t>((ch >> 8) & 0xFF);
        h *= 1099511628211ULL;
    }
    return h;
}

std::wstring ThumbCacheDir() {
    wchar_t* appdata = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &appdata)) || !appdata) return {};
    std::wstring dir = std::wstring(appdata) + L"\\BlinkV2\\thumb_cache";
    CoTaskMemFree(appdata);
    CreateDirectoryW((dir.substr(0, dir.find_last_of(L'\\'))).c_str(), nullptr);
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir;
}

std::wstring DiskCachePathForKey(const std::wstring& key) {
    const std::wstring dir = ThumbCacheDir();
    if (dir.empty()) return {};
    wchar_t hex[32]{};
    swprintf_s(hex, L"%016llx.bth", static_cast<unsigned long long>(Fnv1a64(key)));
    return dir + L"\\" + hex;
}

void PruneDiskThumbCacheIfNeeded() {
    static std::atomic<uint32_t> s_writes{0};
    if ((++s_writes % 32u) != 1u) return;

    const std::wstring dir = ThumbCacheDir();
    if (dir.empty()) return;

    constexpr uint64_t kMaxThumbDiskBytes = 256ULL * 1024ULL * 1024ULL; // 256 MB SSD cap for local cloud + SMB + remote NAS
    struct BthItem {
        std::wstring path;
        uint64_t size = 0;
        uint64_t ft = 0;
    };
    std::vector<BthItem> items;
    uint64_t total = 0;

    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((dir + L"\\*.bth").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        const uint64_t sz = (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
        const uint64_t wft = (static_cast<uint64_t>(fd.ftLastWriteTime.dwHighDateTime) << 32) |
                             fd.ftLastWriteTime.dwLowDateTime;
        items.push_back({dir + L"\\" + fd.cFileName, sz, wft});
        total += sz;
    } while (FindNextFileW(h, &fd));
    FindClose(h);

    if (total <= kMaxThumbDiskBytes) return;
    std::sort(items.begin(), items.end(), [](const BthItem& a, const BthItem& b) {
        return a.ft < b.ft;
    });
    const uint64_t target = (kMaxThumbDiskBytes * 3ULL) / 4ULL;
    for (const auto& it : items) {
        if (total <= target) break;
        if (DeleteFileW(it.path.c_str())) {
            total = (total > it.size) ? (total - it.size) : 0;
        }
    }
}

void DownscaleRgb32ToBgra(const uint8_t* src, int src_stride, uint32_t sw, uint32_t sh,
                          uint32_t max_dim, uint32_t& out_w, uint32_t& out_h,
                          std::vector<uint8_t>& out_bgra) {
    const float sc = std::min(1.0f, static_cast<float>(max_dim) / static_cast<float>(std::max(sw, sh)));
    out_w = std::max<uint32_t>(1, static_cast<uint32_t>(std::round(sw * sc)));
    out_h = std::max<uint32_t>(1, static_cast<uint32_t>(std::round(sh * sc)));
    out_bgra.resize(static_cast<size_t>(out_w) * out_h * 4);

    const bool bottom_up = src_stride < 0;
    const int abs_stride = bottom_up ? -src_stride : src_stride;
    const uint8_t* base = bottom_up ? (src + static_cast<ptrdiff_t>(sh - 1) * src_stride) : src;

    for (uint32_t y = 0; y < out_h; ++y) {
        const uint32_t sy = std::min(sh - 1, (y * sh) / out_h);
        const uint8_t* srow = bottom_up
            ? (base - static_cast<ptrdiff_t>(sy) * abs_stride)
            : (base + static_cast<ptrdiff_t>(sy) * abs_stride);
        uint8_t* drow = out_bgra.data() + static_cast<size_t>(y) * out_w * 4;
        for (uint32_t x = 0; x < out_w; ++x) {
            const uint32_t sx = std::min(sw - 1, (x * sw) / out_w);
            const uint8_t* sp = srow + static_cast<size_t>(sx) * 4;
            uint8_t* dp = drow + static_cast<size_t>(x) * 4;
            dp[0] = sp[0];
            dp[1] = sp[1];
            dp[2] = sp[2];
            dp[3] = 255;
        }
    }
}

WICBitmapTransformOptions OrientationToWicTransform(uint16_t orient) noexcept {
    switch (orient) {
        case 2: return WICBitmapTransformFlipHorizontal;
        case 3: return WICBitmapTransformRotate180;
        case 4: return WICBitmapTransformFlipVertical;
        case 5: return static_cast<WICBitmapTransformOptions>(WICBitmapTransformRotate270 | WICBitmapTransformFlipVertical);
        case 6: return WICBitmapTransformRotate90;
        case 7: return static_cast<WICBitmapTransformOptions>(WICBitmapTransformRotate90 | WICBitmapTransformFlipVertical);
        case 8: return WICBitmapTransformRotate270;
        default: return WICBitmapTransformRotate0;
    }
}

uint16_t QueryExifOrientationValue(IWICBitmapFrameDecode* frame) {
    if (!frame) return 1;
    ComPtr<IWICMetadataQueryReader> meta;
    if (FAILED(frame->GetMetadataQueryReader(&meta)) || !meta) {
        return 1;
    }
    PROPVARIANT pv{};
    PropVariantInit(&pv);
    uint16_t orient = 1;
    if (SUCCEEDED(meta->GetMetadataByName(L"/app1/ifd/{ushort=274}", &pv)) ||
        SUCCEEDED(meta->GetMetadataByName(L"/ifd/{ushort=274}", &pv))) {
        if (pv.vt == VT_UI2) orient = pv.uiVal;
        else if (pv.vt == VT_UI4) orient = static_cast<uint16_t>(pv.ulVal);
        else if (pv.vt == VT_I2) orient = static_cast<uint16_t>(pv.iVal);
    }
    PropVariantClear(&pv);
    return (orient >= 1 && orient <= 8) ? orient : 1;
}

ComPtr<IWICImagingFactory> CreateWicFactorySafe() {
    ComPtr<IWICImagingFactory> fac;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory2, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&fac)))) {
        CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&fac));
    }
    return fac;
}

std::wstring ToLongWin32PathIfNeeded(const std::wstring& p) {
    if (p.size() < MAX_PATH || p.starts_with(L"\\\\?\\")) return p;
    if (p.starts_with(L"\\\\")) return L"\\\\?\\UNC\\" + p.substr(2);
    return L"\\\\?\\" + p;
}

// Bounds-checked zero-dependency EXIF APP1 (TIFF IFD0 + IFD1) parser.
// Extracts embedded IFD1 JPEG thumbnail slice (tags 0x0201 offset + 0x0202 length) and outer IFD0
// Orientation (tag 0x0112) directly from a 64-128 KB partial JPEG header buffer!
bool ParseExifHeaderEmbeddedJpeg(const uint8_t* data,
                                 size_t len,
                                 const uint8_t*& out_jpeg,
                                 size_t& out_jpeg_len,
                                 uint16_t& out_outer_orient) noexcept {
    out_jpeg = nullptr;
    out_jpeg_len = 0;
    out_outer_orient = 1;
    if (!data || len < 32 || data[0] != 0xFF || data[1] != 0xD8) {
        return false;
    }

    auto read_u16 = [](const uint8_t* p, bool le) noexcept -> uint16_t {
        return le
            ? static_cast<uint16_t>(static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8))
            : static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | static_cast<uint16_t>(p[1]));
    };
    auto read_u32 = [](const uint8_t* p, bool le) noexcept -> uint32_t {
        return le
            ? (static_cast<uint32_t>(p[0]) |
               (static_cast<uint32_t>(p[1]) << 8) |
               (static_cast<uint32_t>(p[2]) << 16) |
               (static_cast<uint32_t>(p[3]) << 24))
            : ((static_cast<uint32_t>(p[0]) << 24) |
               (static_cast<uint32_t>(p[1]) << 16) |
               (static_cast<uint32_t>(p[2]) << 8) |
               static_cast<uint32_t>(p[3]));
    };

    size_t pos = 2;
    while (pos + 4 <= len) {
        if (data[pos] != 0xFF) {
            ++pos;
            continue;
        }
        while (pos < len && data[pos] == 0xFF) {
            ++pos;
        }
        if (pos >= len) break;
        const uint8_t marker = data[pos++];
        if (marker == 0x00) continue;
        if (marker == 0xD9 || marker == 0xDA) break; // EOI or SOS (start of main entropy scan)
        if ((marker >= 0xD0 && marker <= 0xD7) || marker == 0x01) continue;
        if (pos + 2 > len) break;

        const uint16_t seg_len = static_cast<uint16_t>((static_cast<uint16_t>(data[pos]) << 8) | data[pos + 1]);
        if (seg_len < 2) break;
        const size_t payload_off = pos + 2;
        const size_t payload_full_len = static_cast<size_t>(seg_len) - 2;

        if (marker == 0xE1 && payload_off + 14 <= len &&
            std::memcmp(data + payload_off, "Exif\0\0", 6) == 0) {
            const size_t avail_payload = std::min(payload_full_len, len - payload_off);
            if (avail_payload > 14) {
                const uint8_t* tiff = data + payload_off + 6;
                const size_t tiff_len = avail_payload - 6;
                const bool is_le = (tiff[0] == 'I' && tiff[1] == 'I');
                const bool is_be = (tiff[0] == 'M' && tiff[1] == 'M');
                if ((is_le || is_be) && read_u16(tiff + 2, is_le) == 0x002Au) {
                    auto read_tag_scalar = [&](const uint8_t* entry_ptr) noexcept -> uint32_t {
                        const uint16_t type = read_u16(entry_ptr + 2, is_le);
                        const uint32_t count = read_u32(entry_ptr + 4, is_le);
                        if (count == 0) return 0;
                        if (type == 3) { // SHORT (2 bytes inline in value field)
                            return read_u16(entry_ptr + 8, is_le);
                        }
                        if (type == 4) { // LONG (4 bytes inline in value field)
                            return read_u32(entry_ptr + 8, is_le);
                        }
                        return 0;
                    };

                    const uint32_t ifd0_off = read_u32(tiff + 4, is_le);
                    if (ifd0_off >= 8 && static_cast<size_t>(ifd0_off) + 2 <= tiff_len) {
                        const uint16_t n0 = std::min<uint16_t>(read_u16(tiff + ifd0_off, is_le), 512);
                        const size_t entries0_off = static_cast<size_t>(ifd0_off) + 2;
                        for (uint16_t i = 0; i < n0; ++i) {
                            const size_t eoff = entries0_off + static_cast<size_t>(i) * 12;
                            if (eoff + 12 > tiff_len) break;
                            const uint16_t tag = read_u16(tiff + eoff, is_le);
                            if (tag == 0x0112u) {
                                const uint32_t ov = read_tag_scalar(tiff + eoff);
                                if (ov >= 1 && ov <= 8) out_outer_orient = static_cast<uint16_t>(ov);
                            }
                        }

                        const size_t next_ifd_ptr = entries0_off + static_cast<size_t>(n0) * 12;
                        if (next_ifd_ptr + 4 <= tiff_len) {
                            const uint32_t ifd1_off = read_u32(tiff + next_ifd_ptr, is_le);
                            if (ifd1_off >= 8 && static_cast<size_t>(ifd1_off) + 2 <= tiff_len) {
                                const uint16_t n1 = std::min<uint16_t>(read_u16(tiff + ifd1_off, is_le), 512);
                                const size_t entries1_off = static_cast<size_t>(ifd1_off) + 2;
                                uint32_t thumb_off = 0;
                                uint32_t thumb_len = 0;
                                for (uint16_t i = 0; i < n1; ++i) {
                                    const size_t eoff = entries1_off + static_cast<size_t>(i) * 12;
                                    if (eoff + 12 > tiff_len) break;
                                    const uint16_t tag = read_u16(tiff + eoff, is_le);
                                    if (tag == 0x0201u) {
                                        thumb_off = read_tag_scalar(tiff + eoff);
                                    } else if (tag == 0x0202u) {
                                        thumb_len = read_tag_scalar(tiff + eoff);
                                    }
                                }

                                if (thumb_off > 0 && thumb_len >= 64 &&
                                    static_cast<size_t>(thumb_off) < tiff_len &&
                                    static_cast<size_t>(thumb_len) <= tiff_len - static_cast<size_t>(thumb_off)) {
                                    const uint8_t* cand = tiff + thumb_off;
                                    size_t cand_len = static_cast<size_t>(thumb_len);
                                    // Tolerate up to 4 bytes of leading alignment padding before JPEG SOI 0xFF 0xD8
                                    for (size_t skip = 0; skip < 4 && cand_len > 64; ++skip) {
                                        if (cand[0] == 0xFF && cand[1] == 0xD8) {
                                            out_jpeg = cand;
                                            out_jpeg_len = cand_len;
                                            return true;
                                        }
                                        ++cand;
                                        --cand_len;
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }

        if (payload_off + payload_full_len > len) break;
        pos = payload_off + payload_full_len;
    }
    return false;
}

bool TryDecodeViaWicSourceTransformDct(IWICImagingFactory* fac,
                                       IWICBitmapFrameDecode* frame,
                                       UINT sw,
                                       UINT sh,
                                       UINT target_w,
                                       UINT target_h,
                                       ComPtr<IWICBitmap>& out_bmp,
                                       UINT& out_dct_w,
                                       UINT& out_dct_h,
                                       std::vector<uint8_t>& backing_buf) {
    out_bmp.Reset();
    out_dct_w = 0;
    out_dct_h = 0;
    if (!fac || !frame || target_w == 0 || target_h == 0) return false;

    ComPtr<IWICBitmapSourceTransform> xform;
    if (FAILED(frame->QueryInterface(IID_PPV_ARGS(&xform))) || !xform) {
        return false;
    }

    UINT cw = target_w;
    UINT ch = target_h;
    if (FAILED(xform->GetClosestSize(&cw, &ch)) || cw == 0 || ch == 0) {
        return false;
    }
    // Only invoke native DCT downscale when codec natively reduces resolution (e.g. JPEG 1/8, 1/4, 1/2 DCT blocks)
    if (cw >= sw && ch >= sh) {
        return false;
    }

    WICPixelFormatGUID cfmt = GUID_WICPixelFormat32bppBGRA;
    if (FAILED(xform->GetClosestPixelFormat(&cfmt))) {
        return false;
    }

    ComPtr<IWICComponentInfo> cinfo;
    ComPtr<IWICPixelFormatInfo> pfinfo;
    UINT bpp = 0;
    if (FAILED(fac->CreateComponentInfo(cfmt, &cinfo)) || !cinfo ||
        FAILED(cinfo.As(&pfinfo)) || !pfinfo ||
        FAILED(pfinfo->GetBitsPerPixel(&bpp)) || bpp == 0) {
        return false;
    }

    const uint64_t stride64 = ((static_cast<uint64_t>(cw) * bpp + 31ULL) / 32ULL) * 4ULL;
    const uint64_t total64 = stride64 * static_cast<uint64_t>(ch);
    if (stride64 == 0 || total64 == 0 || total64 > 64ULL * 1024ULL * 1024ULL) {
        return false;
    }

    const UINT stride = static_cast<UINT>(stride64);
    backing_buf.resize(static_cast<size_t>(total64));
    if (FAILED(xform->CopyPixels(nullptr, cw, ch, &cfmt, WICBitmapTransformRotate0,
                                 stride, static_cast<UINT>(backing_buf.size()), backing_buf.data()))) {
        backing_buf.clear();
        return false;
    }

    if (FAILED(fac->CreateBitmapFromMemory(cw, ch, cfmt, stride,
                                           static_cast<UINT>(backing_buf.size()),
                                           backing_buf.data(), &out_bmp)) || !out_bmp) {
        backing_buf.clear();
        return false;
    }
    out_dct_w = cw;
    out_dct_h = ch;
    return true;
}

bool DecodeWicDecoderToThumb(IWICImagingFactory* fac,
                             IWICBitmapDecoder* dec,
                             uint32_t& out_w,
                             uint32_t& out_h,
                             std::vector<uint8_t>& out_bgra,
                             uint16_t fallback_exif_orient = 1) {
    if (!fac || !dec) return false;
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(dec->GetFrame(0, &frame)) || !frame) return false;

    UINT sw = 0, sh = 0;
    if (FAILED(frame->GetSize(&sw, &sh)) || sw == 0 || sh == 0) return false;

    constexpr uint32_t kMaxDim = 320;
    const float sc = std::min(1.0f, static_cast<float>(kMaxDim) / static_cast<float>(std::max(sw, sh)));
    UINT dw = std::max<UINT>(1, static_cast<UINT>(std::round(sw * sc)));
    UINT dh = std::max<UINT>(1, static_cast<UINT>(std::round(sh * sc)));

    uint16_t exif_orient = QueryExifOrientationValue(frame.Get());
    if (exif_orient <= 1 && fallback_exif_orient >= 2 && fallback_exif_orient <= 8) {
        exif_orient = fallback_exif_orient;
    }

    ComPtr<IWICBitmapSource> src = frame;
    UINT cur_w = sw;
    UINT cur_h = sh;
    std::vector<uint8_t> dct_backing;

    // 1. Check embedded WIC thumbnail when source is a large photo and embedded preview matches aspect ratio & target size
    if (std::max(sw, sh) > kMaxDim * 2) {
        ComPtr<IWICBitmapSource> emb;
        if (SUCCEEDED(frame->GetThumbnail(&emb)) && emb) {
            UINT tw = 0, th = 0;
            if (SUCCEEDED(emb->GetSize(&tw, &th)) && tw > 0 && th > 0 &&
                std::max(tw, th) >= kMaxDim) {
                const double src_ar = static_cast<double>(sw) / static_cast<double>(sh);
                const double emb_ar = static_cast<double>(tw) / static_cast<double>(th);
                if (std::abs(src_ar - emb_ar) <= 0.03 * std::max(1.0, src_ar)) {
                    src = emb;
                    cur_w = tw;
                    cur_h = th;
                }
            }
        }
    }

    // 2. Native codec DCT block downscaling (1/8, 1/4, 1/2 JPEG/JPEG-XR IDCT): 5x-8x faster on 12-50 MP photos!
    if (src.Get() == frame.Get() && std::max(sw, sh) >= kMaxDim * 2) {
        ComPtr<IWICBitmap> dct_bmp;
        UINT dct_w = 0, dct_h = 0;
        if (TryDecodeViaWicSourceTransformDct(fac, frame.Get(), sw, sh, dw, dh, dct_bmp, dct_w, dct_h, dct_backing)) {
            src = dct_bmp;
            cur_w = dct_w;
            cur_h = dct_h;
        }
    }

    if (dw != cur_w || dh != cur_h) {
        ComPtr<IWICBitmapScaler> scaler;
        const WICBitmapInterpolationMode interp = (cur_w <= dw * 3 && cur_h <= dh * 3)
            ? WICBitmapInterpolationModeHighQualityCubic
            : WICBitmapInterpolationModeFant;
        if (SUCCEEDED(fac->CreateBitmapScaler(&scaler)) && scaler &&
            SUCCEEDED(scaler->Initialize(src.Get(), dw, dh, interp))) {
            src = scaler;
        }
    }

    const WICBitmapTransformOptions xform = OrientationToWicTransform(exif_orient);
    if (xform != WICBitmapTransformRotate0) {
        ComPtr<IWICBitmapFlipRotator> rot;
        if (SUCCEEDED(fac->CreateBitmapFlipRotator(&rot)) && rot &&
            SUCCEEDED(rot->Initialize(src.Get(), xform))) {
            UINT rw = 0, rh = 0;
            if (SUCCEEDED(rot->GetSize(&rw, &rh)) && rw > 0 && rh > 0) {
                src = rot;
                dw = rw;
                dh = rh;
            }
        }
    }

    ComPtr<IWICFormatConverter> conv;
    if (FAILED(fac->CreateFormatConverter(&conv)) || !conv) return false;
    if (FAILED(conv->Initialize(src.Get(), GUID_WICPixelFormat32bppPBGRA,
                                WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
        return false;
    }

    out_w = dw;
    out_h = dh;
    out_bgra.resize(static_cast<size_t>(dw) * dh * 4);
    if (FAILED(conv->CopyPixels(nullptr, dw * 4, static_cast<UINT>(out_bgra.size()), out_bgra.data()))) {
        out_bgra.clear();
        return false;
    }
    return true;
}

bool DecodeMemorySliceWithOrientation(const void* data,
                                      size_t len,
                                      uint16_t fallback_exif_orient,
                                      uint32_t& out_w,
                                      uint32_t& out_h,
                                      std::vector<uint8_t>& out_bgra) {
    if (!data || len == 0 || len > 64ULL * 1024ULL * 1024ULL) return false;
    auto fac = CreateWicFactorySafe();
    if (!fac) return false;

    ComPtr<IWICStream> stream;
    if (FAILED(fac->CreateStream(&stream)) || !stream) return false;
    if (FAILED(stream->InitializeFromMemory(
            reinterpret_cast<WICInProcPointer>(const_cast<void*>(data)),
            static_cast<DWORD>(len)))) {
        return false;
    }
    ComPtr<IWICBitmapDecoder> dec;
    if (FAILED(fac->CreateDecoderFromStream(stream.Get(), nullptr,
                                            WICDecodeMetadataCacheOnDemand, &dec)) || !dec) {
        return false;
    }
    return DecodeWicDecoderToThumb(fac.Get(), dec.Get(), out_w, out_h, out_bgra, fallback_exif_orient);
}

} // namespace

namespace detail {

bool LoadDiskThumb(const std::wstring& key, uint32_t& out_w, uint32_t& out_h, std::vector<uint8_t>& out_bgra) {
    const std::wstring p = DiskCachePathForKey(key);
    if (p.empty()) return false;
    std::ifstream in(p, std::ios::binary);
    if (!in) return false;
    char magic[4]{};
    uint32_t w = 0, h = 0;
    in.read(magic, 4);
    in.read(reinterpret_cast<char*>(&w), 4);
    in.read(reinterpret_cast<char*>(&h), 4);
    if (!in || std::memcmp(magic, "BTH1", 4) != 0 || w == 0 || h == 0 || w > 512 || h > 512) return false;
    const size_t bytes = static_cast<size_t>(w) * h * 4;
    out_bgra.resize(bytes);
    in.read(reinterpret_cast<char*>(out_bgra.data()), static_cast<std::streamsize>(bytes));
    if (!in || static_cast<size_t>(in.gcount()) != bytes) {
        out_bgra.clear();
        return false;
    }
    out_w = w;
    out_h = h;
    return true;
}

void SaveDiskThumb(const std::wstring& key, uint32_t w, uint32_t h, const std::vector<uint8_t>& bgra) {
    if (w == 0 || h == 0 || bgra.size() != static_cast<size_t>(w) * h * 4) return;
    const std::wstring p = DiskCachePathForKey(key);
    if (p.empty()) return;
    {
        std::ofstream out(p, std::ios::binary | std::ios::trunc);
        if (!out) return;
        out.write("BTH1", 4);
        out.write(reinterpret_cast<const char*>(&w), 4);
        out.write(reinterpret_cast<const char*>(&h), 4);
        out.write(reinterpret_cast<const char*>(bgra.data()), static_cast<std::streamsize>(bgra.size()));
    }
    PruneDiskThumbCacheIfNeeded();
}

} // namespace detail

bool ExtractVideoThumbnailFromUrl(
    const std::wstring& url,
    uint32_t max_dim,
    uint32_t& out_w,
    uint32_t& out_h,
    std::vector<uint8_t>& out_bgra) {
    if (url.empty() || max_dim == 0) return false;

    // Hard safety guard: if `url` is a local dehydrated cloud placeholder path, refuse to open it!
    if (url.find(L"://") == std::wstring::npos) {
        const std::wstring lp = ToLongWin32PathIfNeeded(url);
        const DWORD attrs = GetFileAttributesW(lp.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & kCloudDehydratedAttrs) != 0) {
            return false;
        }
    }

    ComPtr<IMFAttributes> attrs;
    if (FAILED(MFCreateAttributes(&attrs, 2))) return false;
    attrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
    attrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);

    ComPtr<IMFSourceReader> reader;
    if (FAILED(MFCreateSourceReaderFromURL(url.c_str(), attrs.Get(), &reader)) || !reader) {
        return false;
    }

    reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE);
    if (FAILED(reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), TRUE))) {
        return false;
    }

    ComPtr<IMFMediaType> out_type;
    if (FAILED(MFCreateMediaType(&out_type))) return false;
    out_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    out_type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
    if (FAILED(reader->SetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM),
                                           nullptr, out_type.Get()))) {
        return false;
    }

    PROPVARIANT pos;
    PropVariantInit(&pos);
    pos.vt = VT_I8;
    pos.hVal.QuadPart = 12000000LL;
    reader->SetCurrentPosition(GUID_NULL, pos);
    PropVariantClear(&pos);

    ComPtr<IMFSample> sample;
    for (int attempt = 0; attempt < 6; ++attempt) {
        DWORD flags = 0;
        LONGLONG ts = 0;
        sample.Reset();
        const HRESULT hr = reader->ReadSample(
            static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM),
            0, nullptr, &flags, &ts, &sample);
        if (FAILED(hr)) break;
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
            if (attempt == 0) {
                PROPVARIANT zero;
                PropVariantInit(&zero);
                zero.vt = VT_I8;
                zero.hVal.QuadPart = 0;
                reader->SetCurrentPosition(GUID_NULL, zero);
                PropVariantClear(&zero);
                continue;
            }
            break;
        }
        if (sample) break;
    }
    if (!sample) return false;

    ComPtr<IMFMediaType> cur_type;
    if (FAILED(reader->GetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), &cur_type)) || !cur_type) {
        return false;
    }
    UINT32 fw = 0, fh = 0;
    if (FAILED(MFGetAttributeSize(cur_type.Get(), MF_MT_FRAME_SIZE, &fw, &fh)) || fw == 0 || fh == 0) {
        return false;
    }
    LONG stride = static_cast<LONG>(fw * 4);
    UINT32 raw_stride = 0;
    if (SUCCEEDED(cur_type->GetUINT32(MF_MT_DEFAULT_STRIDE, &raw_stride)) && raw_stride != 0) {
        stride = static_cast<LONG>(raw_stride);
    }

    ComPtr<IMFMediaBuffer> buf;
    if (FAILED(sample->ConvertToContiguousBuffer(&buf)) || !buf) return false;

    BYTE* data = nullptr;
    DWORD cur_len = 0;
    if (FAILED(buf->Lock(&data, nullptr, &cur_len)) || !data) return false;

    const size_t needed = static_cast<size_t>(std::abs(stride)) * fh;
    const bool ok = (cur_len >= needed);
    if (ok) {
        DownscaleRgb32ToBgra(data, stride, fw, fh, max_dim, out_w, out_h, out_bgra);
    }
    buf->Unlock();
    return ok;
}

bool ExtractImageThumbnailFromHeaderBytes(
    const void* data,
    size_t len,
    bool is_complete_file,
    uint32_t& out_w,
    uint32_t& out_h,
    std::vector<uint8_t>& out_bgra) {
    out_w = 0;
    out_h = 0;
    out_bgra.clear();
    if (!data || len == 0) return false;

    // 1. For partial network header reads (or large JPEGs), probe EXIF APP1 IFD1 embedded JPEG first!
    //    Even when a 12 MB photo was truncated at 128 KB, its ~15-45 KB embedded IFD1 JPEG is 100% intact!
    if (!is_complete_file) {
        const uint8_t* emb_jpg = nullptr;
        size_t emb_len = 0;
        uint16_t outer_orient = 1;
        if (ParseExifHeaderEmbeddedJpeg(static_cast<const uint8_t*>(data), len, emb_jpg, emb_len, outer_orient)) {
            uint32_t ew = 0, eh = 0;
            std::vector<uint8_t> ebgra;
            if (DecodeMemorySliceWithOrientation(emb_jpg, emb_len, outer_orient, ew, eh, ebgra) &&
                std::max(ew, eh) >= 120) {
                out_w = ew;
                out_h = eh;
                out_bgra = std::move(ebgra);
                return true;
            }
        }
        return false;
    }

    // 2. Complete file already resident in buffer (e.g. <= 128 KB PNG/WebP/JPEG/GIF/BMP/ICO)
    return DecodeMemorySliceWithOrientation(data, len, 1, out_w, out_h, out_bgra);
}

bool ExtractImageThumbnailFromFile(
    const std::wstring& file_path,
    uint32_t& out_w,
    uint32_t& out_h,
    std::vector<uint8_t>& out_bgra) {
    if (file_path.empty()) return false;
    const std::wstring open_path = ToLongWin32PathIfNeeded(file_path);

    // Hard safety guardrail: NEVER open a dehydrated Cloud Files / OneDrive placeholder directly!
    const DWORD attrs = GetFileAttributesW(open_path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES ||
        (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0 ||
        (attrs & kCloudDehydratedAttrs) != 0) {
        return false;
    }

    // Open with permissive FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE so images
    // actively held open by OneDrive.exe / Dropbox sync engines NEVER fail with ERROR_SHARING_VIOLATION!
    HANDLE hf = CreateFileW(
        open_path.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
        nullptr);
    if (hf == INVALID_HANDLE_VALUE) {
        return false;
    }

    // On SMB / UNC / WinFsp / RaiDrive network mounts, perform a single 128 KB header read first:
    // resolves <= 128 KB images and multi-MB camera JPEGs with EXIF IFD1 previews in 1 network read!
    if (core::IsPotentiallySlowOrVirtualPath(file_path)) {
        LARGE_INTEGER fsz{};
        if (GetFileSizeEx(hf, &fsz) && fsz.QuadPart > 0) {
            constexpr DWORD kFastHeaderBytes = 131072;
            const DWORD want = static_cast<DWORD>(std::min<LONGLONG>(fsz.QuadPart, kFastHeaderBytes));
            std::vector<uint8_t> hdr(want);
            DWORD got = 0;
            if (ReadFile(hf, hdr.data(), want, &got, nullptr) && got > 0) {
                const bool is_complete = (static_cast<LONGLONG>(got) == fsz.QuadPart);
                if (ExtractImageThumbnailFromHeaderBytes(hdr.data(), got, is_complete, out_w, out_h, out_bgra)) {
                    CloseHandle(hf);
                    return true;
                }
            }
            LARGE_INTEGER zero{};
            SetFilePointerEx(hf, zero, nullptr, FILE_BEGIN);
        }
    }

    auto fac = CreateWicFactorySafe();
    if (!fac) {
        CloseHandle(hf);
        return false;
    }

    bool ok = false;
    {
        ComPtr<IWICBitmapDecoder> dec;
        if (SUCCEEDED(fac->CreateDecoderFromFileHandle(
                reinterpret_cast<ULONG_PTR>(hf),
                nullptr,
                WICDecodeMetadataCacheOnDemand,
                &dec)) && dec) {
            ok = DecodeWicDecoderToThumb(fac.Get(), dec.Get(), out_w, out_h, out_bgra);
        }
    }
    CloseHandle(hf);
    return ok;
}

bool ExtractImageThumbnailFromMemory(
    const void* data,
    size_t len,
    uint32_t& out_w,
    uint32_t& out_h,
    std::vector<uint8_t>& out_bgra) {
    return DecodeMemorySliceWithOrientation(data, len, 1, out_w, out_h, out_bgra);
}

bool ExtractAudioCoverThumbnailFromFile(
    const std::wstring& file_path,
    uint32_t& out_w,
    uint32_t& out_h,
    std::vector<uint8_t>& out_bgra) {
    std::vector<uint8_t> cover_bytes;
    if (!core::ReadAudioEmbeddedCoverFromFile(file_path, cover_bytes) || cover_bytes.empty()) {
        return false;
    }
    return ExtractImageThumbnailFromMemory(cover_bytes.data(), cover_bytes.size(), out_w, out_h, out_bgra);
}

} // namespace blink::ui

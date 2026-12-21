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

    constexpr uint64_t kMaxThumbDiskBytes = 128ULL * 1024ULL * 1024ULL; // 128 MB cap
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

WICBitmapTransformOptions QueryExifTransformOptions(IWICBitmapFrameDecode* frame) {
    if (!frame) return WICBitmapTransformRotate0;
    ComPtr<IWICMetadataQueryReader> meta;
    if (FAILED(frame->GetMetadataQueryReader(&meta)) || !meta) {
        return WICBitmapTransformRotate0;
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

bool DecodeWicDecoderToThumb(IWICImagingFactory* fac,
                             IWICBitmapDecoder* dec,
                             uint32_t& out_w,
                             uint32_t& out_h,
                             std::vector<uint8_t>& out_bgra) {
    if (!fac || !dec) return false;
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(dec->GetFrame(0, &frame)) || !frame) return false;

    UINT sw = 0, sh = 0;
    if (FAILED(frame->GetSize(&sw, &sh)) || sw == 0 || sh == 0) return false;

    constexpr uint32_t kMaxDim = 320;
    const float sc = std::min(1.0f, static_cast<float>(kMaxDim) / static_cast<float>(std::max(sw, sh)));
    UINT dw = std::max<UINT>(1, static_cast<UINT>(std::round(sw * sc)));
    UINT dh = std::max<UINT>(1, static_cast<UINT>(std::round(sh * sc)));

    ComPtr<IWICBitmapSource> src = frame;
    if (dw != sw || dh != sh) {
        ComPtr<IWICBitmapScaler> scaler;
        if (SUCCEEDED(fac->CreateBitmapScaler(&scaler)) && scaler &&
            SUCCEEDED(scaler->Initialize(frame.Get(), dw, dh, WICBitmapInterpolationModeFant))) {
            src = scaler;
        }
    }

    const WICBitmapTransformOptions xform = QueryExifTransformOptions(frame.Get());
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

    auto fac = CreateWicFactorySafe();
    if (!fac) return false;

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
    return DecodeWicDecoderToThumb(fac.Get(), dec.Get(), out_w, out_h, out_bgra);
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

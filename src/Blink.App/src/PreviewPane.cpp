#include "PreviewPane.h"

#include "Blink/FileOps/FileOps.h"
#include "Blink/UI/IconPainter.h"

#include <algorithm>
#include <fstream>
#include <windows.h>

namespace blink::app {

namespace {

bool IsLikelyTextFile(const core::FileEntry& e) {
    if (e.category == core::FileCategory::TextCode) return true;
    const auto& n = e.name_lower;
    if (n == L"makefile" || n == L"dockerfile" || n == L"readme" || n == L"license" ||
        n == L".gitignore" || n == L".env" || n == L".editorconfig" || n == L"cmakelists.txt") {
        return true;
    }
    return false;
}

std::wstring ReadTextSnippet(const std::wstring& path, size_t max_bytes = 16384) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return {};

    std::string raw(max_bytes, '\0');
    DWORD got = 0;
    const BOOL ok = ReadFile(h, raw.data(), static_cast<DWORD>(max_bytes), &got, nullptr);
    CloseHandle(h);
    if (!ok || got == 0) return {};
    raw.resize(got);

    // Reject obvious binary files (NUL bytes outside UTF-16 BOM)
    if (raw.size() >= 2 && static_cast<uint8_t>(raw[0]) == 0xFF && static_cast<uint8_t>(raw[1]) == 0xFE) {
        const size_t wlen = (raw.size() - 2) / 2;
        return std::wstring(reinterpret_cast<const wchar_t*>(raw.data() + 2), wlen);
    }

    size_t nul_count = 0;
    for (char c : raw) {
        if (c == '\0') ++nul_count;
    }
    if (nul_count > 2) return L"[二进制文件，不支持文本预览]";

    size_t start = 0;
    if (raw.size() >= 3 &&
        static_cast<uint8_t>(raw[0]) == 0xEF &&
        static_cast<uint8_t>(raw[1]) == 0xBB &&
        static_cast<uint8_t>(raw[2]) == 0xBF) {
        start = 3;
    }

    const int n = MultiByteToWideChar(CP_UTF8, 0, raw.data() + start,
                                      static_cast<int>(raw.size() - start), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, raw.data() + start,
                        static_cast<int>(raw.size() - start), out.data(), n);
    return out;
}

} // namespace

PreviewData BuildPreviewData(ID2D1DeviceContext* dc, const std::wstring& full_path,
                             const core::FileEntry& entry) {
    PreviewData data;
    data.full_path = full_path;
    data.name = entry.name;
    data.extension = entry.extension;
    data.category = entry.category;
    data.is_directory = entry.is_directory;
    data.is_reparse = entry.is_reparse;
    data.is_cloud_offline = entry.is_cloud_offline;
    data.size_bytes = entry.size_bytes;
    data.modified_ft = entry.modified_ft;
    data.type_label = entry.is_directory
        ? (entry.is_reparse ? L"文件夹链接" : L"文件夹")
        : (entry.extension.empty() ? L"无后缀文件" : (entry.extension + L" 文件"));

    if (entry.is_directory) {
        data.kind = PreviewKind::Folder;
        return data;
    }

    // Safety guardrail: NEVER trigger OneDrive / cloud hydration during preview!
    if (entry.is_cloud_offline) {
        data.kind = PreviewKind::CloudOffline;
        data.text_snippet = L"☁ 此文件仅保存在云端（OneDrive 占位符）。\n已跳过内容读取，避免触发自动下载。\n双击可直接打开并由系统按需拉取。";
        return data;
    }

    if (entry.category == core::FileCategory::Image && dc) {
        auto bmp = ui::LoadBitmapFromFile(dc, full_path);
        if (bmp) {
            const auto sz = bmp->GetPixelSize();
            data.kind = PreviewKind::Image;
            data.image_w = sz.width;
            data.image_h = sz.height;
            data.image_bmp = std::move(bmp);
            return data;
        }
    }

    if (ops::IsSupportedArchiveExt(entry.extension)) {
        data.kind = PreviewKind::Archive;
        const auto items = ops::ListArchiveEntries(full_path);
        data.archive_items.reserve(std::min<size_t>(items.size(), 40));
        for (size_t i = 0; i < items.size() && i < 40; ++i) {
            data.archive_items.push_back((items[i].is_dir ? L"📁 " : L"📄 ") + items[i].name);
        }
        return data;
    }

    if (IsLikelyTextFile(entry)) {
        data.kind = PreviewKind::Text;
        data.text_snippet = ReadTextSnippet(full_path);
        return data;
    }

    data.kind = PreviewKind::Generic;
    return data;
}

} // namespace blink::app

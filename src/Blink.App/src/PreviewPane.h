#pragma once

#include "Blink/Core/FileBrowser.h"
#include "Blink/Core/Theme.h"
#include "Blink/UI/Animation.h"
#include "Blink/UI/DCompHost.h"

#include <d2d1_1.h>
#include <string>
#include <vector>
#include <wrl/client.h>

namespace blink::app {

enum class PreviewKind : uint8_t {
    Empty = 0,
    Folder,
    Image,
    Text,
    Archive,
    CloudOffline,
    Generic
};

struct PreviewData {
    PreviewKind kind = PreviewKind::Empty;
    std::wstring full_path;
    std::wstring name;
    std::wstring extension;
    std::wstring type_label;
    core::FileCategory category = core::FileCategory::Generic;
    bool is_directory = false;
    bool is_reparse = false;
    bool is_cloud_offline = false;
    uint64_t size_bytes = 0;
    uint64_t modified_ft = 0;
    uint32_t image_w = 0;
    uint32_t image_h = 0;
    std::wstring text_snippet;
    std::vector<std::wstring> archive_items;
    ui::ComPtr<ID2D1Bitmap1> image_bmp;
};

// Loads text/archive/metadata preview safely without hydrating offline OneDrive cloud files.
PreviewData BuildPreviewData(ID2D1DeviceContext* dc, const std::wstring& full_path,
                             const core::FileEntry& entry);

} // namespace blink::app

#pragma once

#include "Blink/FileOps/FileOps.h"

#include <cstdint>
#include <string>
#include <vector>

namespace blink::ops {

enum class ShellNewKind : uint8_t {
    NullFile = 0,
    DataBytes = 1,
    TemplateFile = 2
};

struct ShellNewTemplate {
    std::wstring ext;                // Leading dot lowercase, e.g. L".docx"
    std::wstring label;              // Display label, e.g. L"Microsoft Word 文档 (.docx)"
    std::wstring default_stem;       // e.g. L"新建 Microsoft Word 文档"
    ShellNewKind kind = ShellNewKind::NullFile;
    std::vector<uint8_t> data_bytes; // Populated when kind == DataBytes
    std::wstring template_path;      // Resolved existing file path when kind == TemplateFile
    int icon_w = 0;
    int icon_h = 0;
    std::vector<uint8_t> icon_bgra;  // Premultiplied 32-bit BGRA 16x16 system icon
};

// Enumerates built-in (.txt, .md, .zip) and system registry HKCR\.<ext>\ShellNew file creation templates.
// Results are cached in-process after first scan for 0ms context menu opening.
const std::vector<ShellNewTemplate>& GetCachedShellNewTemplates(bool force_refresh = false);

// Creates a new file in parent_dir from the specified ShellNewTemplate, auto-disambiguating duplicate names.
OpResult CreateFileFromShellNew(const std::wstring& parent_dir, const ShellNewTemplate& tpl);

} // namespace blink::ops

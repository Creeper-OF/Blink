#pragma once

#include "Blink/Core/FileBrowser.h"
#include "Blink/Core/Settings.h"

#include <cstdint>
#include <string>

namespace blink::core {

struct EntryGroupBucket {
    std::wstring key;
    std::wstring label;
    int order = 0;
};

const wchar_t* GroupByModeLabel(GroupByMode mode) noexcept;

// Computes deterministic Explorer-style group bucket for a FileEntry:
// - ModifiedDate: 今天 / 昨天 / 本周早些时候 / 上周 / 本月早些时候 / 今年早些时候 / 更早 (local calendar midnight)
// - FileType:     文件夹 / 文档 / 图片 / 视频 / 音频 / 代码与文本 / 压缩包 / 程序与应用 / 其他文件
// - FileSize:     巨大 (> 1 GB) / 大 (128 MB – 1 GB) / 中等 (1 MB – 128 MB) / 小 (16 KB – 1 MB) / 微小 (< 16 KB) / 空 (0 B) / 文件夹
// - NameInitial:  # / 0 – 9 / A – Z (automatically classifies Chinese CJK names by Pinyin initial!)
EntryGroupBucket ComputeEntryGroupBucket(const FileEntry& entry,
                                         GroupByMode mode,
                                         uint64_t ref_now_utc_ft = 0,
                                         bool folder_size_known = false);

} // namespace blink::core

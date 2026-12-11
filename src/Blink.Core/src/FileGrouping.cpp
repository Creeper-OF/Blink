#include "Blink/Core/FileGrouping.h"
#include "Blink/Core/BlkIndex.h"

#include <cwctype>
#include <windows.h>

namespace blink::core {

namespace {

constexpr uint64_t kFtTicksPerDay = 864000000000ULL; // 24 * 3600 * 10^7 (100-ns intervals)

bool UtcFtToLocalDayAndSysTime(uint64_t utc_ft, uint64_t& out_local_day, SYSTEMTIME& out_st) noexcept {
    if (utc_ft == 0) return false;
    FILETIME ft{static_cast<DWORD>(utc_ft & 0xFFFFFFFFULL), static_cast<DWORD>(utc_ft >> 32)};
    FILETIME lft{};
    if (!FileTimeToLocalFileTime(&ft, &lft)) return false;
    if (!FileTimeToSystemTime(&lft, &out_st)) return false;
    const uint64_t local64 = (static_cast<uint64_t>(lft.dwHighDateTime) << 32) | lft.dwLowDateTime;
    out_local_day = local64 / kFtTicksPerDay;
    return true;
}

} // namespace

const wchar_t* GroupByModeLabel(GroupByMode mode) noexcept {
    switch (mode) {
        case GroupByMode::None:         return L"不分组";
        case GroupByMode::ModifiedDate: return L"修改日期";
        case GroupByMode::FileType:     return L"文件类型";
        case GroupByMode::FileSize:     return L"文件大小";
        case GroupByMode::NameInitial:  return L"名称首字母";
    }
    return L"不分组";
}

EntryGroupBucket ComputeEntryGroupBucket(const FileEntry& entry,
                                         GroupByMode mode,
                                         uint64_t ref_now_utc_ft,
                                         bool folder_size_known) {
    switch (mode) {
        case GroupByMode::None:
            return {L"", L"", 0};

        case GroupByMode::ModifiedDate: {
            if (ref_now_utc_ft == 0) {
                FILETIME nft{};
                GetSystemTimeAsFileTime(&nft);
                ref_now_utc_ft = (static_cast<uint64_t>(nft.dwHighDateTime) << 32) | nft.dwLowDateTime;
            }
            uint64_t now_day = 0, item_day = 0;
            SYSTEMTIME now_st{}, item_st{};
            if (!UtcFtToLocalDayAndSysTime(ref_now_utc_ft, now_day, now_st) ||
                !UtcFtToLocalDayAndSysTime(entry.modified_ft, item_day, item_st)) {
                return {L"date_unknown", L"未知时间", 90};
            }
            if (item_day >= now_day) {
                return {L"date_today", L"今天", 10};
            }
            if (item_day + 1 == now_day) {
                return {L"date_yesterday", L"昨天", 20};
            }
            // SYSTEMTIME::wDayOfWeek: 0=Sun, 1=Mon, ..., 6=Sat -> ISO Monday offset 0..6
            const uint64_t iso_dow = (now_st.wDayOfWeek == 0) ? 6ULL : static_cast<uint64_t>(now_st.wDayOfWeek - 1);
            const uint64_t week_monday = (now_day >= iso_dow) ? (now_day - iso_dow) : 0ULL;
            if (item_day >= week_monday) {
                return {L"date_this_week", L"本周早些时候", 30};
            }
            const uint64_t last_week_monday = (week_monday >= 7ULL) ? (week_monday - 7ULL) : 0ULL;
            if (item_day >= last_week_monday) {
                return {L"date_last_week", L"上周", 40};
            }
            if (item_st.wYear == now_st.wYear && item_st.wMonth == now_st.wMonth) {
                return {L"date_this_month", L"本月早些时候", 50};
            }
            if (item_st.wYear == now_st.wYear) {
                return {L"date_this_year", L"今年早些时候", 60};
            }
            return {L"date_older", L"更早", 70};
        }

        case GroupByMode::FileType: {
            if (entry.is_directory) {
                return {L"type_folder", L"文件夹", 10};
            }
            switch (entry.category) {
                case FileCategory::Folder:     return {L"type_folder", L"文件夹", 10};
                case FileCategory::Document:   return {L"type_doc",    L"文档", 20};
                case FileCategory::Image:      return {L"type_img",    L"图片", 30};
                case FileCategory::Video:      return {L"type_vid",    L"视频", 40};
                case FileCategory::Audio:      return {L"type_aud",    L"音频", 50};
                case FileCategory::TextCode:   return {L"type_code",   L"代码与文本", 60};
                case FileCategory::Archive:    return {L"type_arch",   L"压缩包", 70};
                case FileCategory::Executable: return {L"type_exe",    L"程序与应用", 80};
                case FileCategory::Generic:    return {L"type_other",  L"其他文件", 90};
            }
            return {L"type_other", L"其他文件", 90};
        }

        case GroupByMode::FileSize: {
            if (entry.is_directory && !folder_size_known && entry.size_bytes == 0) {
                return {L"size_dir_uncalc", L"文件夹", 80};
            }
            constexpr uint64_t k16KB  = 16ULL * 1024ULL;
            constexpr uint64_t k1MB   = 1024ULL * 1024ULL;
            constexpr uint64_t k128MB = 128ULL * 1024ULL * 1024ULL;
            constexpr uint64_t k1GB   = 1024ULL * 1024ULL * 1024ULL;

            const uint64_t sz = entry.size_bytes;
            if (sz >= k1GB)   return {L"size_huge",   L"巨大 (> 1 GB)",       10};
            if (sz >= k128MB) return {L"size_large",  L"大 (128 MB – 1 GB)",  20};
            if (sz >= k1MB)   return {L"size_medium", L"中等 (1 – 128 MB)",   30};
            if (sz >= k16KB)  return {L"size_small",  L"小 (16 KB – 1 MB)",   40};
            if (sz > 0)       return {L"size_tiny",   L"微小 (< 16 KB)",      50};
            return {L"size_zero", L"空 (0 B)", 60};
        }

        case GroupByMode::NameInitial: {
            wchar_t first = L'\0';
            for (wchar_t ch : entry.name) {
                if (ch != L' ' && ch != L'\t') {
                    first = ch;
                    break;
                }
            }
            if (first == L'\0') {
                return {L"init_sym", L"#", 10};
            }
            // Full-width digits ０..９ or ASCII 0..9
            if ((first >= L'0' && first <= L'9') || (first >= 0xFF10 && first <= 0xFF19)) {
                return {L"init_0_9", L"0 – 9", 15};
            }
            // Full-width Latin Ａ..Ｚ / ａ..ｚ
            if (first >= 0xFF21 && first <= 0xFF3A) {
                first = static_cast<wchar_t>(L'A' + (first - 0xFF21));
            } else if (first >= 0xFF41 && first <= 0xFF5A) {
                first = static_cast<wchar_t>(L'A' + (first - 0xFF41));
            }
            if ((first >= L'A' && first <= L'Z') || (first >= L'a' && first <= L'z')) {
                const wchar_t up = static_cast<wchar_t>(towupper(first));
                const std::wstring lbl(1, up);
                return {L"init_" + lbl, lbl, 20 + static_cast<int>(up - L'A')};
            }
            // Chinese CJK character -> resolve GBK Pinyin initial ('a'..'z' -> 'A'..'Z')
            if (first >= 0x4E00 && first <= 0x9FFF) {
                const std::string py = ExtractPinyinInitialsUtf8(std::wstring(1, first));
                if (!py.empty() && py[0] >= 'a' && py[0] <= 'z') {
                    const wchar_t up = static_cast<wchar_t>(L'A' + (py[0] - 'a'));
                    const std::wstring lbl(1, up);
                    return {L"init_" + lbl, lbl, 20 + static_cast<int>(up - L'A')};
                }
            }
            return {L"init_sym", L"#", 10};
        }
    }
    return {L"", L"", 0};
}

} // namespace blink::core

#include "ContextMenu.h"
#include "Blink/Core/FileBrowser.h"
#include "Blink/FileOps/ShellNewTemplates.h"

#include <algorithm>
#include <cmath>

namespace blink::app {

namespace {

D2D1_RECT_F ToD2D(const ui::RectF& r) {
    return D2D1::RectF(r.left, r.top, r.right, r.bottom);
}

D2D1_ROUNDED_RECT ToRounded(const ui::RectF& r, float radius) {
    return D2D1::RoundedRect(ToD2D(r), radius, radius);
}

std::wstring BuildSortRootLabel(int sort_field, bool sort_asc, bool is_recycle_bin) {
    const auto sf = static_cast<core::SortField>(std::clamp(sort_field, 0, 3));
    return std::wstring(L"排序方式（") + core::SortFieldLabel(sf, is_recycle_bin) +
           (sort_asc ? L" ▲）" : L" ▼）");
}

CtxMenuItem MakeSortByRootItem(int sort_field, bool sort_asc, bool is_recycle_bin) {
    CtxMenuItem srt;
    srt.icon = L"⇅";
    srt.label = BuildSortRootLabel(sort_field, sort_asc, is_recycle_bin);
    srt.action = CtxAction::None;
    srt.has_submenu = true;
    srt.is_sort_by_root = true;
    return srt;
}

void AppendSortAndScopeOptions(std::vector<CtxMenuItem>& dst,
                               int current_sort_field,
                               bool current_sort_asc,
                               bool is_recycle_bin,
                               bool has_view_override) {
    auto add_field = [&](int sf_val, const wchar_t* lbl, CtxAction act) {
        const bool sel = (current_sort_field == sf_val);
        CtxMenuItem mi;
        mi.icon = sel ? L"✓" : L" ";
        mi.label = lbl;
        mi.shortcut = sel ? (current_sort_asc ? L"▲" : L"▼") : L"";
        mi.action = act;
        mi.highlighted = sel;
        dst.push_back(std::move(mi));
    };
    add_field(static_cast<int>(core::SortField::Name),     L"按名称（自然版本号/拼音）", CtxAction::SortByName);
    add_field(static_cast<int>(core::SortField::Modified), is_recycle_bin ? L"按删除时间" : L"按修改时间", CtxAction::SortByModified);
    add_field(static_cast<int>(core::SortField::Size),     L"按文件大小", CtxAction::SortBySize);
    add_field(static_cast<int>(core::SortField::Type),     is_recycle_bin ? L"按原所在位置" : L"按文件类型", CtxAction::SortByType);

    dst.push_back({L"", L"", L"", CtxAction::None, true});
    {
        CtxMenuItem asc_it;
        asc_it.icon = current_sort_asc ? L"✓" : L" ";
        asc_it.label = L"递增（升序 ▲）";
        asc_it.action = CtxAction::SortAscending;
        asc_it.highlighted = current_sort_asc;
        dst.push_back(std::move(asc_it));

        CtxMenuItem desc_it;
        desc_it.icon = !current_sort_asc ? L"✓" : L" ";
        desc_it.label = L"递减（降序 ▼）";
        desc_it.action = CtxAction::SortDescending;
        desc_it.highlighted = !current_sort_asc;
        dst.push_back(std::move(desc_it));
    }

    if (!is_recycle_bin) {
        dst.push_back({L"", L"", L"", CtxAction::None, true});
        dst.push_back({L"↳", L"套用到当前及子文件夹", L"", CtxAction::ViewScopeSubtree});
        dst.push_back({L"★", L"设为全局默认视图与排序", L"", CtxAction::ViewScopeGlobal});
        if (has_view_override) {
            dst.push_back({L"↺", L"恢复当前目录默认设置", L"", CtxAction::ViewScopeResetCurrent});
        }
    }
}

bool DrawExtIconBitmap(ID2D1DeviceContext* dc, const ShellExtIcon& icon, float left, float top, float bottom) {
    if (icon.empty()) return false;
    ui::ComPtr<ID2D1Bitmap> bmp;
    const D2D1_BITMAP_PROPERTIES bp = D2D1::BitmapProperties(
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    if (SUCCEEDED(dc->CreateBitmap(D2D1::SizeU(icon.width, icon.height),
                                   icon.bgra.data(),
                                   static_cast<UINT32>(icon.width) * 4u,
                                   &bp, &bmp)) && bmp) {
        const float cy = (top + bottom) * 0.5f;
        const D2D1_RECT_F ir{left, cy - 8.0f, left + 16.0f, cy + 8.0f};
        dc->DrawBitmap(bmp.Get(), ir, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        return true;
    }
    return false;
}

constexpr float kAimProgressEpsDip = 0.15f;
constexpr float kAimRetreatLimitDip = 10.0f;

// Full-card-width, gapless vertical row hit-test: visual highlight pills remain inset by 6 DIPs
// in item_rects/sub_item_rects/sub2_item_rects, while mouse hover and clicks span the entire
// card width [card_rect.left, card_rect.right] with zero horizontal or inter-row dead zones.
int FindMenuRowAtPoint(const ui::RectF& card_rect,
                       const std::vector<CtxMenuItem>& list,
                       const std::vector<ui::RectF>& rects,
                       float x, float y) noexcept {
    if (x < card_rect.left || x > card_rect.right ||
        y < card_rect.top || y > card_rect.bottom) {
        return -1;
    }
    const size_t n = std::min(list.size(), rects.size());
    for (size_t i = 0; i < n; ++i) {
        if (list[i].separator) continue;
        const auto& r = rects[i];
        if (y >= r.top - 0.6f && y <= r.bottom + 0.6f) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

// Position-based geometric aiming cone from the last cursor anchor on the parent row to the
// near vertical edge of the open cascading submenu (works symmetrically for right & left-flipped
// submenus, independent of per-tick mouse polling rate or DPI step size).
bool IsPointInSubmenuAimCone(const ui::RectF& parent_card,
                             const ui::RectF& child_card,
                             const SubmenuAimTracker& tracker,
                             float x, float y) noexcept {
    if (!tracker.anchor_valid) return false;
    const bool child_on_right =
        ((child_card.left + child_card.right) >= (parent_card.left + parent_card.right));
    const float near_x = child_on_right ? child_card.left : child_card.right;
    const float ax = child_on_right ? std::min(tracker.anchor_x, near_x - 36.0f)
                                    : std::max(tracker.anchor_x, near_x + 36.0f);
    const float ay = tracker.anchor_y;
    const float fwd = child_on_right ? (x - ax) : (ax - x);
    if (fwd < -8.0f) return false;

    const float span = std::max(16.0f, child_on_right ? (near_x - ax) : (ax - near_x));
    const float t = std::clamp(std::max(0.0f, fwd) / span, 0.0f, 1.0f);
    const float min_diag_spread = span * 0.85f;
    const float target_top = std::min(child_card.top - 16.0f, ay - min_diag_spread);
    const float target_bot = std::max(child_card.bottom + 16.0f, ay + min_diag_spread);
    const float cone_top = std::min(ay, ay + t * (target_top - ay)) - 12.0f;
    const float cone_bot = std::max(ay, ay + t * (target_bot - ay)) + 12.0f;
    return (y >= cone_top && y <= cone_bot);
}

bool EvaluateSubmenuAimHold(const ui::RectF& parent_card,
                            const ui::RectF& child_card,
                            SubmenuAimTracker& tracker,
                            float x, float y, uint64_t now_ms) noexcept {
    if (!tracker.anchor_valid) return false;
    if (!IsPointInSubmenuAimCone(parent_card, child_card, tracker, x, y)) {
        tracker.ClearHold();
        return false;
    }
    const bool child_on_right =
        ((child_card.left + child_card.right) >= (parent_card.left + parent_card.right));
    const float near_x = child_on_right ? child_card.left : child_card.right;
    const float dist = child_on_right ? std::max(0.0f, near_x - x)
                                      : std::max(0.0f, x - near_x);
    if (!tracker.holding) {
        tracker.holding = true;
        tracker.best_dist = dist;
        tracker.last_progress_ms = now_ms;
        return true;
    }
    if (dist > tracker.best_dist + kAimRetreatLimitDip) {
        tracker.ClearHold();
        return false;
    }
    if (dist + kAimProgressEpsDip < tracker.best_dist) {
        tracker.best_dist = dist;
        tracker.last_progress_ms = now_ms;
        return true;
    }
    if (now_ms >= tracker.last_progress_ms &&
        (now_ms - tracker.last_progress_ms) >= CtxMenuState::kSubmenuAimHoldMs) {
        tracker.ClearHold();
        return false;
    }
    return true;
}

} // namespace

void CtxMenuState::OpenForItem(int pane_idx, float x, float y, float win_w, float win_h,
                               bool is_dir, bool is_archive,
                               std::vector<StaticShellVerb> static_ext,
                               bool include_dynamic_ext_entry,
                               bool is_search_view,
                               bool can_paste_image,
                               bool can_paste_text,
                               bool has_file_clip,
                               bool can_run_as_admin) {
    open = true;
    for_items = true;
    target_pane = pane_idx;
    anchor_x = x;
    anchor_y = y;
    hovered_quick = -1;
    hovered_item = -1;
    ResetSubmenu();
    static_verbs = std::move(static_ext);
    shell_ext_loaded = false;
    shell_ext_items.clear();

    quick_bar = {
        {L"✂", L"剪切", L"Ctrl+X", CtxAction::Cut, false, false},
        {L"❐", L"复制", L"Ctrl+C", CtxAction::Copy, false, false},
        {L"✎", L"重命名", L"F2", CtxAction::Rename, false, false},
        {L"✕", L"删除", L"Del", CtxAction::DeleteRecycle, false, true},
    };

    items.clear();
    items.push_back({L"▶", L"打开", L"Enter", CtxAction::Open});
    if (can_run_as_admin) {
        items.push_back({L"🛡", L"以管理员身份运行", L"Ctrl+Shift+Enter", CtxAction::RunAsAdmin});
    }
    if (is_search_view) {
        items.push_back({L"⌖", L"打开文件所在位置", L"", CtxAction::OpenFileLocation});
    }
    if (is_dir) {
        items.push_back({L"⊞", L"在新标签页中打开", L"", CtxAction::OpenInNewTab});
        items.push_back({L"❐", L"在新窗口中打开", L"", CtxAction::OpenInNewWindow});
    }
    items.push_back({L"◧", L"快速预览", L"Space", CtxAction::QuickPreview});
    items.push_back({L"⌘", L"复制文件地址", L"", CtxAction::CopyPath});
    if (is_archive) {
        items.push_back({L"▤", L"解压到同名文件夹", L"", CtxAction::ExtractArchive});
    }
    items.push_back({L"📦", L"压缩为 ZIP 压缩包", L"", CtxAction::CompressToZip});
    if (!is_search_view) {
        items.push_back({L"", L"", L"", CtxAction::None, true});
        items.push_back({L"＋", L"新建文件夹", L"Ctrl+Shift+N", CtxAction::NewFolder});
        CtxMenuItem nf;
        nf.icon = L"▤";
        nf.label = L"新建文件";
        nf.action = CtxAction::None;
        nf.has_submenu = true;
        nf.is_new_file_root = true;
        items.push_back(std::move(nf));
        if (can_paste_image) {
            items.push_back({L"🖼", L"粘贴截图为 PNG", has_file_clip ? L"" : L"Ctrl+V", CtxAction::PasteClipboardImage});
        }
        if (can_paste_text) {
            items.push_back({L"📝", L"粘贴文本为 TXT", L"Ctrl+Shift+V", CtxAction::PasteClipboardText});
        }
    }

    if (!static_verbs.empty() || include_dynamic_ext_entry) {
        items.push_back({L"", L"", L"", CtxAction::None, true});
        for (size_t i = 0; i < static_verbs.size(); ++i) {
            CtxMenuItem mi;
            mi.icon = L"◆";
            mi.label = static_verbs[i].label;
            mi.action = CtxAction::StaticShellVerb;
            mi.shell_cmd_id = static_cast<uint32_t>(i);
            mi.ext_icon = static_verbs[i].icon;
            items.push_back(std::move(mi));
        }
        if (include_dynamic_ext_entry) {
            CtxMenuItem dyn;
            dyn.icon = L"❖";
            dyn.label = L"第三方扩展";
            dyn.action = CtxAction::None;
            dyn.has_submenu = true;
            dyn.is_dynamic_ext_root = true;
            items.push_back(std::move(dyn));
        }
    }

    items.push_back({L"", L"", L"", CtxAction::None, true});
    items.push_back({L"⇄", is_dir ? L"共享此文件夹（局域网 / 穿透）" : L"生成临时下载直链", L"", CtxAction::ShareItem});
    items.push_back({L"ℹ", L"属性", L"Alt+Enter", CtxAction::Properties});
    items.push_back({L"⋯", L"显示更多选项（Win10 原生菜单）", L"", CtxAction::SystemMoreOptions});

    LayoutPopup(x, y, win_w, win_h);
}

void CtxMenuState::OpenForEmpty(int pane_idx, float x, float y, float win_w, float win_h,
                                std::vector<StaticShellVerb> static_ext,
                                bool include_dynamic_ext_entry,
                                bool can_paste_image,
                                bool can_paste_text,
                                bool has_file_clip,
                                int group_by_mode,
                                bool has_collapsed_groups,
                                int sort_field,
                                bool sort_asc,
                                bool has_view_override) {
    open = true;
    for_items = false;
    target_pane = pane_idx;
    anchor_x = x;
    anchor_y = y;
    hovered_quick = -1;
    hovered_item = -1;
    ResetSubmenu();
    static_verbs = std::move(static_ext);
    shell_ext_loaded = false;
    shell_ext_items.clear();
    quick_bar.clear();

    CtxMenuItem nf_root;
    nf_root.icon = L"▤";
    nf_root.label = L"新建文件";
    nf_root.action = CtxAction::None;
    nf_root.has_submenu = true;
    nf_root.is_new_file_root = true;

    current_group_by = group_by_mode;
    any_group_collapsed = has_collapsed_groups;
    current_sort_field = sort_field;
    current_sort_asc = sort_asc;
    current_is_recycle_bin = false;
    current_has_view_override = has_view_override;

    CtxMenuItem sort_root = MakeSortByRootItem(sort_field, sort_asc, false);

    CtxMenuItem grp_root;
    grp_root.icon = L"▤";
    grp_root.label = L"分组依据";
    grp_root.action = CtxAction::None;
    grp_root.has_submenu = true;
    grp_root.is_group_by_root = true;

    items.clear();
    items.push_back({L"＋", L"新建文件夹", L"Ctrl+Shift+N", CtxAction::NewFolder});
    items.push_back(std::move(nf_root));
    items.push_back({L"📋", L"粘贴", L"Ctrl+V", CtxAction::Paste});
    if (can_paste_image) {
        items.push_back({L"🖼", L"粘贴截图为 PNG", has_file_clip ? L"" : L"Ctrl+V", CtxAction::PasteClipboardImage});
    }
    if (can_paste_text) {
        items.push_back({L"📝", L"粘贴文本为 TXT", L"Ctrl+Shift+V", CtxAction::PasteClipboardText});
    }
    items.push_back({L"", L"", L"", CtxAction::None, true});
    items.push_back({L"↻", L"刷新", L"F5", CtxAction::Refresh});
    items.push_back({L"↩", L"撤销", L"Ctrl+Z", CtxAction::Undo});
    items.push_back({L"☰", L"切换视图模式", L"", CtxAction::ToggleView});
    items.push_back(std::move(sort_root));
    items.push_back(std::move(grp_root));
    items.push_back({L"◫", L"切换左右分屏", L"F3", CtxAction::ToggleSplit});

    if (!static_verbs.empty() || include_dynamic_ext_entry) {
        items.push_back({L"", L"", L"", CtxAction::None, true});
        for (size_t i = 0; i < static_verbs.size(); ++i) {
            CtxMenuItem mi;
            mi.icon = L"◆";
            mi.label = static_verbs[i].label;
            mi.action = CtxAction::StaticShellVerb;
            mi.shell_cmd_id = static_cast<uint32_t>(i);
            mi.ext_icon = static_verbs[i].icon;
            items.push_back(std::move(mi));
        }
        if (include_dynamic_ext_entry) {
            CtxMenuItem dyn;
            dyn.icon = L"❖";
            dyn.label = L"第三方扩展";
            dyn.action = CtxAction::None;
            dyn.has_submenu = true;
            dyn.is_dynamic_ext_root = true;
            items.push_back(std::move(dyn));
        }
    }

    items.push_back({L"", L"", L"", CtxAction::None, true});
    items.push_back({L">_", L"在此处打开终端", L"", CtxAction::OpenTerminal});
    items.push_back({L"⇄", L"共享此文件夹（局域网 / 穿透）", L"", CtxAction::ShareItem});
    items.push_back({L"ℹ", L"目录属性", L"", CtxAction::Properties});
    items.push_back({L"⋯", L"显示更多选项（Win10 原生菜单）", L"", CtxAction::SystemMoreOptions});

    LayoutPopup(x, y, win_w, win_h);
}

void CtxMenuState::OpenForDrive(int drive_idx, float x, float y, float win_w, float win_h,
                                bool can_format, bool can_eject) {
    open = true;
    for_items = false;
    target_pane = drive_idx;
    anchor_x = x;
    anchor_y = y;
    hovered_quick = -1;
    hovered_item = -1;
    ResetSubmenu();
    static_verbs.clear();
    shell_ext_loaded = false;
    shell_ext_items.clear();
    quick_bar.clear();

    items = {
        {L"▶", L"打开磁盘", L"", CtxAction::DriveOpen},
        {L"⇄", L"共享此磁盘（局域网 / 穿透）", L"", CtxAction::DriveShare},
    };
    if (can_eject) {
        items.push_back({L"⏏", L"安全弹出", L"", CtxAction::DriveEject});
    }
    if (can_format) {
        items.push_back({L"", L"", L"", CtxAction::None, true});
        items.push_back({L"⟳", L"格式化…", L"", CtxAction::DriveFormat, false, true});
    }
    items.push_back({L"", L"", L"", CtxAction::None, true});
    items.push_back({L"ℹ", L"磁盘属性", L"", CtxAction::DriveProperties});

    LayoutPopup(x, y, win_w, win_h);
}

void CtxMenuState::OpenForHomeEmpty(int pane_idx, float x, float y, float win_w, float win_h) {
    open = true;
    for_items = false;
    target_pane = pane_idx;
    anchor_x = x;
    anchor_y = y;
    hovered_quick = -1;
    hovered_item = -1;
    ResetSubmenu();
    static_verbs.clear();
    shell_ext_loaded = false;
    shell_ext_items.clear();
    quick_bar.clear();

    items = {
        {L"＋", L"添加网络位置（WebDAV / SFTP / SMB）", L"", CtxAction::AddRemoteConnection},
        {L"↻", L"刷新磁盘与网络位置", L"F5", CtxAction::Refresh},
        {L"", L"", L"", CtxAction::None, true},
        {L"⇄", L"打开 Blink 共享中心…", L"", CtxAction::PrefShareCenter},
        {L"⚙", L"Blink 设置中心…", L"", CtxAction::PrefSettingsCenter},
    };

    LayoutPopup(x, y, win_w, win_h);
}

void CtxMenuState::OpenForRecycleBinItem(int pane_idx, float x, float y, float win_w, float win_h) {
    open = true;
    for_items = false;
    target_pane = pane_idx;
    anchor_x = x;
    anchor_y = y;
    hovered_quick = -1;
    hovered_item = -1;
    ResetSubmenu();
    static_verbs.clear();
    shell_ext_loaded = false;
    shell_ext_items.clear();
    quick_bar.clear();

    items = {
        {L"↺", L"还原到原位置", L"Enter", CtxAction::RecycleRestore},
        {L"⌖", L"打开原所在文件夹", L"", CtxAction::RecycleOpenOrigDir},
        {L"", L"", L"", CtxAction::None, true},
        {L"✂", L"剪切（还原到其他位置）", L"Ctrl+X", CtxAction::Cut},
        {L"⧉", L"复制", L"Ctrl+C", CtxAction::Copy},
        {L"⎘", L"复制原路径", L"", CtxAction::CopyPath},
        {L"", L"", L"", CtxAction::None, true},
        {L"✕", L"彻底删除选中项…", L"Del", CtxAction::RecycleDeletePerm, false, true},
        {L"♻", L"清空回收站…", L"", CtxAction::RecycleEmptyBin, false, true},
        {L"", L"", L"", CtxAction::None, true},
        {L"ℹ", L"属性", L"Alt+Enter", CtxAction::Properties},
    };
    LayoutPopup(x, y, win_w, win_h);
}

void CtxMenuState::OpenForRecycleBinEmpty(int pane_idx, float x, float y, float win_w, float win_h, bool has_items,
                                          int sort_field, bool sort_asc, bool has_view_override) {
    open = true;
    for_items = false;
    target_pane = pane_idx;
    anchor_x = x;
    anchor_y = y;
    hovered_quick = -1;
    hovered_item = -1;
    current_sort_field = sort_field;
    current_sort_asc = sort_asc;
    current_is_recycle_bin = true;
    current_has_view_override = has_view_override;
    ResetSubmenu();
    static_verbs.clear();
    shell_ext_loaded = false;
    shell_ext_items.clear();
    quick_bar.clear();

    items.clear();
    if (has_items) {
        items.push_back({L"↺", L"全部还原", L"", CtxAction::RecycleRestoreAll});
        items.push_back({L"♻", L"清空回收站…", L"", CtxAction::RecycleEmptyBin, false, true});
        items.push_back({L"", L"", L"", CtxAction::None, true});
    }
    items.push_back({L"↻", L"刷新", L"F5", CtxAction::Refresh});
    items.push_back({L"↩", L"撤销", L"Ctrl+Z", CtxAction::Undo});
    items.push_back({L"☰", L"切换视图模式", L"", CtxAction::ToggleView});
    items.push_back(MakeSortByRootItem(sort_field, sort_asc, true));
    items.push_back({L"◫", L"切换左右分屏", L"F3", CtxAction::ToggleSplit});
    LayoutPopup(x, y, win_w, win_h);
}

void CtxMenuState::OpenForSidebar(int target_idx, bool is_pinned, bool is_home_or_blank,
                                  float x, float y, float win_w, float win_h,
                                  std::vector<std::pair<std::wstring, bool>> place_toggles,
                                  bool is_recycle_bin) {
    open = true;
    for_items = false;
    target_pane = target_idx;
    sidebar_target_is_pinned = is_pinned;
    sidebar_place_toggles = std::move(place_toggles);
    anchor_x = x;
    anchor_y = y;
    hovered_quick = -1;
    hovered_item = -1;
    ResetSubmenu();
    static_verbs.clear();
    shell_ext_loaded = false;
    shell_ext_items.clear();
    quick_bar.clear();

    items.clear();
    if (!is_home_or_blank && target_idx >= 0) {
        items.push_back({L"▶", L"打开", L"", CtxAction::SidebarOpenTarget});
        items.push_back({L"⊞", L"在新标签页中打开", L"", CtxAction::SidebarOpenTargetNewTab});
        if (is_recycle_bin) {
            items.push_back({L"♻", L"清空回收站…", L"", CtxAction::RecycleEmptyBin, false, true});
        }
        items.push_back({L"", L"", L"", CtxAction::None, true});
    }

    CtxMenuItem places_root;
    places_root.icon = L"☰";
    places_root.label = L"快捷入口";
    places_root.action = CtxAction::None;
    places_root.has_submenu = true;
    places_root.is_sidebar_places_root = true;
    items.push_back(std::move(places_root));

    if (is_pinned && target_idx >= 0) {
        items.push_back({L"✕", L"从固定收藏移除", L"", CtxAction::SidebarRemovePinned, false, true});
    } else if (!is_home_or_blank && target_idx >= 0) {
        items.push_back({L"★", L"添加到固定收藏", L"", CtxAction::SidebarPinTarget});
        items.push_back({L"✕", L"隐藏当前快捷入口", L"", CtxAction::SidebarHideTargetPlace, false, true});
    } else {
        items.push_back({L"★", L"固定当前目录到收藏", L"", CtxAction::SidebarPinCurrent});
    }

    items.push_back({L"", L"", L"", CtxAction::None, true});
    items.push_back({L"＋", L"添加网络位置…", L"", CtxAction::AddRemoteConnection});

    LayoutPopup(x, y, win_w, win_h);
}

void CtxMenuState::OpenForSidebarTreeNode(int tree_row_idx, bool is_expanded, bool is_known_empty, bool is_remote,
                                          float x, float y, float win_w, float win_h) {
    open = true;
    for_items = false;
    target_pane = tree_row_idx;
    sidebar_target_is_pinned = false;
    anchor_x = x;
    anchor_y = y;
    hovered_quick = -1;
    hovered_item = -1;
    ResetSubmenu();
    static_verbs.clear();
    shell_ext_loaded = false;
    shell_ext_items.clear();
    quick_bar.clear();

    items.clear();
    items.push_back({L"▶", L"打开", L"", CtxAction::SidebarTreeOpen});
    items.push_back({L"⊞", L"在新标签页中打开", L"", CtxAction::SidebarTreeOpenNewTab});
    items.push_back({L"↗", L"在新窗口中打开", L"", CtxAction::SidebarTreeOpenNewWindow});
    if (!is_known_empty) {
        items.push_back({is_expanded ? L"▾" : L"▸",
                         is_expanded ? L"折叠子目录" : L"展开子目录",
                         L"", CtxAction::SidebarTreeToggleExpand});
    }
    items.push_back({L"", L"", L"", CtxAction::None, true});
    items.push_back({L"★", L"添加到固定收藏", L"", CtxAction::SidebarTreePin});
    items.push_back({L">_", is_remote ? L"在终端中打开 (SSH)" : L"在终端中打开", L"", CtxAction::SidebarTreeTerminal});
    if (!is_remote) {
        items.push_back({L"⇄", L"共享此文件夹…", L"", CtxAction::SidebarTreeShare});
    }
    items.push_back({L"", L"", L"", CtxAction::None, true});
    items.push_back({L"ⓘ", L"属性", L"", CtxAction::SidebarTreeProperties});

    LayoutPopup(x, y, win_w, win_h);
}

void CtxMenuState::OpenForRemote(int remote_idx, float x, float y, float win_w, float win_h,
                                 bool can_mount, const std::wstring& mounted_drive) {
    open = true;
    for_items = false;
    target_pane = remote_idx;
    anchor_x = x;
    anchor_y = y;
    hovered_quick = -1;
    hovered_item = -1;
    ResetSubmenu();
    static_verbs.clear();
    shell_ext_loaded = false;
    shell_ext_items.clear();
    quick_bar.clear();

    items.clear();
    items.push_back({L"▶", L"连接 / 打开", L"", CtxAction::RemoteConnect, false, false});
    if (can_mount) {
        if (!mounted_drive.empty()) {
            items.push_back({L"▤", L"打开本地挂载盘 (" + mounted_drive + L")", L"", CtxAction::RemoteOpenMountedDrive, false, false});
            items.push_back({L"⏏", L"卸载本地磁盘 (" + mounted_drive + L")", L"", CtxAction::RemoteToggleMount, false, false});
        } else {
            items.push_back({L"▤", L"挂载为本地磁盘 (WinFsp)", L"", CtxAction::RemoteToggleMount, false, false});
        }
    }
    items.push_back({L"★", L"固定到快速访问", L"", CtxAction::RemotePinFavorite, false, false});
    items.push_back({L"✎", L"编辑连接设置", L"", CtxAction::RemoteEdit, false, false});
    items.push_back({L"", L"", L"", CtxAction::None, true, false});
    items.push_back({L"✕", L"删除此连接", L"", CtxAction::RemoteDelete, false, true});

    LayoutPopup(x, y, win_w, win_h);
}

void CtxMenuState::OpenForRemoteItem(int pane_idx, float x, float y, float win_w, float win_h, bool is_dir,
                                     bool can_paste_image, bool can_paste_text, bool has_file_clip,
                                     size_t selected_count) {
    open = true;
    for_items = true;
    target_pane = pane_idx;
    anchor_x = x;
    anchor_y = y;
    hovered_quick = -1;
    hovered_item = -1;
    ResetSubmenu();
    static_verbs.clear();
    shell_ext_loaded = false;
    shell_ext_items.clear();

    const bool multi = (selected_count >= 2);
    quick_bar = {
        {L"✂", L"剪切", L"Ctrl+X", CtxAction::Cut, false, false},
        {L"❐", L"复制", L"Ctrl+C", CtxAction::Copy, false, false},
        {L"✎", multi ? L"批量重命名" : L"重命名", L"F2", CtxAction::Rename, false, false},
        {L"✕", L"删除", L"Del", CtxAction::RemoteDeleteItem, false, true},
    };

    items.clear();
    items.push_back({L"▶", is_dir ? L"打开" : L"打开 / 播放", L"Enter", CtxAction::Open});
    if (is_dir && !multi) {
        items.push_back({L"⊞", L"在新标签页中打开", L"", CtxAction::OpenInNewTab});
        items.push_back({L"❐", L"在新窗口中打开", L"", CtxAction::OpenInNewWindow});
    }
    items.push_back({L"👁", L"快速预览", L"Space", CtxAction::QuickPreview});
    if (multi) {
        items.push_back({L"✎", L"批量重命名…", L"F2", CtxAction::Rename});
    }
    items.push_back({L"⌘", L"复制文件地址", L"", CtxAction::CopyPath});
    items.push_back({L"⬇", is_dir ? L"下载到本地文件夹..." : L"另存到本地...", L"", CtxAction::RemoteDownloadTo});
    items.push_back({L"", L"", L"", CtxAction::None, true});
    items.push_back({L"📋", L"粘贴", L"Ctrl+V", CtxAction::Paste});
    if (can_paste_image) {
        items.push_back({L"🖼", L"粘贴截图为 PNG", has_file_clip ? L"" : L"Ctrl+V", CtxAction::PasteClipboardImage});
    }
    if (can_paste_text) {
        items.push_back({L"📝", L"粘贴文本为 TXT", L"Ctrl+Shift+V", CtxAction::PasteClipboardText});
    }
    items.push_back({L"＋", L"新建文件夹", L"Ctrl+Shift+N", CtxAction::NewFolder});
    items.push_back({L"📄", L"新建文本文档", L"", CtxAction::NewTextFile});
    items.push_back({L"⬆", L"上传本地文件到此处...", L"", CtxAction::RemoteUploadFiles});
    items.push_back({L"", L"", L"", CtxAction::None, true});
    items.push_back({L"↻", L"刷新", L"F5", CtxAction::Refresh});
    items.push_back({L"☰", L"切换视图模式", L"", CtxAction::ToggleView});
    items.push_back({L"◫", L"切换左右分屏", L"F3", CtxAction::ToggleSplit});
    items.push_back({L"", L"", L"", CtxAction::None, true});
    items.push_back({L"ⓘ", L"属性", L"Alt+Enter", CtxAction::Properties});

    LayoutPopup(x, y, win_w, win_h);
}

void CtxMenuState::OpenForRemoteEmpty(int pane_idx, float x, float y, float win_w, float win_h,
                                      bool can_paste_image, bool can_paste_text, bool has_file_clip,
                                      int group_by_mode, bool has_collapsed_groups,
                                      int sort_field, bool sort_asc, bool has_view_override) {
    open = true;
    for_items = false;
    target_pane = pane_idx;
    anchor_x = x;
    anchor_y = y;
    hovered_quick = -1;
    hovered_item = -1;
    current_group_by = group_by_mode;
    any_group_collapsed = has_collapsed_groups;
    current_sort_field = sort_field;
    current_sort_asc = sort_asc;
    current_is_recycle_bin = false;
    current_has_view_override = has_view_override;
    ResetSubmenu();
    static_verbs.clear();
    shell_ext_loaded = false;
    shell_ext_items.clear();
    quick_bar.clear();

    CtxMenuItem sort_root = MakeSortByRootItem(sort_field, sort_asc, false);

    CtxMenuItem grp_root;
    grp_root.icon = L"▤";
    grp_root.label = L"分组依据";
    grp_root.action = CtxAction::None;
    grp_root.has_submenu = true;
    grp_root.is_group_by_root = true;

    items.clear();
    items.push_back({L"＋", L"新建文件夹", L"Ctrl+Shift+N", CtxAction::NewFolder});
    items.push_back({L"📄", L"新建文本文档", L"", CtxAction::NewTextFile});
    items.push_back({L"📋", L"粘贴", L"Ctrl+V", CtxAction::Paste});
    if (can_paste_image) {
        items.push_back({L"🖼", L"粘贴截图为 PNG", has_file_clip ? L"" : L"Ctrl+V", CtxAction::PasteClipboardImage});
    }
    if (can_paste_text) {
        items.push_back({L"📝", L"粘贴文本为 TXT", L"Ctrl+Shift+V", CtxAction::PasteClipboardText});
    }
    items.push_back({L"⬆", L"上传本地文件到此处...", L"", CtxAction::RemoteUploadFiles});
    items.push_back({L"", L"", L"", CtxAction::None, true});
    items.push_back({L"↻", L"刷新", L"F5", CtxAction::Refresh});
    items.push_back({L"☰", L"切换视图模式", L"", CtxAction::ToggleView});
    items.push_back(std::move(sort_root));
    items.push_back(std::move(grp_root));
    items.push_back({L"◫", L"切换左右分屏", L"F3", CtxAction::ToggleSplit});
    items.push_back({L">_", L"在终端中打开 (SSH)", L"", CtxAction::OpenTerminal});
    items.push_back({L"", L"", L"", CtxAction::None, true});
    items.push_back({L"ⓘ", L"目录属性", L"Alt+Enter", CtxAction::Properties});

    LayoutPopup(x, y, win_w, win_h);
}

void CtxMenuState::OpenForColumnHeader(int pane_idx, float x, float y, float win_w, float win_h, uint32_t col_mask) {
    open = true;
    for_items = false;
    target_pane = pane_idx;
    anchor_x = x;
    anchor_y = y;
    hovered_quick = -1;
    hovered_item = -1;
    ResetSubmenu();
    static_verbs.clear();
    shell_ext_loaded = false;
    shell_ext_items.clear();
    quick_bar.clear();

    struct ColDef { uint32_t bit; const wchar_t* label; };
    static constexpr ColDef kCols[] = {
        {0, L"修改日期"},
        {1, L"类型"},
        {2, L"大小"},
        {3, L"创建时间"},
        {4, L"扩展名"},
        {5, L"文件属性"},
    };
    items.clear();
    for (const auto& c : kCols) {
        const bool on = (col_mask & (1u << c.bit)) != 0;
        CtxMenuItem it;
        it.icon = on ? L"✓" : L" ";
        it.label = c.label;
        it.action = CtxAction::ToggleDetailColumn;
        it.shell_cmd_id = c.bit;
        it.highlighted = on;
        items.push_back(std::move(it));
    }
    LayoutPopup(x, y, win_w, win_h);
}

void CtxMenuState::OpenForViewDropdown(float x, float y, float win_w, float win_h, int view_mode, bool show_hidden,
                                       int group_by_mode, bool show_folder_sizes, bool has_collapsed_groups,
                                       int sort_field, bool sort_asc, bool is_recycle_bin, bool has_view_override) {
    open = true;
    for_items = false;
    target_pane = 0;
    anchor_x = x;
    anchor_y = y;
    hovered_quick = -1;
    hovered_item = -1;
    current_group_by = group_by_mode;
    any_group_collapsed = has_collapsed_groups;
    current_sort_field = sort_field;
    current_sort_asc = sort_asc;
    current_is_recycle_bin = is_recycle_bin;
    current_has_view_override = has_view_override;
    ResetSubmenu();
    static_verbs.clear();
    shell_ext_loaded = false;
    shell_ext_items.clear();
    quick_bar.clear();

    CtxMenuItem sort_root = MakeSortByRootItem(sort_field, sort_asc, is_recycle_bin);

    CtxMenuItem grp_root;
    grp_root.icon = (group_by_mode != 0) ? L"✓" : L"▤";
    grp_root.label = L"分组依据";
    grp_root.action = CtxAction::None;
    grp_root.has_submenu = true;
    grp_root.is_group_by_root = true;
    grp_root.highlighted = (group_by_mode != 0);

    items.clear();
    items.push_back({view_mode == 0 ? L"✓" : L" ", L"详细信息", L"", CtxAction::ViewDetails});
    items.push_back({view_mode == 1 ? L"✓" : L" ", L"网格 / 缩略图", L"", CtxAction::ViewGrid});
    items.push_back({view_mode == 2 ? L"✓" : L" ", L"紧凑列表", L"", CtxAction::ViewCompact});
    items.push_back({view_mode == 3 ? L"✓" : L" ", L"照片墙（原比例瀑布流）", L"", CtxAction::ViewPhotoWall});
    items.push_back({L"", L"", L"", CtxAction::None, true});
    items.push_back(std::move(sort_root));
    items.push_back(std::move(grp_root));
    if (!is_recycle_bin) {
        items.push_back({L"", L"", L"", CtxAction::None, true});
        items.push_back({L"↳", L"套用到当前及子文件夹", L"", CtxAction::ViewScopeSubtree});
        items.push_back({L"★", L"设为全局默认视图与排序", L"", CtxAction::ViewScopeGlobal});
        if (has_view_override) {
            items.push_back({L"↺", L"恢复当前目录默认设置", L"", CtxAction::ViewScopeResetCurrent});
        }
    }
    items.push_back({L"", L"", L"", CtxAction::None, true});
    items.push_back({show_folder_sizes ? L"✓" : L" ", L"计算并显示文件夹大小", L"", CtxAction::ToggleFolderSizes});
    items.push_back({show_hidden ? L"✓" : L" ", L"显示隐藏文件", L"", CtxAction::ToggleHiddenFiles});

    LayoutPopup(x, y, win_w, win_h);
}

void CtxMenuState::OpenForSortDropdown(float x, float y, float win_w, float win_h,
                                       int sort_field, bool sort_asc, bool is_recycle_bin,
                                       bool has_view_override) {
    open = true;
    for_items = false;
    target_pane = 0;
    anchor_x = x;
    anchor_y = y;
    hovered_quick = -1;
    hovered_item = -1;
    current_sort_field = sort_field;
    current_sort_asc = sort_asc;
    current_is_recycle_bin = is_recycle_bin;
    current_has_view_override = has_view_override;
    ResetSubmenu();
    static_verbs.clear();
    shell_ext_loaded = false;
    shell_ext_items.clear();
    quick_bar.clear();

    items.clear();
    AppendSortAndScopeOptions(items, sort_field, sort_asc, is_recycle_bin, has_view_override);
    LayoutPopup(x, y, win_w, win_h);
}

void CtxMenuState::OpenForAppPrefs(float x, float y, float win_w, float win_h, int close_action, bool is_default_fm) {
    open = true;
    for_items = false;
    target_pane = 0;
    anchor_x = x;
    anchor_y = y;
    hovered_quick = -1;
    hovered_item = -1;
    ResetSubmenu();
    static_verbs.clear();
    shell_ext_loaded = false;
    shell_ext_items.clear();
    quick_bar.clear();

    const bool stay_tray = (close_action == 2);
    items = {
        {L"⚙", L"Blink 设置中心…", L"", CtxAction::PrefSettingsCenter},
        {L"◐", L"外观与个性化设置…", L"", CtxAction::PrefAppearance},
        {L"⇄", L"Blink 共享中心…", L"", CtxAction::PrefShareCenter},
        {L"☁", L"远端存储与挂载管理…", L"", CtxAction::PrefRemoteManager},
        {L"＋", L"添加网络位置…", L"", CtxAction::AddRemoteConnection},
        {L"⚡", L"重建全盘索引…", L"", CtxAction::PrefRebuildIndex},
        {L"", L"", L"", CtxAction::None, true},
        {is_default_fm ? L"✓" : L" ", L"设为默认文件管理器", L"", CtxAction::PrefToggleDefaultFm},
        {stay_tray ? L"✓" : L" ", L"关闭时后台常驻托盘", L"", CtxAction::PrefToggleCloseTray},
        {L"", L"", L"", CtxAction::None, true},
        {L"✕", L"退出 Blink", L"", CtxAction::PrefExitApp, false, true},
    };

    LayoutPopup(x, y, win_w, win_h);
}

void CtxMenuState::OpenForTab(int tab_idx, float x, float y, float win_w, float win_h,
                              int tab_count, bool has_closed_tabs) {
    open = true;
    for_items = false;
    target_pane = tab_idx;
    hovered_quick = -1;
    hovered_item = -1;
    ResetSubmenu();
    quick_bar.clear();
    static_verbs.clear();
    shell_ext_loaded = false;
    shell_ext_items.clear();
    items.clear();
    items.push_back({L"＋", L"新建标签页", L"Ctrl+T", CtxAction::TabNew});
    items.push_back({L"❐", L"复制标签页", L"", CtxAction::TabDuplicate});
    items.push_back({L"↗", L"将标签页移动到新窗口", L"", CtxAction::TabMoveToNewWindow});
    items.push_back({L"", L"", L"", CtxAction::None, true});
    if (tab_count > 1) {
        items.push_back({L"✕", L"关闭标签页", L"Ctrl+W", CtxAction::TabClose});
        items.push_back({L"⊟", L"关闭其他标签页", L"", CtxAction::TabCloseOthers});
        if (tab_idx + 1 < tab_count) {
            items.push_back({L"⇥", L"关闭右侧标签页", L"", CtxAction::TabCloseRight});
        }
    }
    if (has_closed_tabs) {
        if (tab_count > 1) items.push_back({L"", L"", L"", CtxAction::None, true});
        items.push_back({L"↺", L"重新打开已关闭的标签页", L"Ctrl+Shift+T", CtxAction::TabReopenClosed});
    }
    LayoutPopup(x, y, win_w, win_h);
}

void CtxMenuState::ResetSub2() noexcept {
    sub2_open = false;
    sub2_parent_idx = -1;
    sub2_items.clear();
    sub2_item_rects.clear();
    sub2_hovered_item = -1;
    sub2_aim_.Reset();
}

void CtxMenuState::ResetSubmenu() noexcept {
    ResetSub2();
    sub_open = false;
    sub_parent_idx = -1;
    sub_items.clear();
    sub_item_rects.clear();
    sub_hovered_item = -1;
    sub_aim_.Reset();
}

bool CtxMenuState::ItemHasMainSubmenu(int item_idx) const noexcept {
    if (item_idx < 0 || item_idx >= static_cast<int>(items.size())) return false;
    const auto& it = items[static_cast<size_t>(item_idx)];
    return it.is_dynamic_ext_root || it.is_sidebar_places_root ||
           it.is_new_file_root || it.is_sort_by_root || it.is_group_by_root;
}

void CtxMenuState::OpenMainSubmenuForItem(int item_idx) {
    if (item_idx < 0 || item_idx >= static_cast<int>(items.size())) {
        ResetSubmenu();
        return;
    }
    const auto& it = items[static_cast<size_t>(item_idx)];
    if (it.is_dynamic_ext_root) {
        OpenDynamicRootSubmenu(item_idx);
    } else if (it.is_sidebar_places_root) {
        OpenSidebarPlacesSubmenu(item_idx);
    } else if (it.is_new_file_root) {
        OpenNewFileSubmenu(item_idx);
    } else if (it.is_sort_by_root) {
        OpenSortBySubmenu(item_idx);
    } else if (it.is_group_by_root) {
        OpenGroupBySubmenu(item_idx);
    }
}

void CtxMenuState::SeedSubmenuAimAnchor(int parent_idx) noexcept {
    if (parent_idx < 0 || parent_idx >= static_cast<int>(item_rects.size())) {
        sub_aim_.Reset();
        return;
    }
    const auto& pr = item_rects[static_cast<size_t>(parent_idx)];
    if (last_hover_x >= popup_rect.left && last_hover_x <= popup_rect.right &&
        last_hover_y >= pr.top - 1.5f && last_hover_y <= pr.bottom + 1.5f) {
        sub_aim_.SetAnchor(last_hover_x, last_hover_y);
    } else {
        sub_aim_.SetAnchor((pr.left + pr.right) * 0.5f, (pr.top + pr.bottom) * 0.5f);
    }
}

void CtxMenuState::SeedSub2AimAnchor(int parent_sub_idx) noexcept {
    if (parent_sub_idx < 0 || parent_sub_idx >= static_cast<int>(sub_item_rects.size())) {
        sub2_aim_.Reset();
        return;
    }
    const auto& pr = sub_item_rects[static_cast<size_t>(parent_sub_idx)];
    if (last_hover_x >= sub_popup_rect.left && last_hover_x <= sub_popup_rect.right &&
        last_hover_y >= pr.top - 1.5f && last_hover_y <= pr.bottom + 1.5f) {
        sub2_aim_.SetAnchor(last_hover_x, last_hover_y);
    } else {
        sub2_aim_.SetAnchor((pr.left + pr.right) * 0.5f, (pr.top + pr.bottom) * 0.5f);
    }
}

bool CtxMenuState::SetDynamicShellExtItems(uint64_t gen, std::vector<ShellExtItem> ext_items) {
    if (!open || gen != menu_gen) return false;
    // Filter out items already present on main menu via instant static registry verbs
    std::vector<ShellExtItem> filtered;
    filtered.reserve(ext_items.size());
    for (auto& ext : ext_items) {
        bool dup = false;
        for (const auto& sv : static_verbs) {
            if (_wcsicmp(sv.label.c_str(), ext.label.c_str()) == 0) {
                dup = true;
                break;
            }
        }
        if (!dup) filtered.push_back(std::move(ext));
    }
    shell_ext_items = std::move(filtered);
    shell_ext_loaded = true;

    // Never resize or jump the main menu! Only refresh the submenu if it is already open,
    // preserving any active mid-flight aiming cone state.
    if (sub_open && sub_parent_idx >= 0) {
        const int p = sub_parent_idx;
        const SubmenuAimTracker saved_aim = sub_aim_;
        sub_open = false;
        OpenDynamicRootSubmenu(p);
        if (saved_aim.anchor_valid) {
            sub_aim_ = saved_aim;
        }
        return true;
    }
    return false;
}

void CtxMenuState::OpenDynamicRootSubmenu(int item_idx) {
    if (item_idx < 0 || item_idx >= static_cast<int>(items.size())) {
        ResetSubmenu();
        return;
    }
    if (sub_open && sub_parent_idx == item_idx) return;

    ResetSub2();
    sub_open = true;
    sub_parent_idx = item_idx;
    sub_hovered_item = -1;
    sub_items.clear();

    if (!shell_ext_loaded) {
        CtxMenuItem loading;
        loading.icon = L"…";
        loading.label = L"正在读取系统扩展…";
        loading.action = CtxAction::None;
        sub_items.push_back(std::move(loading));
    } else if (shell_ext_items.empty()) {
        CtxMenuItem empty_it;
        empty_it.icon = L"·";
        empty_it.label = L"无额外动态扩展";
        empty_it.action = CtxAction::None;
        sub_items.push_back(std::move(empty_it));
    } else {
        sub_items.reserve(shell_ext_items.size());
        for (size_t i = 0; i < shell_ext_items.size(); ++i) {
            const auto& ext = shell_ext_items[i];
            CtxMenuItem mi;
            mi.icon = ext.has_submenu ? L"▤" : L"◆";
            mi.label = ext.label;
            mi.action = CtxAction::ShellExtCommand;
            mi.has_submenu = ext.has_submenu;
            mi.shell_cmd_id = ext.cmd_id;
            mi.shell_ext_idx = static_cast<int>(i);
            mi.ext_icon = ext.icon;
            sub_items.push_back(std::move(mi));
        }
    }
    LayoutSubmenu(item_idx);
}

void CtxMenuState::OpenSidebarPlacesSubmenu(int item_idx) {
    if (item_idx < 0 || item_idx >= static_cast<int>(items.size())) {
        ResetSubmenu();
        return;
    }
    if (sub_open && sub_parent_idx == item_idx) return;

    ResetSub2();
    sub_open = true;
    sub_parent_idx = item_idx;
    sub_hovered_item = -1;
    sub_items.clear();
    sub_items.reserve(sidebar_place_toggles.size());
    for (size_t i = 0; i < sidebar_place_toggles.size(); ++i) {
        CtxMenuItem mi;
        const bool enabled = sidebar_place_toggles[i].second;
        mi.icon = enabled ? L"✓" : L" ";
        mi.label = sidebar_place_toggles[i].first;
        mi.action = CtxAction::SidebarTogglePlace;
        mi.shell_cmd_id = static_cast<uint32_t>(i);
        mi.highlighted = enabled;
        sub_items.push_back(std::move(mi));
    }
    LayoutSubmenu(item_idx);
}

void CtxMenuState::OpenNewFileSubmenu(int item_idx) {
    if (item_idx < 0 || item_idx >= static_cast<int>(items.size())) {
        ResetSubmenu();
        return;
    }
    if (sub_open && sub_parent_idx == item_idx) return;

    ResetSub2();
    sub_open = true;
    sub_parent_idx = item_idx;
    sub_hovered_item = -1;
    sub_items.clear();

    const auto& tpls = ops::GetCachedShellNewTemplates();
    sub_items.reserve(tpls.size() + 1);
    for (size_t i = 0; i < tpls.size(); ++i) {
        if (i == 3 && tpls.size() > 3) {
            sub_items.push_back({L"", L"", L"", CtxAction::None, true});
        }
        const auto& tpl = tpls[i];
        CtxMenuItem mi;
        mi.icon = L"📄";
        mi.label = tpl.label;
        mi.action = CtxAction::NewFromTemplate;
        mi.shell_cmd_id = static_cast<uint32_t>(i);
        if (tpl.icon_w > 0 && tpl.icon_h > 0 && !tpl.icon_bgra.empty()) {
            mi.ext_icon.width = static_cast<uint16_t>(tpl.icon_w);
            mi.ext_icon.height = static_cast<uint16_t>(tpl.icon_h);
            mi.ext_icon.bgra = tpl.icon_bgra;
        }
        sub_items.push_back(std::move(mi));
    }
    LayoutSubmenu(item_idx);
}

void CtxMenuState::OpenSortBySubmenu(int item_idx) {
    if (item_idx < 0 || item_idx >= static_cast<int>(items.size())) {
        ResetSubmenu();
        return;
    }
    if (sub_open && sub_parent_idx == item_idx) return;

    ResetSub2();
    sub_open = true;
    sub_parent_idx = item_idx;
    sub_hovered_item = -1;
    sub_items.clear();
    AppendSortAndScopeOptions(sub_items, current_sort_field, current_sort_asc,
                              current_is_recycle_bin, current_has_view_override);
    LayoutSubmenu(item_idx);
}

void CtxMenuState::OpenGroupBySubmenu(int item_idx) {
    if (item_idx < 0 || item_idx >= static_cast<int>(items.size())) {
        ResetSubmenu();
        return;
    }
    if (sub_open && sub_parent_idx == item_idx) return;

    ResetSub2();
    sub_open = true;
    sub_parent_idx = item_idx;
    sub_hovered_item = -1;
    sub_items.clear();

    auto add_opt = [&](int mode_val, const wchar_t* lbl, CtxAction act) {
        const bool sel = (current_group_by == mode_val);
        CtxMenuItem mi;
        mi.icon = sel ? L"✓" : L" ";
        mi.label = lbl;
        mi.action = act;
        mi.highlighted = sel;
        sub_items.push_back(std::move(mi));
    };
    add_opt(0, L"不分组（默认）", CtxAction::GroupByNone);
    sub_items.push_back({L"", L"", L"", CtxAction::None, true});
    add_opt(1, L"按修改日期", CtxAction::GroupByDate);
    add_opt(2, L"按文件类型", CtxAction::GroupByType);
    add_opt(3, L"按文件大小", CtxAction::GroupBySize);
    add_opt(4, L"按名称首字母（支持拼音）", CtxAction::GroupByInitial);

    if (current_group_by != 0) {
        sub_items.push_back({L"", L"", L"", CtxAction::None, true});
        sub_items.push_back({L"▾", L"展开全部分组", L"", CtxAction::ExpandAllGroups});
        sub_items.push_back({L"▸", L"折叠全部分组", L"", CtxAction::CollapseAllGroups});
    }

    LayoutSubmenu(item_idx);
}

void CtxMenuState::OpenSub2ForItem(int sub_idx) {
    if (sub_idx < 0 || sub_idx >= static_cast<int>(sub_items.size())) {
        ResetSub2();
        return;
    }
    const auto& it = sub_items[static_cast<size_t>(sub_idx)];
    if (!it.has_submenu || it.shell_ext_idx < 0 ||
        it.shell_ext_idx >= static_cast<int>(shell_ext_items.size())) {
        ResetSub2();
        return;
    }
    if (sub2_open && sub2_parent_idx == sub_idx) return;

    auto& ext = shell_ext_items[static_cast<size_t>(it.shell_ext_idx)];
    if (!ext.submenu_loaded && ext.menu_pos >= 0 && lazy_load_submenu) {
        ext.submenu_loaded = true;
        lazy_load_submenu(ext.menu_pos, ext.children);
    }
    if (ext.children.empty()) {
        ResetSub2();
        return;
    }

    sub2_open = true;
    sub2_parent_idx = sub_idx;
    sub2_hovered_item = -1;
    sub2_items.clear();
    sub2_items.reserve(ext.children.size());
    for (const auto& ch : ext.children) {
        if (ch.separator) {
            sub2_items.push_back({L"", L"", L"", CtxAction::None, true});
        } else {
            CtxMenuItem s2;
            s2.icon = L"›";
            s2.label = ch.label;
            s2.action = CtxAction::ShellExtCommand;
            s2.shell_cmd_id = ch.cmd_id;
            s2.ext_icon = ch.icon;
            sub2_items.push_back(std::move(s2));
        }
    }
    LayoutSub2(sub_idx);
}

void CtxMenuState::LayoutSubmenu(int parent_idx) {
    if (parent_idx < 0 || parent_idx >= static_cast<int>(item_rects.size())) return;
    const float w = 246.0f;
    const float pad = 8.0f;
    float h = pad * 2.0f;
    for (const auto& it : sub_items) h += it.separator ? 9.0f : 31.0f;

    const auto& pr = item_rects[static_cast<size_t>(parent_idx)];
    float sx = popup_rect.right - 2.0f;
    if (sx + w + 8.0f > last_win_w && popup_rect.left - w + 2.0f >= 8.0f) {
        sx = popup_rect.left - w + 2.0f;
    }
    sx = std::clamp(sx, 8.0f, std::max(8.0f, last_win_w - w - 8.0f));
    const float sy = std::clamp(pr.top - pad, 8.0f, std::max(8.0f, last_win_h - h - 8.0f));
    sub_popup_rect = {sx, sy, sx + w, sy + h};

    sub_item_rects.clear();
    sub_item_rects.reserve(sub_items.size());
    float cy = sy + pad;
    for (const auto& it : sub_items) {
        if (it.separator) {
            sub_item_rects.push_back({sx + pad, cy + 4.0f, sx + w - pad, cy + 5.0f});
            cy += 9.0f;
        } else {
            sub_item_rects.push_back({sx + 6.0f, cy, sx + w - 6.0f, cy + 30.0f});
            cy += 31.0f;
        }
    }
    SeedSubmenuAimAnchor(parent_idx);
}

void CtxMenuState::LayoutSub2(int parent_sub_idx) {
    if (parent_sub_idx < 0 || parent_sub_idx >= static_cast<int>(sub_item_rects.size())) return;
    const float w = 248.0f;
    const float pad = 8.0f;
    float h = pad * 2.0f;
    for (const auto& it : sub2_items) h += it.separator ? 9.0f : 31.0f;

    const auto& pr = sub_item_rects[static_cast<size_t>(parent_sub_idx)];
    float sx = sub_popup_rect.right - 2.0f;
    if (sx + w + 8.0f > last_win_w && sub_popup_rect.left - w + 2.0f >= 8.0f) {
        sx = sub_popup_rect.left - w + 2.0f;
    }
    sx = std::clamp(sx, 8.0f, std::max(8.0f, last_win_w - w - 8.0f));
    const float sy = std::clamp(pr.top - pad, 8.0f, std::max(8.0f, last_win_h - h - 8.0f));
    sub2_popup_rect = {sx, sy, sx + w, sy + h};

    sub2_item_rects.clear();
    sub2_item_rects.reserve(sub2_items.size());
    float cy = sy + pad;
    for (const auto& it : sub2_items) {
        if (it.separator) {
            sub2_item_rects.push_back({sx + pad, cy + 4.0f, sx + w - pad, cy + 5.0f});
            cy += 9.0f;
        } else {
            sub2_item_rects.push_back({sx + 6.0f, cy, sx + w - 6.0f, cy + 30.0f});
            cy += 31.0f;
        }
    }
    SeedSub2AimAnchor(parent_sub_idx);
}

void CtxMenuState::LayoutPopup(float x, float y, float win_w, float win_h) {
    last_win_w = win_w;
    last_win_h = win_h;
    last_hover_x = x;
    last_hover_y = y;
    const float w = 266.0f;
    const float pad = 8.0f;
    const float quick_h = quick_bar.empty() ? 0.0f : 44.0f;

    float h = pad * 2.0f + quick_h;
    for (const auto& it : items) {
        h += it.separator ? 9.0f : 31.0f;
    }

    const float px = std::clamp(x, 8.0f, std::max(8.0f, win_w - w - 8.0f));
    const float py = std::clamp(y, 8.0f, std::max(8.0f, win_h - h - 8.0f));
    popup_rect = {px, py, px + w, py + h};

    quick_rects.clear();
    float cy = py + pad;
    if (!quick_bar.empty()) {
        const float qw = (w - pad * 2.0f - 12.0f) / 4.0f;
        for (size_t i = 0; i < quick_bar.size(); ++i) {
            const float qx = px + pad + static_cast<float>(i) * (qw + 4.0f);
            quick_rects.push_back({qx, cy, qx + qw, cy + 34.0f});
        }
        cy += quick_h;
    }

    item_rects.clear();
    item_rects.reserve(items.size());
    for (const auto& it : items) {
        if (it.separator) {
            item_rects.push_back({px + pad, cy + 4.0f, px + w - pad, cy + 5.0f});
            cy += 9.0f;
        } else {
            item_rects.push_back({px + 6.0f, cy, px + w - 6.0f, cy + 30.0f});
            cy += 31.0f;
        }
    }
}

bool CtxMenuState::HasPendingAimSwitch() const noexcept {
    return open && ((sub_open && sub_aim_.holding) || (sub2_open && sub2_aim_.holding));
}

bool CtxMenuState::FlushExpiredAimSwitch(uint64_t now_ms) {
    if (!HasPendingAimSwitch()) return false;
    if (now_ms == 0) now_ms = GetTickCount64();
    if (now_ms == 0) now_ms = 1;

    const bool sub_expired = sub_open && sub_aim_.holding &&
        now_ms >= sub_aim_.last_progress_ms &&
        (now_ms - sub_aim_.last_progress_ms) >= kSubmenuAimHoldMs;
    const bool sub2_expired = sub2_open && sub2_aim_.holding &&
        now_ms >= sub2_aim_.last_progress_ms &&
        (now_ms - sub2_aim_.last_progress_ms) >= kSubmenuAimHoldMs;
    if (!sub_expired && !sub2_expired) return false;
    return UpdateHover(last_hover_x, last_hover_y, now_ms);
}

bool CtxMenuState::UpdateHover(float x, float y, uint64_t now_ms) {
    if (!open) return false;
    if (now_ms == 0) now_ms = GetTickCount64();
    if (now_ms == 0) now_ms = 1;
    last_hover_x = x;
    last_hover_y = y;

    // Level-2 submenu hit
    if (sub2_open && sub2_popup_rect.Contains(x, y)) {
        sub_aim_.ClearHold();
        sub2_aim_.ClearHold();
        const int s2 = FindMenuRowAtPoint(sub2_popup_rect, sub2_items, sub2_item_rects, x, y);
        if (s2 != sub2_hovered_item || sub_hovered_item != sub2_parent_idx ||
            hovered_item != sub_parent_idx || hovered_quick != -1) {
            hovered_quick = -1;
            hovered_item = sub_parent_idx;
            sub_hovered_item = sub2_parent_idx;
            sub2_hovered_item = s2;
            return true;
        }
        return false;
    }

    // Level-1 submenu hit
    if (sub_open && sub_popup_rect.Contains(x, y)) {
        sub_aim_.ClearHold();
        int shi = FindMenuRowAtPoint(sub_popup_rect, sub_items, sub_item_rects, x, y);
        const bool old_s2_open = sub2_open;
        const int old_s2_parent = sub2_parent_idx;
        const int old_s2_hov = sub2_hovered_item;

        if (sub2_open) {
            if (shi == sub2_parent_idx) {
                sub2_aim_.SetAnchor(x, y);
                sub2_hovered_item = -1;
            } else if (shi == -1) {
                // Non-interactive separator or card padding inside Level-1 submenu: never slam sub2 shut.
                sub2_aim_.ClearHold();
                sub2_hovered_item = -1;
                if (IsPointInSubmenuAimCone(sub_popup_rect, sub2_popup_rect, sub2_aim_, x, y)) {
                    shi = sub2_parent_idx;
                }
            } else if (EvaluateSubmenuAimHold(sub_popup_rect, sub2_popup_rect, sub2_aim_, x, y, now_ms)) {
                shi = sub2_parent_idx;
                sub2_hovered_item = -1;
            } else if (sub_items[static_cast<size_t>(shi)].has_submenu) {
                OpenSub2ForItem(shi);
            } else {
                ResetSub2();
            }
        } else if (shi >= 0 && sub_items[static_cast<size_t>(shi)].has_submenu) {
            OpenSub2ForItem(shi);
        }

        if (shi != sub_hovered_item || hovered_item != sub_parent_idx || hovered_quick != -1 ||
            sub2_open != old_s2_open || sub2_parent_idx != old_s2_parent || sub2_hovered_item != old_s2_hov) {
            hovered_quick = -1;
            hovered_item = sub_parent_idx;
            sub_hovered_item = shi;
            return true;
        }
        return false;
    }

    // Main popup / outside hit
    int hq = -1;
    if (popup_rect.Contains(x, y)) {
        for (int i = 0; i < static_cast<int>(quick_rects.size()); ++i) {
            if (quick_rects[static_cast<size_t>(i)].Contains(x, y)) {
                hq = i;
                break;
            }
        }
    }
    int hi = (hq == -1) ? FindMenuRowAtPoint(popup_rect, items, item_rects, x, y) : -1;

    const bool old_sub_open = sub_open;
    const int old_sub_parent = sub_parent_idx;
    const int old_sub_hov = sub_hovered_item;
    const bool old_s2_open = sub2_open;
    const int old_s2_hov = sub2_hovered_item;

    if (sub_open) {
        if (hi == sub_parent_idx) {
            sub_aim_.SetAnchor(x, y);
            sub_hovered_item = -1;
            sub2_hovered_item = -1;
        } else if (hi == -1 && hq == -1) {
            // Separator, card border margin, or diagonal outside air: keep open submenu alive.
            sub_aim_.ClearHold();
            sub_hovered_item = -1;
            sub2_hovered_item = -1;
            if (IsPointInSubmenuAimCone(popup_rect, sub_popup_rect, sub_aim_, x, y)) {
                hi = sub_parent_idx;
            }
        } else if (EvaluateSubmenuAimHold(popup_rect, sub_popup_rect, sub_aim_, x, y, now_ms)) {
            hq = -1;
            hi = sub_parent_idx;
            sub_hovered_item = -1;
            sub2_hovered_item = -1;
        } else if (hi >= 0 && ItemHasMainSubmenu(hi)) {
            OpenMainSubmenuForItem(hi);
        } else {
            ResetSubmenu();
        }
    } else if (hi >= 0 && ItemHasMainSubmenu(hi)) {
        OpenMainSubmenuForItem(hi);
    }

    if (hq != hovered_quick || hi != hovered_item ||
        sub_open != old_sub_open || sub_parent_idx != old_sub_parent || sub_hovered_item != old_sub_hov ||
        sub2_open != old_s2_open || sub2_hovered_item != old_s2_hov) {
        hovered_quick = hq;
        hovered_item = hi;
        return true;
    }
    return false;
}

CtxAction CtxMenuState::HitTestClick(float x, float y, uint32_t* out_shell_cmd_id) {
    if (out_shell_cmd_id) *out_shell_cmd_id = 0;
    if (!open) return CtxAction::None;

    if (sub2_open && sub2_popup_rect.Contains(x, y)) {
        const int s2 = FindMenuRowAtPoint(sub2_popup_rect, sub2_items, sub2_item_rects, x, y);
        if (s2 >= 0) {
            const auto& it = sub2_items[static_cast<size_t>(s2)];
            if (out_shell_cmd_id) *out_shell_cmd_id = it.shell_cmd_id;
            return it.action;
        }
        return CtxAction::None;
    }

    if (sub_open && sub_popup_rect.Contains(x, y)) {
        const int si = FindMenuRowAtPoint(sub_popup_rect, sub_items, sub_item_rects, x, y);
        if (si >= 0) {
            const auto& it = sub_items[static_cast<size_t>(si)];
            if (it.has_submenu) {
                OpenSub2ForItem(si);
                return CtxAction::None;
            }
            if (out_shell_cmd_id) *out_shell_cmd_id = it.shell_cmd_id;
            return it.action;
        }
        return CtxAction::None;
    }

    for (size_t i = 0; i < quick_rects.size(); ++i) {
        if (quick_rects[i].Contains(x, y)) return quick_bar[i].action;
    }
    const int mi = FindMenuRowAtPoint(popup_rect, items, item_rects, x, y);
    if (mi >= 0) {
        if (ItemHasMainSubmenu(mi)) {
            OpenMainSubmenuForItem(mi);
            return CtxAction::None;
        }
        const auto& it = items[static_cast<size_t>(mi)];
        if (out_shell_cmd_id) *out_shell_cmd_id = it.shell_cmd_id;
        return it.action;
    }
    return CtxAction::None;
}

void CtxMenuState::Render(ID2D1DeviceContext* dc, ui::DCompHost& host,
                          const core::ThemePalette& pal,
                          IDWriteTextFormat* fmt_body, IDWriteTextFormat* fmt_small,
                          IDWriteTextFormat* fmt_center) const {
    if (!open || !dc) return;

    const float menu_alpha = std::clamp(pal.sidebar_bg.a * 1.25f, 0.88f, 0.97f);
    auto br_bg = host.CreateBrush(pal.is_dark
        ? core::ColorRgba{0.11f, 0.12f, 0.16f, menu_alpha}
        : core::ColorRgba{0.97f, 0.98f, 1.00f, menu_alpha});
    auto br_accent = host.CreateBrush(pal.accent);
    auto br_shadow = host.CreateBrush({0.0f, 0.0f, 0.0f, pal.is_dark ? 0.34f : 0.14f});
    auto br_rim = host.CreateBrush(pal.is_dark
        ? core::ColorRgba{1.0f, 1.0f, 1.0f, 0.18f}
        : core::ColorRgba{1.0f, 1.0f, 1.0f, 0.85f});
    auto br_border = host.CreateBrush(pal.border);
    auto br_hover = host.CreateBrush(pal.card_hover);
    auto br_text = host.CreateBrush(pal.text_primary);
    auto br_muted = host.CreateBrush(pal.text_secondary);
    auto br_danger = host.CreateBrush(pal.danger);

    auto draw_card = [&](const ui::RectF& pr) {
        const ui::RectF sh{pr.left + 2.0f, pr.top + 4.0f, pr.right + 2.0f, pr.bottom + 5.0f};
        dc->FillRoundedRectangle(ToRounded(sh, 11.0f), br_shadow.Get());
        dc->FillRoundedRectangle(ToRounded(pr, 10.0f), br_bg.Get());
        dc->DrawRoundedRectangle(ToRounded(pr, 10.0f), br_border.Get(), 1.0f);
        dc->DrawLine(D2D1::Point2F(pr.left + 12.0f, pr.top + 0.5f),
                     D2D1::Point2F(pr.right - 12.0f, pr.top + 0.5f), br_rim.Get(), 1.0f);
    };

    auto draw_rows = [&](const std::vector<CtxMenuItem>& list, const std::vector<ui::RectF>& rects,
                         int hov_idx, bool show_shortcuts) {
        for (size_t i = 0; i < list.size() && i < rects.size(); ++i) {
            const auto& it = list[i];
            const auto& r = rects[i];
            if (it.separator) {
                dc->DrawLine(D2D1::Point2F(r.left + 4.0f, r.top),
                             D2D1::Point2F(r.right - 4.0f, r.top), br_border.Get(), 1.0f);
                continue;
            }
            if (static_cast<int>(i) == hov_idx) {
                dc->FillRoundedRectangle(ToRounded(r, 6.0f), br_hover.Get());
            } else if (it.highlighted) {
                auto br_asub = host.CreateBrush(pal.accent_subtle);
                dc->FillRoundedRectangle(ToRounded(r, 6.0f), br_asub.Get());
            }
            if (!DrawExtIconBitmap(dc, it.ext_icon, r.left + 8.0f, r.top, r.bottom)) {
                dc->DrawTextW(it.icon.c_str(), static_cast<UINT32>(it.icon.size()),
                              fmt_center, D2D1::RectF(r.left + 4.0f, r.top, r.left + 28.0f, r.bottom),
                              (it.icon == L"✓") ? br_accent.Get() : br_muted.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }
            const float right_pad = it.has_submenu ? 24.0f : (show_shortcuts ? 72.0f : 8.0f);
            ID2D1Brush* label_br = it.danger ? br_danger.Get()
                                 : (it.highlighted ? br_accent.Get()
                                 : ((it.action == CtxAction::None && !it.has_submenu) ? br_muted.Get() : br_text.Get()));
            dc->DrawTextW(it.label.c_str(), static_cast<UINT32>(it.label.size()),
                          fmt_body, D2D1::RectF(r.left + 30.0f, r.top, r.right - right_pad, r.bottom),
                          label_br, D2D1_DRAW_TEXT_OPTIONS_CLIP);
            if (it.has_submenu) {
                dc->DrawTextW(L"▸", 1, fmt_small,
                              D2D1::RectF(r.right - 22.0f, r.top, r.right - 6.0f, r.bottom),
                              br_muted.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
            } else if (show_shortcuts && !it.shortcut.empty()) {
                dc->DrawTextW(it.shortcut.c_str(), static_cast<UINT32>(it.shortcut.size()),
                              fmt_small, D2D1::RectF(r.right - 84.0f, r.top, r.right - 8.0f, r.bottom),
                              br_muted.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }
        }
    };

    // Main popup
    draw_card(popup_rect);
    for (size_t i = 0; i < quick_bar.size() && i < quick_rects.size(); ++i) {
        const auto& r = quick_rects[i];
        if (static_cast<int>(i) == hovered_quick) {
            dc->FillRoundedRectangle(ToRounded(r, 6.0f), br_hover.Get());
        }
        ID2D1Brush* txt_br = quick_bar[i].danger ? br_danger.Get() : br_text.Get();
        const std::wstring combined = quick_bar[i].icon + L" " + quick_bar[i].label;
        dc->DrawTextW(combined.c_str(), static_cast<UINT32>(combined.size()),
                      fmt_small, ToD2D(r), txt_br, D2D1_DRAW_TEXT_OPTIONS_CLIP);
    }
    if (!quick_bar.empty()) {
        const float sep_y = quick_rects[0].bottom + 5.0f;
        dc->DrawLine(D2D1::Point2F(popup_rect.left + 10.0f, sep_y),
                     D2D1::Point2F(popup_rect.right - 10.0f, sep_y), br_border.Get(), 1.0f);
    }
    draw_rows(items, item_rects, hovered_item, true);

    // Level-1 submenu ("第三方扩展 ▸")
    if (sub_open && !sub_items.empty()) {
        draw_card(sub_popup_rect);
        draw_rows(sub_items, sub_item_rects, sub_hovered_item, false);
    }

    // Level-2 submenu (e.g., "Bandizip ▸")
    if (sub2_open && !sub2_items.empty()) {
        draw_card(sub2_popup_rect);
        draw_rows(sub2_items, sub2_item_rects, sub2_hovered_item, false);
    }
}

} // namespace blink::app

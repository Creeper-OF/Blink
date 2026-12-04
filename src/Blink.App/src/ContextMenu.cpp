#include "ContextMenu.h"

#include <algorithm>

namespace blink::app {

namespace {

D2D1_RECT_F ToD2D(const ui::RectF& r) {
    return D2D1::RectF(r.left, r.top, r.right, r.bottom);
}

D2D1_ROUNDED_RECT ToRounded(const ui::RectF& r, float radius) {
    return D2D1::RoundedRect(ToD2D(r), radius, radius);
}

} // namespace

void CtxMenuState::OpenForItem(int pane_idx, float x, float y, float win_w, float win_h,
                               bool is_dir, bool is_archive) {
    open = true;
    for_items = true;
    target_pane = pane_idx;
    anchor_x = x;
    anchor_y = y;
    hovered_quick = -1;
    hovered_item = -1;
    ResetSubmenu();
    shell_ext_items.clear();

    quick_bar = {
        {L"✂", L"剪切", L"Ctrl+X", CtxAction::Cut, false, false},
        {L"❐", L"复制", L"Ctrl+C", CtxAction::Copy, false, false},
        {L"✎", L"重命名", L"F2", CtxAction::Rename, false, false},
        {L"✕", L"删除", L"Del", CtxAction::DeleteRecycle, false, true},
    };

    items.clear();
    items.push_back({L"▶", L"打开", L"Enter", CtxAction::Open});
    if (is_dir) {
        items.push_back({L"⊞", L"在新标签页中打开", L"", CtxAction::OpenInNewTab});
    }
    items.push_back({L"◧", L"快速预览", L"Space", CtxAction::QuickPreview});
    items.push_back({L"⌘", L"复制文件地址", L"", CtxAction::CopyPath});
    if (is_archive) {
        items.push_back({L"▤", L"解压到同名文件夹", L"", CtxAction::ExtractArchive});
    }
    items.push_back({L"", L"", L"", CtxAction::None, true});
    items.push_back({L"＋", L"新建文件夹", L"Ctrl+Shift+N", CtxAction::NewFolder});
    items.push_back({L"▤", L"新建文本文档", L"", CtxAction::NewTextFile});
    items.push_back({L"", L"", L"", CtxAction::None, true});
    items.push_back({L"⇄", is_dir ? L"共享此文件夹（局域网 / 穿透）" : L"生成临时下载直链", L"", CtxAction::ShareItem});
    items.push_back({L"ℹ", L"属性", L"Alt+Enter", CtxAction::Properties});
    items.push_back({L"⋯", L"显示更多选项（Win10 原生菜单）", L"", CtxAction::SystemMoreOptions});

    LayoutPopup(x, y, win_w, win_h);
}

void CtxMenuState::OpenForEmpty(int pane_idx, float x, float y, float win_w, float win_h) {
    open = true;
    for_items = false;
    target_pane = pane_idx;
    anchor_x = x;
    anchor_y = y;
    hovered_quick = -1;
    hovered_item = -1;
    ResetSubmenu();
    shell_ext_items.clear();
    quick_bar.clear();

    items = {
        {L"＋", L"新建文件夹", L"Ctrl+Shift+N", CtxAction::NewFolder},
        {L"▤", L"新建文本文档", L"", CtxAction::NewTextFile},
        {L"📋", L"粘贴", L"Ctrl+V", CtxAction::Paste},
        {L"", L"", L"", CtxAction::None, true},
        {L"↻", L"刷新", L"F5", CtxAction::Refresh},
        {L"↩", L"撤销", L"Ctrl+Z", CtxAction::Undo},
        {L"☰", L"切换视图模式", L"", CtxAction::ToggleView},
        {L"◫", L"切换左右分屏", L"F3", CtxAction::ToggleSplit},
        {L"", L"", L"", CtxAction::None, true},
        {L">_", L"在此处打开终端", L"", CtxAction::OpenTerminal},
        {L"⇄", L"共享此文件夹（局域网 / 穿透）", L"", CtxAction::ShareItem},
        {L"ℹ", L"目录属性", L"", CtxAction::Properties},
        {L"⋯", L"显示更多选项（Win10 原生菜单）", L"", CtxAction::SystemMoreOptions},
    };

    LayoutPopup(x, y, win_w, win_h);
}

void CtxMenuState::OpenForDrive(int drive_idx, float x, float y, float win_w, float win_h) {
    open = true;
    for_items = false;
    target_pane = drive_idx;
    anchor_x = x;
    anchor_y = y;
    hovered_quick = -1;
    hovered_item = -1;
    ResetSubmenu();
    shell_ext_items.clear();
    quick_bar.clear();

    items = {
        {L"▶", L"打开磁盘", L"", CtxAction::DriveOpen},
        {L"⇄", L"共享此磁盘（局域网 / 穿透）", L"", CtxAction::DriveShare},
        {L"", L"", L"", CtxAction::None, true},
        {L"ℹ", L"磁盘属性", L"", CtxAction::DriveProperties},
    };

    LayoutPopup(x, y, win_w, win_h);
}

void CtxMenuState::OpenForRemote(int remote_idx, float x, float y, float win_w, float win_h) {
    open = true;
    for_items = false;
    target_pane = remote_idx; // Reuse target_pane to store target remote index
    anchor_x = x;
    anchor_y = y;
    hovered_quick = -1;
    hovered_item = -1;
    ResetSubmenu();
    shell_ext_items.clear();
    quick_bar.clear();

    items = {
        {L"▶", L"连接 / 打开", L"", CtxAction::RemoteConnect, false, false},
        {L"✎", L"编辑连接设置", L"", CtxAction::RemoteEdit, false, false},
        {L"", L"", L"", CtxAction::None, true, false},
        {L"✕", L"删除此连接", L"", CtxAction::RemoteDelete, false, true},
    };

    LayoutPopup(x, y, win_w, win_h);
}

void CtxMenuState::OpenForRemoteItem(int pane_idx, float x, float y, float win_w, float win_h, bool is_dir) {
    open = true;
    for_items = true;
    target_pane = pane_idx;
    anchor_x = x;
    anchor_y = y;
    hovered_quick = -1;
    hovered_item = -1;
    ResetSubmenu();
    shell_ext_items.clear();

    // Unified Win11 top quick-action bar matching local disks (Cut/Copy/Rename/Delete)
    quick_bar = {
        {L"✂", L"剪切", L"Ctrl+X", CtxAction::Cut, false, false},
        {L"❐", L"复制", L"Ctrl+C", CtxAction::Copy, false, false},
        {L"✎", L"重命名", L"F2", CtxAction::Rename, false, false},
        {L"✕", L"删除", L"Del", CtxAction::DeleteRecycle, false, true},
    };

    items.clear();
    items.push_back({L"▶", is_dir ? L"打开" : L"打开 / 播放", L"Enter", CtxAction::Open});
    if (is_dir) {
        items.push_back({L"⊞", L"在新标签页中打开", L"", CtxAction::OpenInNewTab});
    }
    items.push_back({L"⌘", L"复制文件地址", L"", CtxAction::CopyPath});
    items.push_back({L"⬇", is_dir ? L"下载到本地文件夹..." : L"另存到本地...", L"", CtxAction::RemoteDownloadTo});
    items.push_back({L"", L"", L"", CtxAction::None, true});
    items.push_back({L"📋", L"粘贴", L"Ctrl+V", CtxAction::Paste});
    items.push_back({L"＋", L"新建文件夹", L"Ctrl+Shift+N", CtxAction::NewFolder});
    items.push_back({L"⬆", L"上传本地文件到此处...", L"", CtxAction::RemoteUploadFiles});
    items.push_back({L"", L"", L"", CtxAction::None, true});
    items.push_back({L"↻", L"刷新", L"F5", CtxAction::Refresh});
    items.push_back({L"☰", L"切换视图模式", L"", CtxAction::ToggleView});
    items.push_back({L"◫", L"切换左右分屏", L"F3", CtxAction::ToggleSplit});

    LayoutPopup(x, y, win_w, win_h);
}

void CtxMenuState::OpenForRemoteEmpty(int pane_idx, float x, float y, float win_w, float win_h) {
    open = true;
    for_items = false;
    target_pane = pane_idx;
    anchor_x = x;
    anchor_y = y;
    hovered_quick = -1;
    hovered_item = -1;
    ResetSubmenu();
    shell_ext_items.clear();
    quick_bar.clear();

    items = {
        {L"＋", L"新建文件夹", L"Ctrl+Shift+N", CtxAction::NewFolder},
        {L"📋", L"粘贴", L"Ctrl+V", CtxAction::Paste},
        {L"⬆", L"上传本地文件到此处...", L"", CtxAction::RemoteUploadFiles},
        {L"", L"", L"", CtxAction::None, true},
        {L"↻", L"刷新", L"F5", CtxAction::Refresh},
        {L"☰", L"切换视图模式", L"", CtxAction::ToggleView},
        {L"◫", L"切换左右分屏", L"F3", CtxAction::ToggleSplit},
    };

    LayoutPopup(x, y, win_w, win_h);
}

void CtxMenuState::OpenForViewDropdown(float x, float y, float win_w, float win_h, int view_mode, bool show_hidden) {
    open = true;
    for_items = false;
    target_pane = 0;
    anchor_x = x;
    anchor_y = y;
    hovered_quick = -1;
    hovered_item = -1;
    ResetSubmenu();
    shell_ext_items.clear();
    quick_bar.clear();

    items = {
        {view_mode == 0 ? L"✓" : L" ", L"详细信息", L"", CtxAction::ViewDetails},
        {view_mode == 1 ? L"✓" : L" ", L"网格 / 缩略图", L"", CtxAction::ViewGrid},
        {view_mode == 2 ? L"✓" : L" ", L"紧凑列表", L"", CtxAction::ViewCompact},
        {L"", L"", L"", CtxAction::None, true},
        {show_hidden ? L"✓" : L" ", L"显示隐藏文件", L"", CtxAction::ToggleHiddenFiles},
    };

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
    shell_ext_items.clear();
    quick_bar.clear();

    const bool stay_tray = (close_action == 2);
    items = {
        {L"⚙", L"Blink 设置中心…", L"", CtxAction::PrefSettingsCenter},
        {L"◐", L"外观与个性化设置…", L"", CtxAction::PrefAppearance},
        {L"⇄", L"Blink 共享中心…", L"", CtxAction::PrefShareCenter},
        {L"⚡", L"重建全盘索引…", L"", CtxAction::PrefRebuildIndex},
        {L"", L"", L"", CtxAction::None, true},
        {is_default_fm ? L"✓" : L" ", L"设为默认文件管理器", L"", CtxAction::PrefToggleDefaultFm},
        {stay_tray ? L"✓" : L" ", L"关闭时后台常驻托盘", L"", CtxAction::PrefToggleCloseTray},
        {L"", L"", L"", CtxAction::None, true},
        {L"✕", L"退出 Blink", L"", CtxAction::PrefExitApp, false, true},
    };

    LayoutPopup(x, y, win_w, win_h);
}

void CtxMenuState::ResetSubmenu() noexcept {
    sub_open = false;
    sub_parent_idx = -1;
    sub_items.clear();
    sub_item_rects.clear();
    sub_hovered_item = -1;
}

void CtxMenuState::OpenSubmenuForItem(int item_idx) {
    if (item_idx < 0 || item_idx >= static_cast<int>(items.size())) {
        ResetSubmenu();
        return;
    }
    const auto& it = items[static_cast<size_t>(item_idx)];
    if (!it.has_submenu || it.shell_ext_idx < 0 ||
        it.shell_ext_idx >= static_cast<int>(shell_ext_items.size())) {
        ResetSubmenu();
        return;
    }
    if (sub_open && sub_parent_idx == item_idx) return;

    auto& ext = shell_ext_items[static_cast<size_t>(it.shell_ext_idx)];
    if (!ext.submenu_loaded && ext.menu_pos >= 0 && lazy_load_submenu) {
        ext.submenu_loaded = true;
        lazy_load_submenu(ext.menu_pos, ext.children);
    }
    if (ext.children.empty()) {
        ResetSubmenu();
        return;
    }

    sub_open = true;
    sub_parent_idx = item_idx;
    sub_hovered_item = -1;
    sub_items.clear();
    sub_items.reserve(ext.children.size());
    for (const auto& ch : ext.children) {
        if (ch.separator) {
            sub_items.push_back({L"", L"", L"", CtxAction::None, true});
        } else {
            CtxMenuItem sub;
            sub.icon = L"›";
            sub.label = ch.label;
            sub.action = CtxAction::ShellExtCommand;
            sub.shell_cmd_id = ch.cmd_id;
            sub.ext_icon = ch.icon;
            sub_items.push_back(std::move(sub));
        }
    }
    LayoutSubmenu(item_idx);
}

void CtxMenuState::LayoutSubmenu(int parent_idx) {
    if (parent_idx < 0 || parent_idx >= static_cast<int>(item_rects.size())) return;
    const float w = 248.0f;
    const float pad = 8.0f;
    float h = pad * 2.0f;
    for (const auto& it : sub_items) {
        h += it.separator ? 9.0f : 31.0f;
    }
    const auto& pr = item_rects[static_cast<size_t>(parent_idx)];
    // Overlap by 2 DIP so there is ZERO uncovered gap between main menu and submenu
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
}

bool CtxMenuState::InjectShellExtItems(uint64_t gen, std::vector<ShellExtItem> ext_items,
                                       float win_w, float win_h) {
    if (!open || gen != menu_gen || ext_items.empty()) return false;
    shell_ext_items = std::move(ext_items);

    size_t insert_pos = items.size();
    for (size_t i = 0; i < items.size(); ++i) {
        if (items[i].action == CtxAction::SystemMoreOptions) {
            insert_pos = i;
            break;
        }
    }

    std::vector<CtxMenuItem> injected;
    injected.reserve(shell_ext_items.size() + 1);
    if (insert_pos > 0 && !items[insert_pos - 1].separator) {
        injected.push_back({L"", L"", L"", CtxAction::None, true});
    }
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
        injected.push_back(std::move(mi));
    }
    if (insert_pos < items.size() && !items[insert_pos].separator) {
        injected.push_back({L"", L"", L"", CtxAction::None, true});
    }

    items.insert(items.begin() + static_cast<ptrdiff_t>(insert_pos),
                 std::make_move_iterator(injected.begin()),
                 std::make_move_iterator(injected.end()));
    ResetSubmenu();
    LayoutPopup(anchor_x, anchor_y, win_w, win_h);
    return true;
}

void CtxMenuState::LayoutPopup(float x, float y, float win_w, float win_h) {
    last_win_w = win_w;
    last_win_h = win_h;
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

bool CtxMenuState::UpdateHover(float x, float y) {
    if (!open) return false;
    const float dx = x - last_hover_x;
    const float dy_move = y - last_hover_y;
    last_hover_x = x;
    last_hover_y = y;

    if (sub_open && sub_popup_rect.Contains(x, y)) {
            int shi = -1;
        for (int i = 0; i < static_cast<int>(sub_item_rects.size()); ++i) {
            if (!sub_items[static_cast<size_t>(i)].separator &&
                sub_item_rects[static_cast<size_t>(i)].Contains(x, y)) {
                shi = i;
                break;
            }
        }
        if (shi != sub_hovered_item || hovered_item != sub_parent_idx || hovered_quick != -1) {
            hovered_quick = -1;
            hovered_item = sub_parent_idx;
            sub_hovered_item = shi;
            return true;
        }
        return false;
    }

    int hq = -1;
    int hi = -1;
    for (int i = 0; i < static_cast<int>(quick_rects.size()); ++i) {
        if (quick_rects[static_cast<size_t>(i)].Contains(x, y)) {
            hq = i;
            break;
        }
    }
    if (hq == -1) {
        for (int i = 0; i < static_cast<int>(item_rects.size()); ++i) {
            if (!items[static_cast<size_t>(i)].separator &&
                item_rects[static_cast<size_t>(i)].Contains(x, y)) {
                hi = i;
                break;
            }
        }
    }

    const float dy = dy_move;
    const bool old_sub_open = sub_open;
    const int old_sub_parent = sub_parent_idx;
    const int old_sub_hov = sub_hovered_item;

    if (sub_open) {
        const bool sub_on_right = (sub_popup_rect.left >= popup_rect.left);
        const bool moving_horizontally_toward_sub = sub_on_right
            ? (dx > 1.0f && dx > std::abs(dy) * 0.75f)
            : (dx < -1.0f && -dx > std::abs(dy) * 0.75f);
        const bool in_sub_y_span = (y >= sub_popup_rect.top - 4.0f && y <= sub_popup_rect.bottom + 4.0f);

        if (hi == sub_parent_idx) {
            sub_anchor_x = x;
            sub_anchor_y = y;
        } else if (moving_horizontally_toward_sub && in_sub_y_span) {
            // User is sliding horizontally/diagonally into the submenu: preserve submenu
            if (hi >= 0) hi = sub_parent_idx;
        } else if (hi >= 0 && items[static_cast<size_t>(hi)].has_submenu) {
            OpenSubmenuForItem(hi);
            sub_anchor_x = x;
            sub_anchor_y = y;
        } else if (popup_rect.Contains(x, y)) {
            // Immediate 0ms switch when moving vertically to any other main-menu item
            ResetSubmenu();
        } else if (sub_hovered_item != -1) {
            sub_hovered_item = -1;
        }
    } else if (hi >= 0 && items[static_cast<size_t>(hi)].has_submenu) {
        OpenSubmenuForItem(hi);
        sub_anchor_x = x;
        sub_anchor_y = y;
    }

    if (hq != hovered_quick || hi != hovered_item ||
        sub_open != old_sub_open || sub_parent_idx != old_sub_parent || sub_hovered_item != old_sub_hov) {
        hovered_quick = hq;
        hovered_item = hi;
        return true;
    }
    return false;
}

CtxAction CtxMenuState::HitTestClick(float x, float y, uint32_t* out_shell_cmd_id) {
    if (out_shell_cmd_id) *out_shell_cmd_id = 0;
    if (!open) return CtxAction::None;
    if (sub_open && sub_popup_rect.Contains(x, y)) {
        for (size_t i = 0; i < sub_item_rects.size(); ++i) {
            if (!sub_items[i].separator && sub_item_rects[i].Contains(x, y)) {
                if (out_shell_cmd_id) *out_shell_cmd_id = sub_items[i].shell_cmd_id;
                return sub_items[i].action;
            }
        }
        return CtxAction::None;
    }
    for (size_t i = 0; i < quick_rects.size(); ++i) {
        if (quick_rects[i].Contains(x, y)) return quick_bar[i].action;
    }
    for (size_t i = 0; i < item_rects.size(); ++i) {
        if (!items[i].separator && item_rects[i].Contains(x, y)) {
            if (items[i].has_submenu) {
                OpenSubmenuForItem(static_cast<int>(i));
                return CtxAction::None;
            }
            if (out_shell_cmd_id) *out_shell_cmd_id = items[i].shell_cmd_id;
            return items[i].action;
        }
    }
    return CtxAction::None;
}

void CtxMenuState::Render(ID2D1DeviceContext* dc, ui::DCompHost& host,
                          const core::ThemePalette& pal,
                          IDWriteTextFormat* fmt_body, IDWriteTextFormat* fmt_small,
                          IDWriteTextFormat* fmt_center) const {
    if (!open || !dc) return;

    // Sync popup opacity dynamically with the user's Appearance glass/opacity/solid settings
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

    // Soft floating drop shadow + crisp Win11 rounded menu card + top specular highlight
    const ui::RectF sh{popup_rect.left + 2.0f, popup_rect.top + 4.0f,
                       popup_rect.right + 2.0f, popup_rect.bottom + 5.0f};
    dc->FillRoundedRectangle(ToRounded(sh, 11.0f), br_shadow.Get());
    dc->FillRoundedRectangle(ToRounded(popup_rect, 10.0f), br_bg.Get());
    dc->DrawRoundedRectangle(ToRounded(popup_rect, 10.0f), br_border.Get(), 1.0f);
    dc->DrawLine(D2D1::Point2F(popup_rect.left + 12.0f, popup_rect.top + 0.5f),
                 D2D1::Point2F(popup_rect.right - 12.0f, popup_rect.top + 0.5f), br_rim.Get(), 1.0f);

    // Top Win11 quick-action icon row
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

    for (size_t i = 0; i < items.size() && i < item_rects.size(); ++i) {
        const auto& it = items[i];
        const auto& r = item_rects[i];
        if (it.separator) {
            dc->DrawLine(D2D1::Point2F(r.left + 4.0f, r.top),
                         D2D1::Point2F(r.right - 4.0f, r.top), br_border.Get(), 1.0f);
            continue;
        }
        if (static_cast<int>(i) == hovered_item) {
            dc->FillRoundedRectangle(ToRounded(r, 6.0f), br_hover.Get());
        }
        bool drew_bmp = false;
        if (!it.ext_icon.empty()) {
            ui::ComPtr<ID2D1Bitmap> bmp;
            const D2D1_BITMAP_PROPERTIES bp = D2D1::BitmapProperties(
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
            if (SUCCEEDED(dc->CreateBitmap(D2D1::SizeU(it.ext_icon.width, it.ext_icon.height),
                                           it.ext_icon.bgra.data(),
                                           static_cast<UINT32>(it.ext_icon.width) * 4u,
                                           &bp, &bmp)) && bmp) {
                const float cy_ic = (r.top + r.bottom) * 0.5f;
                const D2D1_RECT_F ir{r.left + 8.0f, cy_ic - 8.0f, r.left + 24.0f, cy_ic + 8.0f};
                dc->DrawBitmap(bmp.Get(), ir, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                drew_bmp = true;
            }
        }
        if (!drew_bmp) {
            dc->DrawTextW(it.icon.c_str(), static_cast<UINT32>(it.icon.size()),
                          fmt_center, D2D1::RectF(r.left + 4.0f, r.top, r.left + 28.0f, r.bottom),
                          (it.icon == L"✓") ? br_accent.Get() : br_muted.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
        dc->DrawTextW(it.label.c_str(), static_cast<UINT32>(it.label.size()),
                      fmt_body, D2D1::RectF(r.left + 30.0f, r.top, r.right - 72.0f, r.bottom),
                      it.danger ? br_danger.Get() : br_text.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
        if (it.has_submenu) {
            dc->DrawTextW(L"▸", 1, fmt_small,
                          D2D1::RectF(r.right - 22.0f, r.top, r.right - 6.0f, r.bottom),
                          br_muted.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
        } else if (!it.shortcut.empty()) {
            dc->DrawTextW(it.shortcut.c_str(), static_cast<UINT32>(it.shortcut.size()),
                          fmt_small, D2D1::RectF(r.right - 84.0f, r.top, r.right - 8.0f, r.bottom),
                          br_muted.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
    }

    if (sub_open && !sub_items.empty()) {
        const ui::RectF ssh{sub_popup_rect.left + 2.0f, sub_popup_rect.top + 4.0f,
                            sub_popup_rect.right + 2.0f, sub_popup_rect.bottom + 5.0f};
        dc->FillRoundedRectangle(ToRounded(ssh, 11.0f), br_shadow.Get());
        dc->FillRoundedRectangle(ToRounded(sub_popup_rect, 10.0f), br_bg.Get());
        dc->DrawRoundedRectangle(ToRounded(sub_popup_rect, 10.0f), br_border.Get(), 1.0f);
        dc->DrawLine(D2D1::Point2F(sub_popup_rect.left + 12.0f, sub_popup_rect.top + 0.5f),
                     D2D1::Point2F(sub_popup_rect.right - 12.0f, sub_popup_rect.top + 0.5f), br_rim.Get(), 1.0f);

        for (size_t i = 0; i < sub_items.size() && i < sub_item_rects.size(); ++i) {
            const auto& it = sub_items[i];
            const auto& r = sub_item_rects[i];
            if (it.separator) {
                dc->DrawLine(D2D1::Point2F(r.left + 4.0f, r.top),
                             D2D1::Point2F(r.right - 4.0f, r.top), br_border.Get(), 1.0f);
                continue;
            }
            if (static_cast<int>(i) == sub_hovered_item) {
                dc->FillRoundedRectangle(ToRounded(r, 6.0f), br_hover.Get());
            }
            bool drew_sub_bmp = false;
            if (!it.ext_icon.empty()) {
                ui::ComPtr<ID2D1Bitmap> bmp;
                const D2D1_BITMAP_PROPERTIES bp = D2D1::BitmapProperties(
                    D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
                if (SUCCEEDED(dc->CreateBitmap(D2D1::SizeU(it.ext_icon.width, it.ext_icon.height),
                                               it.ext_icon.bgra.data(),
                                               static_cast<UINT32>(it.ext_icon.width) * 4u,
                                               &bp, &bmp)) && bmp) {
                    const float cy_ic = (r.top + r.bottom) * 0.5f;
                    const D2D1_RECT_F ir{r.left + 7.0f, cy_ic - 8.0f, r.left + 23.0f, cy_ic + 8.0f};
                    dc->DrawBitmap(bmp.Get(), ir, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                    drew_sub_bmp = true;
                }
            }
            if (!drew_sub_bmp) {
                dc->DrawTextW(it.icon.c_str(), static_cast<UINT32>(it.icon.size()),
                              fmt_center, D2D1::RectF(r.left + 4.0f, r.top, r.left + 26.0f, r.bottom),
                              br_muted.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }
            dc->DrawTextW(it.label.c_str(), static_cast<UINT32>(it.label.size()),
                          fmt_body, D2D1::RectF(r.left + 28.0f, r.top, r.right - 8.0f, r.bottom),
                          br_text.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
    }
}

} // namespace blink::app

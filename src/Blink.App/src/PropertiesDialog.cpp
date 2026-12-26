#include "PropertiesDialog.h"
#include "Blink/Remote/RemoteClient.h"
#include "Blink/UI/GlassTextInput.h"
#include "Blink/Core/FileBrowser.h"
#include "Blink/UI/DCompHost.h"
#include "Blink/UI/IconPainter.h"
#include <commdlg.h>

#include <shellapi.h>
#include <windowsx.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace blink::app {

namespace {

constexpr UINT kMsgSizeReady = WM_APP + 61;

enum class PropHitKind : uint8_t {
    None = 0,
    CaptionClose,
    ToggleAttrRo,
    ToggleAttrHidden,
    PickFolderIcon,
    ResetFolderIcon,
    ToggleShare,
    ToggleShareRo,
    FieldAlias,
    GenTempLink,
    RevokeTempLink,
    CopyLan,
    CopyPub,
    OpenMgr,
    SysProps,
    BtnOk,
    BtnCancel
};

struct PropHit {
    D2D1_RECT_F r{};
    PropHitKind kind = PropHitKind::None;
};

struct PropsDlgState {
    std::wstring path, display_location, name, type_str, size_text, created_str, modified_str, toast, alias_str;
    bool is_dir = false, is_drive = false;
    core::ThemeConfig theme;
    core::ThemePalette pal;
    DWORD orig_attr = 0;
    bool attr_ro = false, attr_hidden = false;
    bool folder_shared = false, folder_ro = true;
    bool editing_alias = false;
    remote::ShareConfig* share_cfg = nullptr;
    bool share_dirty = false, done = false;
    std::function<void()> on_sys_props, on_open_mgr;
    std::atomic<bool> cancel_scan{false};
    std::thread scan_thread;

    HWND hwnd = nullptr, edit_hwnd = nullptr;
    WNDPROC orig_edit_proc = nullptr;
    ui::GlassEditDragState edit_drag;
    int hover_idx = -1;
    std::vector<PropHit> hits;
    ui::DCompHost host;
    ui::ComPtr<IDWriteTextFormat> f_title, f_h2, f_body, f_small, f_center;
};

void CopyClip(HWND owner, const std::wstring& text) {
    if (text.empty()) return;
    if (OpenClipboard(owner)) {
        EmptyClipboard();
        const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
        if (HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, bytes)) {
            if (void* p = GlobalLock(h)) {
                std::memcpy(p, text.c_str(), bytes);
                GlobalUnlock(h);
                if (!SetClipboardData(CF_UNICODETEXT, h)) GlobalFree(h);
            } else GlobalFree(h);
        }
        CloseClipboard();
    }
}

std::wstring FormatFullFileTime(const FILETIME& ft) {
    FILETIME lft{};
    SYSTEMTIME st{};
    if (!FileTimeToLocalFileTime(&ft, &lft) || !FileTimeToSystemTime(&lft, &st)) return L"—";
    wchar_t buf[64]{};
    swprintf_s(buf, L"%04u-%02u-%02u %02u:%02u:%02u",
               st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    return buf;
}

int FindShareIndex(const remote::ShareConfig& cfg, const std::wstring& path) {
    for (int i = 0; i < static_cast<int>(cfg.shares.size()); ++i) {
        if (_wcsicmp(cfg.shares[static_cast<size_t>(i)].local_path.c_str(), path.c_str()) == 0) return i;
    }
    return -1;
}

int FindTempLinkIndex(const remote::ShareConfig& cfg, const std::wstring& path) {
    for (int i = 0; i < static_cast<int>(cfg.temp_links.size()); ++i) {
        if (_wcsicmp(cfg.temp_links[static_cast<size_t>(i)].local_path.c_str(), path.c_str()) == 0) return i;
    }
    return -1;
}

void SyncAliasFromEdit(PropsDlgState* st) {
    if (!st || !st->edit_hwnd || !st->editing_alias) return;
    wchar_t buf[256]{};
    GetWindowTextW(st->edit_hwnd, buf, 256);
    st->alias_str = buf;
}

void CommitAliasEdit(PropsDlgState* st) {
    if (!st || !st->editing_alias) return;
    SyncAliasFromEdit(st);
    st->editing_alias = false;
    if (st->edit_hwnd) ShowWindow(st->edit_hwnd, SW_HIDE);
    if (st->hwnd) SetFocus(st->hwnd);
}

void BeginAliasEdit(PropsDlgState* st) {
    if (!st || !st->edit_hwnd || st->editing_alias) return;
    st->editing_alias = true;
    SetWindowTextW(st->edit_hwnd, st->alias_str.c_str());
    MoveWindow(st->edit_hwnd, -2000, -2000, 200, 24, FALSE);
    ShowWindow(st->edit_hwnd, SW_SHOW);
    SetFocus(st->edit_hwnd);
    const int len = static_cast<int>(st->alias_str.size());
    SendMessageW(st->edit_hwnd, EM_SETSEL, len, len);
}

void CommitFolderShareState(PropsDlgState* st) {
    if (!st || !st->share_cfg || (!st->is_dir && !st->is_drive)) return;
    const std::wstring alias = remote::SanitizeShareAlias(st->alias_str.empty() ? st->path : st->alias_str);
    const int idx = FindShareIndex(*st->share_cfg, st->path);
    if (st->folder_shared) {
        if (idx >= 0) {
            st->share_cfg->shares[static_cast<size_t>(idx)].alias = alias;
            st->share_cfg->shares[static_cast<size_t>(idx)].read_only = st->folder_ro;
            st->share_cfg->shares[static_cast<size_t>(idx)].enabled = true;
        } else {
            st->share_cfg->shares.push_back({alias, st->path, st->folder_ro, true});
        }
        st->share_cfg->enabled = true;
        st->share_dirty = true;
    } else if (idx >= 0) {
        st->share_cfg->shares.erase(st->share_cfg->shares.begin() + idx);
        st->share_dirty = true;
    }
}

void RenderPropsDlg(PropsDlgState* st) {
    if (!st) return;
    ID2D1DeviceContext* dc = st->host.BeginDraw();
    if (!dc) return;

    const float W = st->host.WidthDip();
    const float H = st->host.HeightDip();
    const auto& p = st->pal;

    dc->Clear(D2D1::ColorF(p.window_tint.r, p.window_tint.g, p.window_tint.b, p.window_tint.a));

    auto b_card = st->host.CreateBrush(p.card_bg);
    auto b_hov = st->host.CreateBrush(p.card_hover);
    auto b_in = st->host.CreateBrush(p.is_dark ? core::ColorRgba{0.05f, 0.06f, 0.09f, 0.58f}
                                               : core::ColorRgba{1.0f, 1.0f, 1.0f, 0.78f});
    auto b_bdr = st->host.CreateBrush(p.border);
    auto b_rim = st->host.CreateBrush(p.is_dark ? core::ColorRgba{1.0f, 1.0f, 1.0f, 0.12f}
                                                : core::ColorRgba{1.0f, 1.0f, 1.0f, 0.82f});
    auto b_txt = st->host.CreateBrush(p.text_primary);
    auto b_mut = st->host.CreateBrush(p.text_secondary);
    auto b_acc = st->host.CreateBrush(p.accent);
    auto b_asub = st->host.CreateBrush(p.accent_subtle);
    auto b_red = st->host.CreateBrush(p.danger);
    auto b_wht = st->host.CreateBrush({1.0f, 1.0f, 1.0f, 1.0f});

    st->hits.clear();
    auto hit = [&](D2D1_RECT_F r, PropHitKind k) -> bool {
        const int idx = static_cast<int>(st->hits.size());
        st->hits.push_back({r, k});
        return idx == st->hover_idx;
    };
    auto txt = [&](const std::wstring& s, D2D1_RECT_F r, IDWriteTextFormat* f, ID2D1Brush* b) {
        dc->DrawTextW(s.c_str(), static_cast<UINT32>(s.size()), f, r, b, D2D1_DRAW_TEXT_OPTIONS_CLIP);
    };
    auto glass_card = [&](D2D1_RECT_F r) {
        dc->FillRoundedRectangle(D2D1::RoundedRect(r, 10, 10), b_card.Get());
        dc->DrawRoundedRectangle(D2D1::RoundedRect(r, 10, 10), b_bdr.Get(), 1.0f);
        dc->DrawLine(D2D1::Point2F(r.left + 10, r.top + 0.5f), D2D1::Point2F(r.right - 10, r.top + 0.5f), b_rim.Get(), 1.0f);
    };
    auto pill = [&](D2D1_RECT_F r, const std::wstring& lbl, PropHitKind k, bool primary, bool active = false, bool danger = false) {
        const bool h = hit(r, k);
        ID2D1Brush* fill = primary ? b_acc.Get() : (active ? b_asub.Get() : (h ? b_hov.Get() : b_card.Get()));
        dc->FillRoundedRectangle(D2D1::RoundedRect(r, 7, 7), fill);
        if (!primary) dc->DrawRoundedRectangle(D2D1::RoundedRect(r, 7, 7), active ? b_acc.Get() : (danger && h ? b_red.Get() : b_bdr.Get()), 1.0f);
        txt(lbl, r, st->f_center.Get(), primary ? b_wht.Get() : (active ? b_acc.Get() : (danger ? b_red.Get() : b_txt.Get())));
    };
    auto toggle = [&](float x, float y, bool on, PropHitKind k) {
        D2D1_RECT_F tr{x, y, x + 40.0f, y + 22.0f};
        hit(tr, k);
        dc->FillRoundedRectangle(D2D1::RoundedRect(tr, 11, 11), on ? b_acc.Get() : b_bdr.Get());
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(on ? x + 29.0f : x + 11.0f, y + 11.0f), 8, 8), b_wht.Get());
    };

    const float pad = 18.0f;
    const float cw = W - pad * 2.0f;

    // Frameless Title Bar
    txt(st->name + L" — 属性", D2D1::RectF(pad, 10, W - 54, 38), st->f_title.Get(), b_txt.Get());
    const D2D1_RECT_F close_r{W - 44.0f, 8.0f, W - 10.0f, 36.0f};
    const bool hov_close = hit(close_r, PropHitKind::CaptionClose);
    if (hov_close) dc->FillRoundedRectangle(D2D1::RoundedRect(close_r, 6, 6), b_red.Get());
    txt(L"✕", close_r, st->f_center.Get(), hov_close ? b_wht.Get() : b_mut.Get());

    // 1. General Metadata Glass Card
    const D2D1_RECT_F gcard{pad, 46, pad + cw, 236};
    glass_card(gcard);
    auto row = [&](float y, const wchar_t* k, const std::wstring& v) {
        txt(k, D2D1::RectF(gcard.left + 16, y, gcard.left + 84, y + 22), st->f_small.Get(), b_mut.Get());
        txt(v, D2D1::RectF(gcard.left + 88, y, gcard.right - 16, y + 22), st->f_body.Get(), b_txt.Get());
    };
    row(60, L"类型", st->type_str);
    row(88, L"位置", st->display_location.empty() ? st->path : st->display_location);
    row(116, L"大小", st->size_text);
    row(144, L"创建时间", st->created_str + L"   ·   修改：" + st->modified_str);

    if (!st->is_drive) {
        txt(L"属性", D2D1::RectF(gcard.left + 16, 184, gcard.left + 84, 212), st->f_small.Get(), b_mut.Get());
        pill({gcard.left + 88, 184, gcard.left + 158, 212}, st->attr_ro ? L"✓ 只读" : L"只读", PropHitKind::ToggleAttrRo, false, st->attr_ro);
        pill({gcard.left + 168, 184, gcard.left + 238, 212}, st->attr_hidden ? L"✓ 隐藏" : L"隐藏", PropHitKind::ToggleAttrHidden, false, st->attr_hidden);
        if (st->is_dir) {
            const bool has_ini = !ui::GetFolderDesktopIniIconPath(st->path).empty();
            pill({gcard.right - (has_ini ? 198.0f : 112.0f), 184, gcard.right - (has_ini ? 96.0f : 14.0f), 212},
                 L"更换图标…", PropHitKind::PickFolderIcon, false, has_ini);
            if (has_ini) {
                pill({gcard.right - 88.0f, 184, gcard.right - 14.0f, 212},
                     L"恢复默认", PropHitKind::ResetFolderIcon, false, false, true);
            }
        }
    }

    // 2. Integrated Blink Sharing Glass Card
    const D2D1_RECT_F scard{pad, 248, pad + cw, 404};
    glass_card(scard);
    txt(L"Blink 文件共享（局域网 / 内网穿透）", D2D1::RectF(scard.left + 16, scard.top + 12, scard.right - 130, scard.top + 36), st->f_h2.Get(), b_txt.Get());
    pill({scard.right - 122, scard.top + 10, scard.right - 14, scard.top + 36}, L"共享中心…", PropHitKind::OpenMgr, false);

    if (st->is_dir || st->is_drive) {
        txt(L"加入集中共享列表", D2D1::RectF(scard.left + 16, scard.top + 44, scard.left + 180, scard.top + 68), st->f_body.Get(), b_txt.Get());
        toggle(scard.left + 150, scard.top + 45, st->folder_shared, PropHitKind::ToggleShare);
        if (st->folder_shared) {
            pill({scard.left + 206, scard.top + 43, scard.left + 296, scard.top + 69},
                 st->folder_ro ? L"只读共享" : L"读写共享", PropHitKind::ToggleShareRo, false, !st->folder_ro);
            txt(L"共享别名", D2D1::RectF(scard.left + 16, 322, scard.left + 90, 348), st->f_small.Get(), b_mut.Get());
            const D2D1_RECT_F air{102, 318, 334, 352};
            const bool ahov = hit(air, PropHitKind::FieldAlias);
            dc->FillRoundedRectangle(D2D1::RoundedRect(air, 7, 7), ahov && !st->editing_alias ? b_hov.Get() : b_in.Get());
            dc->DrawRoundedRectangle(D2D1::RoundedRect(air, 7, 7), st->editing_alias ? b_acc.Get() : b_bdr.Get(), st->editing_alias ? 1.5f : 1.0f);
            float sx = 0.0f;
            ui::DrawGlassEditField(dc, st->host.DWrite(), st->f_body.Get(), air, st->alias_str, L"输入共享别名",
                                   st->editing_alias, false, st->edit_hwnd, b_txt.Get(), b_mut.Get(), b_acc.Get(), b_asub.Get(), &sx);
            if (st->editing_alias) {
                st->edit_drag.active_rect = air;
                st->edit_drag.active_scroll_x = sx;
                st->edit_drag.active_mask = false;
            }
            pill({344, 320, 418, 350}, L"局域网", PropHitKind::CopyLan, false);
            pill({426, 320, scard.right - 14, 350}, L"公网", PropHitKind::CopyPub, false);
        }
    } else {
        const bool has_tl = (FindTempLinkIndex(*st->share_cfg, st->path) >= 0);
        pill({scard.left + 16, scard.top + 48, scard.left + 188, scard.top + 78},
             has_tl ? L"已生成临时直链" : L"生成浏览器临时下载直链", PropHitKind::GenTempLink, !has_tl, has_tl);
        if (has_tl) {
            pill({scard.left + 198, scard.top + 48, scard.left + 292, scard.top + 78}, L"复制局域网", PropHitKind::CopyLan, false);
            pill({scard.left + 300, scard.top + 48, scard.left + 388, scard.top + 78}, L"复制公网", PropHitKind::CopyPub, false);
            pill({scard.left + 396, scard.top + 48, scard.right - 14, scard.top + 78}, L"撤销", PropHitKind::RevokeTempLink, false, false, true);
        }
    }
    const std::wstring hint = !st->toast.empty()
        ? st->toast
        : ((st->is_dir || st->is_drive) ? L"开启后支持 Blink 互连与 Windows 资源管理器原生 WebDAV 访问"
                                        : L"生成后可直接甩给浏览器下载，不污染共享文件夹列表");
    txt(hint, D2D1::RectF(scard.left + 16, scard.bottom - 34, scard.right - 16, scard.bottom - 8),
        st->f_small.Get(), st->toast.empty() ? b_mut.Get() : b_acc.Get());

    // 3. Bottom Glass Action Bar
    const float fy = H - 56.0f;
    pill({pad, fy + 10, pad + 124, fy + 42}, L"系统高级属性…", PropHitKind::SysProps, false);
    pill({W - 196, fy + 10, W - 114, fy + 42}, L"取消", PropHitKind::BtnCancel, false);
    pill({W - 104, fy + 10, W - pad, fy + 42}, L"确定", PropHitKind::BtnOk, true);

    st->host.EndDraw(true);
}

void HandlePropClick(HWND hwnd, PropsDlgState* st, float x, float y) {
    bool hit_alias = false;
    for (int i = static_cast<int>(st->hits.size()) - 1; i >= 0; --i) {
        const auto& h = st->hits[static_cast<size_t>(i)];
        if (x < h.r.left || x > h.r.right || y < h.r.top || y > h.r.bottom) continue;
        if (h.kind == PropHitKind::FieldAlias) { BeginAliasEdit(st); hit_alias = true; break; }
        CommitAliasEdit(st);
        switch (h.kind) {
            case PropHitKind::CaptionClose:
            case PropHitKind::BtnCancel:
                st->done = true; DestroyWindow(hwnd); return;
            case PropHitKind::ToggleAttrRo: st->attr_ro = !st->attr_ro; break;
            case PropHitKind::ToggleAttrHidden: st->attr_hidden = !st->attr_hidden; break;
            case PropHitKind::PickFolderIcon: {
                wchar_t fbuf[MAX_PATH]{};
                OPENFILENAMEW ofn{};
                ofn.lStructSize = sizeof(ofn);
                ofn.hwndOwner = hwnd;
                ofn.lpstrFilter = L"图标与图片 (*.ico;*.png;*.jpg;*.jpeg;*.bmp;*.webp;*.exe;*.dll)\0*.ico;*.png;*.jpg;*.jpeg;*.bmp;*.webp;*.exe;*.dll\0所有文件 (*.*)\0*.*\0";
                ofn.lpstrFile = fbuf;
                ofn.nMaxFile = MAX_PATH;
                ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
                if (GetOpenFileNameW(&ofn) && fbuf[0] != L'\0') {
                    std::wstring err;
                    if (ui::SetFolderDesktopIniIcon(st->path, fbuf, &err)) {
                        st->attr_ro = true;
                        st->toast = L"已更换文件夹自定义图标（已写入 desktop.ini 并同步资源管理器）";
                    } else {
                        st->toast = err.empty() ? L"更换文件夹图标失败" : err;
                    }
                }
                break;
            }
            case PropHitKind::ResetFolderIcon:
                ui::ClearFolderDesktopIniIcon(st->path);
                st->attr_ro = false;
                st->toast = L"已恢复系统默认文件夹图标";
                break;
            case PropHitKind::ToggleShare:
                st->folder_shared = !st->folder_shared;
                CommitFolderShareState(st);
                break;
            case PropHitKind::ToggleShareRo:
                st->folder_ro = !st->folder_ro;
                CommitFolderShareState(st);
                break;
            case PropHitKind::GenTempLink:
                if (FindTempLinkIndex(*st->share_cfg, st->path) < 0) {
                    st->share_cfg->temp_links.push_back({
                        remote::GenerateShareToken(), st->name, st->path, static_cast<int64_t>(std::time(nullptr))
                    });
                }
                st->share_cfg->enabled = true;
                st->share_dirty = true;
                remote::SaveShareConfig(*st->share_cfg);
                remote::StartOrUpdateShareServer(*st->share_cfg);
                st->toast = L"临时直链已生成，可一键复制给浏览器下载";
                break;
            case PropHitKind::RevokeTempLink: {
                const int idx = FindTempLinkIndex(*st->share_cfg, st->path);
                if (idx >= 0) {
                    st->share_cfg->temp_links.erase(st->share_cfg->temp_links.begin() + idx);
                    st->share_dirty = true;
                    remote::SaveShareConfig(*st->share_cfg);
                    remote::StartOrUpdateShareServer(*st->share_cfg);
                    st->toast = L"已撤销临时下载直链";
                }
                break;
            }
            case PropHitKind::CopyLan:
            case PropHitKind::CopyPub: {
                std::wstring u;
                if (st->is_dir || st->is_drive) {
                    CommitFolderShareState(st);
                    const int idx = FindShareIndex(*st->share_cfg, st->path);
                    if (idx >= 0) {
                        const auto& al = st->share_cfg->shares[static_cast<size_t>(idx)].alias;
                        u = (h.kind == PropHitKind::CopyLan)
                            ? remote::BuildShareLanUrl(*st->share_cfg, al, st->share_cfg->enable_webdav)
                            : remote::BuildSharePublicUrl(*st->share_cfg, al, st->share_cfg->enable_webdav);
                    }
                } else {
                    const int idx = FindTempLinkIndex(*st->share_cfg, st->path);
                    if (idx >= 0) {
                        const auto& tl = st->share_cfg->temp_links[static_cast<size_t>(idx)];
                        u = (h.kind == PropHitKind::CopyLan)
                            ? remote::BuildTempLinkLanUrl(*st->share_cfg, tl)
                            : remote::BuildTempLinkPublicUrl(*st->share_cfg, tl);
                    }
                }
                if (u.empty()) st->toast = L"请先在「共享中心」填写公网 / 内网穿透域名";
                else { CopyClip(hwnd, u); st->toast = L"已复制：" + u; }
                break;
            }
            case PropHitKind::OpenMgr:
                if (st->on_open_mgr) st->on_open_mgr();
                break;
            case PropHitKind::SysProps:
                if (st->on_sys_props) st->on_sys_props();
                return;
            case PropHitKind::BtnOk:
                if (!st->is_drive) {
                    DWORD na = st->orig_attr;
                    if (st->attr_ro) na |= FILE_ATTRIBUTE_READONLY; else na &= ~FILE_ATTRIBUTE_READONLY;
                    if (st->attr_hidden) na |= FILE_ATTRIBUTE_HIDDEN; else na &= ~FILE_ATTRIBUTE_HIDDEN;
                    if (na != st->orig_attr) SetFileAttributesW(st->path.c_str(), na);
                }
                if (st->is_dir || st->is_drive) CommitFolderShareState(st);
                st->done = true; DestroyWindow(hwnd); return;
            default: break;
        }
        RenderPropsDlg(st);
        return;
    }
    if (!hit_alias) CommitAliasEdit(st);
    RenderPropsDlg(st);
}

LRESULT CALLBACK PropEditProc(HWND ed, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = reinterpret_cast<PropsDlgState*>(GetWindowLongPtrW(ed, GWLP_USERDATA));
    if (msg == WM_KEYDOWN) {
        if (wp == VK_RETURN || wp == VK_ESCAPE) {
            if (st) { CommitAliasEdit(st); RenderPropsDlg(st); }
            return 0;
        }
        if (wp == 'A' && (GetKeyState(VK_CONTROL) & 0x8000)) {
            SendMessageW(ed, EM_SETSEL, 0, -1);
            if (st) RenderPropsDlg(st);
            return 0;
        }
    }
    if (msg == WM_CHAR && wp == 1) return 0;
    const LRESULT r = (st && st->orig_edit_proc) ? CallWindowProcW(st->orig_edit_proc, ed, msg, wp, lp)
                                                 : DefWindowProcW(ed, msg, wp, lp);
    if (st && (msg == WM_CHAR || msg == WM_KEYDOWN || msg == WM_KEYUP ||
               msg == WM_PASTE || msg == WM_CUT || msg == WM_CLEAR || msg == WM_UNDO ||
               msg == EM_SETSEL || msg == WM_IME_COMPOSITION || msg == WM_IME_ENDCOMPOSITION)) {
        SyncAliasFromEdit(st);
        RenderPropsDlg(st);
    }
    return r;
}

LRESULT CALLBACK PropsDlgProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = reinterpret_cast<PropsDlgState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
        case WM_NCCREATE: {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
            return TRUE;
        }
        case WM_NCCALCSIZE: return wp ? 0 : DefWindowProcW(hwnd, msg, wp, lp);
        case WM_NCACTIVATE: return DefWindowProcW(hwnd, msg, TRUE, lp);
        case WM_NCHITTEST: {
            if (!st) break;
            POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            ScreenToClient(hwnd, &pt);
            const float sc = 96.0f / st->host.Dpi();
            const float x = pt.x * sc, y = pt.y * sc;
            if (y < 42.0f) {
                for (const auto& h : st->hits) {
                    if (x >= h.r.left && x <= h.r.right && y >= h.r.top && y <= h.r.bottom) return HTCLIENT;
                }
                return HTCAPTION;
            }
            return HTCLIENT;
        }
        case kMsgSizeReady: if (st) RenderPropsDlg(st); return 0;
        case WM_ERASEBKGND: return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            BeginPaint(hwnd, &ps);
            RenderPropsDlg(st);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_LBUTTONDOWN:
            if (st) {
                const float sc = 96.0f / st->host.Dpi();
                const float x = GET_X_LPARAM(lp) * sc, y = GET_Y_LPARAM(lp) * sc;
                for (int i = static_cast<int>(st->hits.size()) - 1; i >= 0; --i) {
                    const auto& h = st->hits[static_cast<size_t>(i)];
                    if (x < h.r.left || x > h.r.right || y < h.r.top || y > h.r.bottom) continue;
                    if (h.kind == PropHitKind::FieldAlias) {
                        BeginAliasEdit(st);
                        st->edit_drag.active_rect = h.r;
                        st->edit_drag.active_mask = false;
                        st->edit_drag.BeginMouseSelect(hwnd, st->edit_hwnd, st->host.DWrite(),
                                                       st->f_body.Get(), st->alias_str, x);
                        RenderPropsDlg(st);
                        return 0;
                    }
                    break;
                }
            }
            return 0;
        case WM_LBUTTONDBLCLK:
            if (st && st->editing_alias) {
                const float sc = 96.0f / st->host.Dpi();
                const float x = GET_X_LPARAM(lp) * sc, y = GET_Y_LPARAM(lp) * sc;
                const auto& ar = st->edit_drag.active_rect;
                if (x >= ar.left && x <= ar.right && y >= ar.top && y <= ar.bottom) {
                    st->edit_drag.DoubleClickSelect(st->edit_hwnd, st->host.DWrite(),
                                                    st->f_body.Get(), st->alias_str, x);
                    RenderPropsDlg(st);
                    return 0;
                }
            }
            return 0;
        case WM_MOUSEMOVE:
            if (st) {
                const float sc = 96.0f / st->host.Dpi();
                const float x = GET_X_LPARAM(lp) * sc, y = GET_Y_LPARAM(lp) * sc;
                if (st->edit_drag.dragging && st->editing_alias) {
                    if (st->edit_drag.UpdateMouseSelect(st->edit_hwnd, st->host.DWrite(),
                                                        st->f_body.Get(), st->alias_str, x)) {
                        RenderPropsDlg(st);
                    }
                    return 0;
                }
                int nh = -1;
                for (int i = static_cast<int>(st->hits.size()) - 1; i >= 0; --i) {
                    const auto& r = st->hits[static_cast<size_t>(i)].r;
                    if (x >= r.left && x <= r.right && y >= r.top && y <= r.bottom) { nh = i; break; }
                }
                if (nh != st->hover_idx) { st->hover_idx = nh; RenderPropsDlg(st); }
            }
            return 0;
        case WM_CAPTURECHANGED:
            if (st) st->edit_drag.dragging = false;
            return 0;
        case WM_LBUTTONUP:
            if (st) {
                if (st->edit_drag.dragging) {
                    st->edit_drag.EndMouseSelect(hwnd);
                    RenderPropsDlg(st);
                    return 0;
                }
                const float sc = 96.0f / st->host.Dpi();
                HandlePropClick(hwnd, st, GET_X_LPARAM(lp) * sc, GET_Y_LPARAM(lp) * sc);
            }
            return 0;
        case WM_KEYDOWN:
            if (wp == VK_ESCAPE && st) { st->done = true; DestroyWindow(hwnd); return 0; }
            break;
        case WM_CLOSE:
            if (st) st->done = true;
            DestroyWindow(hwnd);
            return 0;
        default: break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace

bool ShowBlinkPropertiesDialog(
    HWND owner, const std::wstring& path, remote::ShareConfig& share_cfg,
    const core::ThemeConfig& theme, const core::ThemePalette& palette,
    const std::function<void()>& on_open_system_props, const std::function<void()>& on_open_share_manager,
    const std::wstring& display_name_override, const std::wstring& display_location_override) {
    if (path.empty()) return false;
    static bool reg = false;
    if (!reg) {
        WNDCLASSEXW wc{sizeof(wc)};
        wc.style = CS_DBLCLKS;
        wc.lpfnWndProc = PropsDlgProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = L"BlinkPropertiesGlassDlg";
        RegisterClassExW(&wc);
        reg = true;
    }

    PropsDlgState st;
    st.path = path;
    st.theme = theme;
    st.pal = palette;
    st.share_cfg = &share_cfg;
    st.on_sys_props = on_open_system_props;
    st.on_open_mgr = on_open_share_manager;
    st.is_drive = (path.size() == 3 && path[1] == L':' && (path[2] == L'\\' || path[2] == L'/'));

    WIN32_FILE_ATTRIBUTE_DATA fad{};
    const bool has_attr = GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad) != 0;
    st.orig_attr = has_attr ? fad.dwFileAttributes : 0;
    st.attr_ro = (st.orig_attr & FILE_ATTRIBUTE_READONLY) != 0;
    st.attr_hidden = (st.orig_attr & FILE_ATTRIBUTE_HIDDEN) != 0;
    st.is_dir = st.is_drive || ((st.orig_attr & FILE_ATTRIBUTE_DIRECTORY) != 0);
    const size_t sep = path.find_last_of(L"\\/");
    st.name = !display_name_override.empty()
        ? display_name_override
        : (st.is_drive ? path : ((sep == std::wstring::npos) ? path : path.substr(sep + 1)));
    st.display_location = display_location_override;
    SHFILEINFOW sfi{};
    const std::wstring type_probe = !display_name_override.empty() ? display_name_override : path;
    SHGetFileInfoW(type_probe.c_str(), st.orig_attr, &sfi, sizeof(sfi),
                   !display_name_override.empty() ? (SHGFI_TYPENAME | SHGFI_USEFILEATTRIBUTES) : SHGFI_TYPENAME);
    st.type_str = sfi.szTypeName[0] ? sfi.szTypeName : (st.is_drive ? L"本地磁盘" : (st.is_dir ? L"文件夹" : L"文件"));
    st.created_str = has_attr ? FormatFullFileTime(fad.ftCreationTime) : L"—";
    st.modified_str = has_attr ? FormatFullFileTime(fad.ftLastWriteTime) : L"—";
    st.size_text = L"正在计算…";
    if (st.is_drive) {
        ULARGE_INTEGER avail{}, tot{}, fre{};
        if (GetDiskFreeSpaceExW(path.c_str(), &avail, &tot, &fre)) {
            st.size_text = L"已用 " + core::FormatFileSize(tot.QuadPart - fre.QuadPart) + L" / 共 " + core::FormatFileSize(tot.QuadPart);
        }
    } else if (!st.is_dir && has_attr) {
        const uint64_t fsz = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
        st.size_text = core::FormatFileSize(fsz) + L" (" + std::to_wstring(fsz) + L" 字节)";
    }

    const int sidx = FindShareIndex(share_cfg, path);
    st.folder_shared = (sidx >= 0 && share_cfg.shares[static_cast<size_t>(sidx)].enabled);
    st.folder_ro = (sidx >= 0) ? share_cfg.shares[static_cast<size_t>(sidx)].read_only : true;
    st.alias_str = (sidx >= 0) ? share_cfg.shares[static_cast<size_t>(sidx)].alias : remote::SanitizeShareAlias(path);

    const float dpi = static_cast<float>(owner ? GetDpiForWindow(owner) : 96);
    const int win_w = static_cast<int>(520.0f * dpi / 96.0f);
    const int win_h = static_cast<int>(470.0f * dpi / 96.0f);
    RECT orc{};
    if (owner) GetWindowRect(owner, &orc);
    const int wx = owner ? (orc.left + (orc.right - orc.left - win_w) / 2) : CW_USEDEFAULT;
    const int wy = owner ? (orc.top + (orc.bottom - orc.top - win_h) / 2) : CW_USEDEFAULT;

    const DWORD style = (WS_OVERLAPPEDWINDOW & ~WS_SYSMENU & ~WS_MAXIMIZEBOX & ~WS_MINIMIZEBOX & ~WS_THICKFRAME) | WS_CLIPCHILDREN;
    HWND dlg = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP, L"BlinkPropertiesGlassDlg", (st.name + L" — 属性").c_str(), style,
                               wx, wy, win_w, win_h, owner, nullptr, GetModuleHandleW(nullptr), &st);
    if (!dlg) return false;
    st.hwnd = dlg;

    st.edit_hwnd = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | ES_AUTOHSCROLL, -2000, -2000, 200, 24,
                                   dlg, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (st.edit_hwnd) {
        SetWindowLongPtrW(st.edit_hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&st));
        st.orig_edit_proc = reinterpret_cast<WNDPROC>(
            SetWindowLongPtrW(st.edit_hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&PropEditProc)));
    }

    if (!st.host.Initialize(dlg, static_cast<uint32_t>(win_w), static_cast<uint32_t>(win_h), dpi)) {
        DestroyWindow(dlg);
        return false;
    }
    st.host.ApplyWindowBackdrop(dlg, theme.backdrop, palette.is_dark, theme.glass_intensity, theme.surface_opacity, false);
    st.f_title = st.host.CreateTextFormat(L"Segoe UI Variable Text", 16.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    st.f_h2 = st.host.CreateTextFormat(L"Segoe UI Variable Text", 13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    st.f_body = st.host.CreateTextFormat(L"Segoe UI Variable Text", 13.0f, DWRITE_FONT_WEIGHT_NORMAL);
    st.f_small = st.host.CreateTextFormat(L"Segoe UI Variable Text", 12.0f, DWRITE_FONT_WEIGHT_NORMAL);
    st.f_center = st.host.CreateTextFormat(L"Segoe UI Variable Text", 12.5f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_CENTER);

    if (st.is_dir && !st.is_drive) {
        st.scan_thread = std::thread([dlg, &st]() {
            uint64_t total_bytes = 0, files = 0, dirs = 0;
            std::vector<std::wstring> stack{st.path};
            while (!stack.empty() && !st.cancel_scan.load()) {
                std::wstring cur = std::move(stack.back());
                stack.pop_back();
                std::wstring pat = cur.ends_with(L"\\") ? (cur + L"*") : (cur + L"\\*");
                WIN32_FIND_DATAW fd{};
                HANDLE hf = FindFirstFileExW(pat.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
                if (hf == INVALID_HANDLE_VALUE) continue;
                do {
                    if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
                    if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue;
                    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                        ++dirs;
                        if (dirs < 25000) stack.push_back(cur.ends_with(L"\\") ? (cur + fd.cFileName) : (cur + L"\\" + fd.cFileName));
                    } else {
                        ++files;
                        total_bytes += (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
                    }
                } while (!st.cancel_scan.load() && FindNextFileW(hf, &fd));
                FindClose(hf);
            }
            if (!st.cancel_scan.load()) {
                st.size_text = core::FormatFileSize(total_bytes) + L"（" + std::to_wstring(files) + L" 文件，" + std::to_wstring(dirs) + L" 文件夹）";
                PostMessageW(dlg, kMsgSizeReady, 0, 0);
            }
        });
    }

    SetWindowPos(dlg, nullptr, 0, 0, 0, 0, SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER);
    if (owner) EnableWindow(owner, FALSE);
    ui::ShowGlassWindow(dlg, SW_SHOW, [&st]() { RenderPropsDlg(&st); }, &st.host);

    MSG m{};
    while (!st.done && GetMessageW(&m, nullptr, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessage(&m);
    }
    st.cancel_scan.store(true);
    if (st.scan_thread.joinable()) st.scan_thread.join();
    if (owner) { EnableWindow(owner, TRUE); SetForegroundWindow(owner); }
    return st.share_dirty;
}

namespace {

enum class RemPropHitKind : uint8_t {
    None = 0,
    CaptionClose,
    CopyRemoteUri,
    CopyPosixPath,
    CopyCachedLocalPath,
    BtnOk
};

struct RemPropHit {
    D2D1_RECT_F r{};
    RemPropHitKind kind = RemPropHitKind::None;
};

struct RemotePropsDlgState {
    remote::RemoteProfile prof;
    std::wstring title_name;
    std::wstring type_str;
    std::wstring server_str;
    std::wstring remote_uri;
    std::wstring posix_path;
    std::wstring size_text;
    std::wstring modified_str;
    std::wstring cached_local_path;
    std::wstring toast;
    bool is_dir = false;
    bool is_multi = false;
    core::ThemeConfig theme;
    core::ThemePalette pal;
    std::atomic<bool> cancel_scan{false};
    std::thread scan_thread;
    std::mutex mu;
    bool done = false;

    HWND hwnd = nullptr;
    int hover_idx = -1;
    std::vector<RemPropHit> hits;
    ui::DCompHost host;
    ui::ComPtr<IDWriteTextFormat> f_title, f_h2, f_body, f_small, f_center;
};

void RenderRemotePropsDlg(RemotePropsDlgState* st) {
    if (!st) return;
    ID2D1DeviceContext* dc = st->host.BeginDraw();
    if (!dc) return;

    const float W = st->host.WidthDip();
    const float H = st->host.HeightDip();
    const auto& p = st->pal;

    dc->Clear(D2D1::ColorF(p.window_tint.r, p.window_tint.g, p.window_tint.b, p.window_tint.a));

    auto b_card = st->host.CreateBrush(p.card_bg);
    auto b_hov  = st->host.CreateBrush(p.card_hover);
    auto b_bdr  = st->host.CreateBrush(p.border);
    auto b_rim  = st->host.CreateBrush(p.is_dark ? core::ColorRgba{1.0f, 1.0f, 1.0f, 0.12f}
                                                 : core::ColorRgba{1.0f, 1.0f, 1.0f, 0.82f});
    auto b_txt  = st->host.CreateBrush(p.text_primary);
    auto b_mut  = st->host.CreateBrush(p.text_secondary);
    auto b_acc  = st->host.CreateBrush(p.accent);
    auto b_red  = st->host.CreateBrush(p.danger);
    auto b_wht  = st->host.CreateBrush({1.0f, 1.0f, 1.0f, 1.0f});

    st->hits.clear();
    auto hit = [&](D2D1_RECT_F r, RemPropHitKind k) -> bool {
        const int idx = static_cast<int>(st->hits.size());
        st->hits.push_back({r, k});
        return idx == st->hover_idx;
    };
    auto txt = [&](const std::wstring& s, D2D1_RECT_F r, IDWriteTextFormat* f, ID2D1Brush* b) {
        dc->DrawTextW(s.c_str(), static_cast<UINT32>(s.size()), f, r, b, D2D1_DRAW_TEXT_OPTIONS_CLIP);
    };
    auto glass_card = [&](D2D1_RECT_F r) {
        dc->FillRoundedRectangle(D2D1::RoundedRect(r, 10, 10), b_card.Get());
        dc->DrawRoundedRectangle(D2D1::RoundedRect(r, 10, 10), b_bdr.Get(), 1.0f);
        dc->DrawLine(D2D1::Point2F(r.left + 10, r.top + 0.5f),
                     D2D1::Point2F(r.right - 10, r.top + 0.5f), b_rim.Get(), 1.0f);
    };
    auto pill = [&](D2D1_RECT_F r, const std::wstring& lbl, RemPropHitKind k, bool primary) {
        const bool h = hit(r, k);
        ID2D1Brush* fill = primary ? b_acc.Get() : (h ? b_hov.Get() : b_card.Get());
        dc->FillRoundedRectangle(D2D1::RoundedRect(r, 7, 7), fill);
        if (!primary) dc->DrawRoundedRectangle(D2D1::RoundedRect(r, 7, 7), b_bdr.Get(), 1.0f);
        txt(lbl, r, st->f_center.Get(), primary ? b_wht.Get() : b_txt.Get());
    };

    const float pad = 18.0f;
    const float cw = W - pad * 2.0f;

    txt(st->title_name + L" — 远端属性", D2D1::RectF(pad, 10, W - 54, 38), st->f_title.Get(), b_txt.Get());
    const D2D1_RECT_F close_r{W - 44.0f, 8.0f, W - 10.0f, 36.0f};
    const bool hov_close = hit(close_r, RemPropHitKind::CaptionClose);
    if (hov_close) dc->FillRoundedRectangle(D2D1::RoundedRect(close_r, 6, 6), b_red.Get());
    txt(L"✕", close_r, st->f_center.Get(), hov_close ? b_wht.Get() : b_mut.Get());

    std::wstring cur_size;
    {
        std::lock_guard<std::mutex> lk(st->mu);
        cur_size = st->size_text;
    }

    const D2D1_RECT_F gcard{pad, 46, pad + cw, 232};
    glass_card(gcard);
    auto row = [&](float y, const wchar_t* k, const std::wstring& v) {
        txt(k, D2D1::RectF(gcard.left + 16, y, gcard.left + 88, y + 22), st->f_small.Get(), b_mut.Get());
        txt(v, D2D1::RectF(gcard.left + 92, y, gcard.right - 16, y + 22), st->f_body.Get(), b_txt.Get());
    };
    row(60,  L"类型", st->type_str);
    row(88,  L"存储连接", st->server_str);
    row(116, L"远端路径", st->posix_path);
    row(144, L"大小", cur_size);
    row(172, L"修改时间", st->modified_str);
    row(198, L"完整地址", st->remote_uri);

    const D2D1_RECT_F ccard{pad, 244, pad + cw, 362};
    glass_card(ccard);
    txt(L"远端地址与本地实时编辑缓存", D2D1::RectF(ccard.left + 16, ccard.top + 12, ccard.right - 16, ccard.top + 34), st->f_h2.Get(), b_txt.Get());
    pill({ccard.left + 16, ccard.top + 44, ccard.left + 148, ccard.top + 74}, L"复制完整 URI", RemPropHitKind::CopyRemoteUri, false);
    pill({ccard.left + 156, ccard.top + 44, ccard.left + 288, ccard.top + 74}, L"复制远端路径", RemPropHitKind::CopyPosixPath, false);
    if (!st->cached_local_path.empty()) {
        pill({ccard.left + 296, ccard.top + 44, ccard.right - 16, ccard.top + 74}, L"复制本地缓存路径", RemPropHitKind::CopyCachedLocalPath, false);
    }

    const std::wstring hint = !st->toast.empty()
        ? st->toast
        : (!st->cached_local_path.empty()
            ? L"已缓存到本地工作区：外部编辑器 Ctrl+S 保存后会自动回传至远端存储"
            : L"双击打开远端文件后会自动建立本地实时同步副本，修改保存即回传远端");
    txt(hint, D2D1::RectF(ccard.left + 16, ccard.bottom - 34, ccard.right - 16, ccard.bottom - 10),
        st->f_small.Get(), st->toast.empty() ? b_mut.Get() : b_acc.Get());

    const float fy = H - 54.0f;
    pill({W - 108, fy + 8, W - pad, fy + 40}, L"确定", RemPropHitKind::BtnOk, true);

    st->host.EndDraw(true);
}

LRESULT CALLBACK RemotePropsDlgProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = reinterpret_cast<RemotePropsDlgState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
        case WM_NCCREATE: {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
            return TRUE;
        }
        case WM_NCCALCSIZE: return wp ? 0 : DefWindowProcW(hwnd, msg, wp, lp);
        case WM_NCACTIVATE: return DefWindowProcW(hwnd, msg, TRUE, lp);
        case WM_NCHITTEST: {
            if (!st) break;
            POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            ScreenToClient(hwnd, &pt);
            const float sc = 96.0f / st->host.Dpi();
            const float x = pt.x * sc, y = pt.y * sc;
            if (y < 42.0f) {
                for (const auto& h : st->hits) {
                    if (x >= h.r.left && x <= h.r.right && y >= h.r.top && y <= h.r.bottom) return HTCLIENT;
                }
                return HTCAPTION;
            }
            return HTCLIENT;
        }
        case kMsgSizeReady:
            if (st) RenderRemotePropsDlg(st);
            return 0;
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            BeginPaint(hwnd, &ps);
            RenderRemotePropsDlg(st);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_MOUSEMOVE:
            if (st) {
                const float sc = 96.0f / st->host.Dpi();
                const float x = GET_X_LPARAM(lp) * sc, y = GET_Y_LPARAM(lp) * sc;
                int nh = -1;
                for (int i = static_cast<int>(st->hits.size()) - 1; i >= 0; --i) {
                    const auto& r = st->hits[static_cast<size_t>(i)].r;
                    if (x >= r.left && x <= r.right && y >= r.top && y <= r.bottom) { nh = i; break; }
                }
                if (nh != st->hover_idx) { st->hover_idx = nh; RenderRemotePropsDlg(st); }
            }
            return 0;
        case WM_LBUTTONUP:
            if (st) {
                const float sc = 96.0f / st->host.Dpi();
                const float x = GET_X_LPARAM(lp) * sc, y = GET_Y_LPARAM(lp) * sc;
                for (int i = static_cast<int>(st->hits.size()) - 1; i >= 0; --i) {
                    const auto& h = st->hits[static_cast<size_t>(i)];
                    if (x < h.r.left || x > h.r.right || y < h.r.top || y > h.r.bottom) continue;
                    switch (h.kind) {
                        case RemPropHitKind::CaptionClose:
                        case RemPropHitKind::BtnOk:
                            st->done = true;
                            DestroyWindow(hwnd);
                            return 0;
                        case RemPropHitKind::CopyRemoteUri:
                            CopyClip(hwnd, st->remote_uri);
                            st->toast = L"已复制远端完整地址：" + st->remote_uri;
                            RenderRemotePropsDlg(st);
                            return 0;
                        case RemPropHitKind::CopyPosixPath:
                            CopyClip(hwnd, st->posix_path);
                            st->toast = L"已复制远端路径：" + st->posix_path;
                            RenderRemotePropsDlg(st);
                            return 0;
                        case RemPropHitKind::CopyCachedLocalPath:
                            CopyClip(hwnd, st->cached_local_path);
                            st->toast = L"已复制本地同步缓存路径";
                            RenderRemotePropsDlg(st);
                            return 0;
                        default:
                            break;
                    }
                }
            }
            return 0;
        case WM_KEYDOWN:
            if ((wp == VK_ESCAPE || wp == VK_RETURN) && st) {
                st->done = true;
                DestroyWindow(hwnd);
                return 0;
            }
            break;
        case WM_CLOSE:
            if (st) st->done = true;
            DestroyWindow(hwnd);
            return 0;
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace

void ShowBlinkRemotePropertiesDialog(
    HWND owner,
    const remote::RemoteProfile& profile,
    const std::vector<RemoteItemPropsSpec>& items,
    const core::ThemeConfig& theme,
    const core::ThemePalette& palette) {
    if (items.empty()) return;

    static bool reg = false;
    if (!reg) {
        WNDCLASSEXW wc{sizeof(wc)};
        wc.style = CS_DBLCLKS;
        wc.lpfnWndProc = RemotePropsDlgProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = L"BlinkRemotePropertiesGlassDlg";
        RegisterClassExW(&wc);
        reg = true;
    }

    RemotePropsDlgState st;
    st.prof = profile;
    st.theme = theme;
    st.pal = palette;
    const std::wstring proto_lbl = (profile.protocol == remote::RemoteProtocol::Sftp) ? L"SFTP" : L"WebDAV";
    st.server_str = proto_lbl + L" · " + (profile.name.empty() ? profile.endpoint : (profile.name + L" (" + profile.endpoint + L")"));

    if (items.size() == 1) {
        const auto& it = items[0];
        st.is_dir = it.is_directory;
        st.posix_path = remote::NormalizeRemotePath(it.remote_path);
        st.title_name = it.name.empty() ? st.posix_path : it.name;
        st.remote_uri = remote::FormatRemoteLocationUri(profile, st.posix_path);

        if (it.is_directory) {
            st.type_str = L"远端文件夹 (" + proto_lbl + L")";
            st.size_text = L"正在统计远端目录项…";
        } else {
            SHFILEINFOW sfi{};
            SHGetFileInfoW(st.title_name.c_str(), FILE_ATTRIBUTE_NORMAL, &sfi, sizeof(sfi),
                           SHGFI_TYPENAME | SHGFI_USEFILEATTRIBUTES);
            st.type_str = sfi.szTypeName[0] ? (std::wstring(sfi.szTypeName) + L"（远端）") : L"远端文件";
            st.size_text = core::FormatFileSize(it.size_bytes) + L" (" + std::to_wstring(it.size_bytes) + L" 字节)";
            if (!remote::TryGetActiveWatchedRemoteEditPath(profile, st.posix_path, st.cached_local_path)) {
                remote::ResolveVerifiedSavedRemoteFile(profile, st.posix_path, it.size_bytes, it.modified_ft, st.cached_local_path);
            }
        }
        if (it.modified_ft > 0) {
            FILETIME ft{};
            ft.dwLowDateTime = static_cast<DWORD>(it.modified_ft & 0xFFFFFFFFULL);
            ft.dwHighDateTime = static_cast<DWORD>((it.modified_ft >> 32) & 0xFFFFFFFFULL);
            st.modified_str = FormatFullFileTime(ft);
        } else {
            st.modified_str = L"—";
        }
    } else {
        st.is_multi = true;
        st.title_name = L"已选 " + std::to_wstring(items.size()) + L" 个项目";
        const size_t sl = remote::NormalizeRemotePath(items[0].remote_path).find_last_of(L'/');
        const std::wstring parent = (sl == std::wstring::npos || sl == 0)
            ? L"/"
            : remote::NormalizeRemotePath(items[0].remote_path).substr(0, sl);
        st.posix_path = parent;
        st.remote_uri = remote::FormatRemoteLocationUri(profile, parent);
        size_t fcnt = 0, dcnt = 0;
        uint64_t sum_bytes = 0;
        for (const auto& it : items) {
            if (it.is_directory) ++dcnt;
            else { ++fcnt; sum_bytes += it.size_bytes; }
        }
        st.type_str = L"多项选择（" + std::to_wstring(fcnt) + L" 个文件，" + std::to_wstring(dcnt) + L" 个文件夹）";
        st.size_text = (dcnt > 0)
            ? (L"已知文件大小 " + core::FormatFileSize(sum_bytes) + L"，正在统计子目录…")
            : (core::FormatFileSize(sum_bytes) + L" (" + std::to_wstring(sum_bytes) + L" 字节)");
        st.modified_str = L"—";
        st.is_dir = (dcnt > 0);
    }

    const float dpi = static_cast<float>((owner && IsWindow(owner)) ? GetDpiForWindow(owner) : 96);
    const int win_w = static_cast<int>(530.0f * dpi / 96.0f);
    const int win_h = static_cast<int>(426.0f * dpi / 96.0f);
    RECT orc{};
    if (owner && IsWindow(owner)) GetWindowRect(owner, &orc);
    const int wx = (owner && IsWindow(owner)) ? (orc.left + (orc.right - orc.left - win_w) / 2) : CW_USEDEFAULT;
    const int wy = (owner && IsWindow(owner)) ? (orc.top + (orc.bottom - orc.top - win_h) / 2) : CW_USEDEFAULT;

    const DWORD style = (WS_OVERLAPPEDWINDOW & ~WS_SYSMENU & ~WS_MAXIMIZEBOX & ~WS_MINIMIZEBOX & ~WS_THICKFRAME) | WS_CLIPCHILDREN;
    HWND dlg = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP, L"BlinkRemotePropertiesGlassDlg",
                               (st.title_name + L" — 远端属性").c_str(), style,
                               wx, wy, win_w, win_h, owner, nullptr, GetModuleHandleW(nullptr), &st);
    if (!dlg) return;
    st.hwnd = dlg;

    if (!st.host.Initialize(dlg, static_cast<uint32_t>(win_w), static_cast<uint32_t>(win_h), dpi)) {
        DestroyWindow(dlg);
        return;
    }
    st.host.ApplyWindowBackdrop(dlg, theme.backdrop, palette.is_dark, theme.glass_intensity, theme.surface_opacity, false);
    st.f_title  = st.host.CreateTextFormat(L"Segoe UI Variable Text", 16.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    st.f_h2     = st.host.CreateTextFormat(L"Segoe UI Variable Text", 13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    st.f_body   = st.host.CreateTextFormat(L"Segoe UI Variable Text", 13.0f, DWRITE_FONT_WEIGHT_NORMAL);
    st.f_small  = st.host.CreateTextFormat(L"Segoe UI Variable Text", 12.0f, DWRITE_FONT_WEIGHT_NORMAL);
    st.f_center = st.host.CreateTextFormat(L"Segoe UI Variable Text", 12.5f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_CENTER);

    for (IDWriteTextFormat* fmt : {st.f_title.Get(), st.f_body.Get(), st.f_small.Get()}) {
        if (fmt && st.host.DWrite()) {
            fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            ui::ComPtr<IDWriteInlineObject> ell;
            if (SUCCEEDED(st.host.DWrite()->CreateEllipsisTrimmingSign(fmt, ell.GetAddressOf()))) {
                DWRITE_TRIMMING tr{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
                fmt->SetTrimming(&tr, ell.Get());
            }
        }
    }

    if (st.is_dir) {
        std::vector<std::wstring> dir_roots;
        uint64_t base_files = 0, base_bytes = 0;
        for (const auto& it : items) {
            if (it.is_directory) dir_roots.push_back(remote::NormalizeRemotePath(it.remote_path));
            else { ++base_files; base_bytes += it.size_bytes; }
        }
        st.scan_thread = std::thread([dlg, &st, dir_roots = std::move(dir_roots), base_files, base_bytes]() {
            uint64_t total_bytes = base_bytes, files = base_files, dirs = 0;
            std::vector<std::wstring> stack = dir_roots;
            size_t listed_dirs = 0;
            while (!stack.empty() && !st.cancel_scan.load() && listed_dirs < 300) {
                std::wstring cur = std::move(stack.back());
                stack.pop_back();
                ++listed_dirs;
                const auto res = remote::RemoteList(st.prof, cur, false);
                if (!res.ok) continue;
                for (const auto& e : res.entries) {
                    if (st.cancel_scan.load()) break;
                    if (e.is_directory) {
                        ++dirs;
                        const std::wstring child = (cur == L"/") ? (L"/" + e.name) : (cur + L"/" + e.name);
                        stack.push_back(child);
                    } else {
                        ++files;
                        total_bytes += e.size_bytes;
                    }
                }
            }
            if (!st.cancel_scan.load()) {
                const std::wstring suffix = !stack.empty() ? L"+）" : L"）";
                {
                    std::lock_guard<std::mutex> lk(st.mu);
                    st.size_text = core::FormatFileSize(total_bytes) + L"（" +
                                   std::to_wstring(files) + L" 文件，" + std::to_wstring(dirs) + L" 子文件夹" + suffix;
                }
                PostMessageW(dlg, kMsgSizeReady, 0, 0);
            }
        });
    }

    SetWindowPos(dlg, nullptr, 0, 0, 0, 0, SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER);
    if (owner && IsWindow(owner)) EnableWindow(owner, FALSE);
    ui::ShowGlassWindow(dlg, SW_SHOW, [&st]() { RenderRemotePropsDlg(&st); }, &st.host);

    MSG m{};
    while (!st.done && GetMessageW(&m, nullptr, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    st.cancel_scan.store(true);
    if (st.scan_thread.joinable()) st.scan_thread.join();
    if (owner && IsWindow(owner)) {
        EnableWindow(owner, TRUE);
        SetForegroundWindow(owner);
    }
}

} // namespace blink::app

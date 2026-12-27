#include "SettingsDialog.h"
#include "Updater.h"
#include "Blink/Core/Logger.h"
#include "Blink/Remote/RemoteClient.h"
#include "FolderPickerDialog.h"
#include "ShellMenuBridge.h"
#include "Blink/UI/DCompHost.h"
#include "Blink/UI/IconPainter.h"

#include <dwmapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <windowsx.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace blink::app {

namespace {

enum class SetHitKind : uint8_t {
    None = 0,
    CaptionClose,
    TabNav,
    CloseAction,
    DefaultView,
    ToggleHidden,
    ToggleDefaultFm,
    ToggleAutoStart,
    BtnRebuildIndex,
    BtnClearThumbCache,
    BtnPickRemoteCacheDir,
    BtnResetRemoteCacheDir,
    RemoteCacheDays,
    RemoteCacheMaxMb,
    BtnClearRemoteFileCache,
    BtnOpenAppearance,
    BtnOpenShare,
    BtnCopyQq,
    BtnOpenBilibili,
    BtnCheckUpdate,
    SelectUpdateChannel,
    BtnUpdateFromChannel,
    ToggleFullDebugLog,
    BtnOpenLogDir,
    BtnCopyLogPath,
    BtnCreateDesktopShortcut,
    ToggleManagedCtx,
    BtnRefreshCtxList,
    ToggleSidebarPlace,
    BtnResetSidebarPlaces,
    ToggleGlobalSummon,
    GlobalSummonKeycap,
    ToggleQuickSearch,
    QuickSearchKeycap,
    ToggleCtrlWheelZoom,
    ToggleShiftWheelView,
    ShortcutKeycap,
    BtnResetShortcuts,
    BtnSave,
    BtnCancel
};

struct SetHit {
    D2D1_RECT_F r{};
    SetHitKind kind = SetHitKind::None;
    int param = 0;
};

struct ThumbCacheStats {
    uint32_t files = 0;
    uint64_t bytes = 0;
};

std::wstring GetThumbCacheDir() {
    wchar_t* appdata = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &appdata)) || !appdata) return {};
    std::wstring dir = std::wstring(appdata) + L"\\BlinkV2\\thumb_cache";
    CoTaskMemFree(appdata);
    return dir;
}

ThumbCacheStats MeasureThumbCache() {
    ThumbCacheStats st;
    const std::wstring dir = GetThumbCacheDir();
    if (dir.empty()) return st;
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return st;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        st.files++;
        st.bytes += (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return st;
}

ThumbCacheStats MeasureDirFiles(const std::wstring& dir) {
    ThumbCacheStats st;
    if (dir.empty()) return st;
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return st;
    do {
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            const std::wstring sub = dir + L"\\" + fd.cFileName;
            WIN32_FIND_DATAW sfd{};
            HANDLE sh = FindFirstFileW((sub + L"\\*").c_str(), &sfd);
            if (sh != INVALID_HANDLE_VALUE) {
                do {
                    if (sfd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
                    st.files++;
                    st.bytes += (static_cast<uint64_t>(sfd.nFileSizeHigh) << 32) | sfd.nFileSizeLow;
                } while (FindNextFileW(sh, &sfd));
                FindClose(sh);
            }
            continue;
        }
        st.files++;
        st.bytes += (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return st;
}

void ClearDirFiles(const std::wstring& dir) {
    if (dir.empty()) return;
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        const std::wstring fp = dir + L"\\" + fd.cFileName;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            WIN32_FIND_DATAW sfd{};
            HANDLE sh = FindFirstFileW((fp + L"\\*").c_str(), &sfd);
            if (sh != INVALID_HANDLE_VALUE) {
                do {
                    if (sfd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
                    const std::wstring sfp = fp + L"\\" + sfd.cFileName;
                    if (!remote::IsActivelyWatchedRemoteEditFile(sfp)) {
                        DeleteFileW(sfp.c_str());
                    }
                } while (FindNextFileW(sh, &sfd));
                FindClose(sh);
            }
            RemoveDirectoryW(fp.c_str());
            continue;
        }
        if (!remote::IsActivelyWatchedRemoteEditFile(fp)) {
            DeleteFileW(fp.c_str());
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

void ClearDiskThumbCache() {
    const std::wstring dir = GetThumbCacheDir();
    if (dir.empty()) return;
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        DeleteFileW((dir + L"\\" + fd.cFileName).c_str());
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    ui::ClearThumbnailCache();
}

struct SettingsDlgState {
    core::AppSettings work;
    core::AppSettings* out = nullptr;
    bool modeless = true;
    core::ThemePalette pal;
    SettingsDialogCallbacks cbs;
    bool is_default_fm = false;
    bool is_autostart = false;
    bool accepted = false;
    bool done = false;
    int tab = 0; // 0=常规与托盘, 1=右键菜单, 2=左侧栏, 3=快捷键, 4=索引与缓存, 5=关于软件
    int hover_idx = -1;
    std::wstring toast;
    ThumbCacheStats thumb_stats;
    ThumbCacheStats remote_cache_stats;
    std::vector<ManagedContextMenuItem> managed_ctx;
    bool managed_ctx_loaded = false;
    float ctx_scroll_y = 0.0f;
    float ctx_max_scroll = 0.0f;
    float key_scroll_y = 0.0f;
    float key_max_scroll = 0.0f;
    int capturing_shortcut_idx = -1;
    bool capturing_global_summon = false;
    bool capturing_quick_search = false;
    MultiChannelUpdateReport upd_report;
    bool upd_checking = false;
    bool upd_has_probed = false;
    std::vector<SetHit> hits;

    HWND hwnd = nullptr;
    ui::DCompHost host;
    ui::ComPtr<ID2D1Bitmap1> logo_bmp;
    ui::ComPtr<IDWriteTextFormat> f_title, f_h2, f_body, f_small, f_center, f_right, f_badge;
};

HWND g_settings_hwnd = nullptr;
MultiChannelUpdateReport g_last_upd_report;
bool g_has_last_upd_report = false;
constexpr UINT_PTR kTimerSettingsUpdTimeout = 92;

void ApplyLive(SettingsDlgState* st) {
    if (!st) return;
    if (st->out) *st->out = st->work;
    if (st->cbs.on_apply) st->cbs.on_apply(st->work);
}

void RenderSettingsDlg(SettingsDlgState* st) {
    auto* dc = st->host.BeginDraw();
    if (!dc) return;
    const float W = st->host.WidthDip();
    const float H = st->host.HeightDip();
    st->hits.clear();

    const auto& p = st->pal;
    auto b_tint = st->host.CreateBrush(p.window_tint);
    auto b_rail = st->host.CreateBrush(p.sidebar_bg);
    auto b_card = st->host.CreateBrush(p.card_bg);
    auto b_hov = st->host.CreateBrush(p.card_hover);
    auto b_bdr = st->host.CreateBrush(p.border);
    auto b_txt = st->host.CreateBrush(p.text_primary);
    auto b_mut = st->host.CreateBrush(p.text_secondary);
    auto b_acc = st->host.CreateBrush(p.accent);
    auto b_asub = st->host.CreateBrush(p.accent_subtle);
    auto b_wht = st->host.CreateBrush({1.0f, 1.0f, 1.0f, 1.0f});
    auto b_red = st->host.CreateBrush(p.danger);

    dc->Clear(D2D1::ColorF(0, 0.0f));
    dc->FillRectangle(D2D1::RectF(0, 0, W, H), b_tint.Get());

    auto hit = [&](const D2D1_RECT_F& r, SetHitKind k, int param = 0) -> bool {
        const int idx = static_cast<int>(st->hits.size());
        st->hits.push_back({r, k, param});
        return idx == st->hover_idx;
    };
    auto txt = [&](const std::wstring& s, const D2D1_RECT_F& r, IDWriteTextFormat* f, ID2D1Brush* br) {
        dc->DrawTextW(s.c_str(), static_cast<UINT32>(s.size()), f, r, br, D2D1_DRAW_TEXT_OPTIONS_CLIP);
    };
    auto card = [&](const D2D1_RECT_F& r) {
        dc->FillRoundedRectangle(D2D1::RoundedRect(r, 10, 10), b_card.Get());
        dc->DrawRoundedRectangle(D2D1::RoundedRect(r, 10, 10), b_bdr.Get(), 0.9f);
    };
    auto pill = [&](const D2D1_RECT_F& r, const std::wstring& lbl, SetHitKind k, int param, bool primary) {
        const bool hov = hit(r, k, param);
        dc->FillRoundedRectangle(D2D1::RoundedRect(r, 7, 7),
                                 primary ? b_acc.Get() : (hov ? b_hov.Get() : b_card.Get()));
        if (!primary) dc->DrawRoundedRectangle(D2D1::RoundedRect(r, 7, 7), b_bdr.Get(), 0.9f);
        txt(lbl, r, st->f_center.Get(), primary ? b_wht.Get() : b_txt.Get());
    };
    auto toggle = [&](float x, float y, bool on, SetHitKind k, int param = 0) {
        const D2D1_RECT_F r{x, y, x + 42.0f, y + 22.0f};
        hit(r, k, param);
        dc->FillRoundedRectangle(D2D1::RoundedRect(r, 11, 11), on ? b_acc.Get() : b_hov.Get());
        if (!on) dc->DrawRoundedRectangle(D2D1::RoundedRect(r, 11, 11), b_bdr.Get(), 1.0f);
        const float kx = on ? (x + 31.0f) : (x + 11.0f);
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(kx, y + 11.0f), 7.5f, 7.5f), b_wht.Get());
    };

    const float rail_w = 176.0f;
    const float foot_y = H - 56.0f;
    dc->FillRectangle(D2D1::RectF(0, 0, rail_w, H), b_rail.Get());
    dc->DrawLine(D2D1::Point2F(rail_w, 0), D2D1::Point2F(rail_w, H), b_bdr.Get(), 1.0f);

    txt(L"Blink 设置中心", D2D1::RectF(18, 16, rail_w - 10, 42), st->f_title.Get(), b_txt.Get());
    const wchar_t* navs[] = {L"常规与托盘", L"右键菜单", L"左侧栏", L"快捷键", L"索引与缓存", L"关于软件"};
    for (int i = 0; i < 6; ++i) {
        const float ny = 58.0f + i * 38.0f;
        const D2D1_RECT_F nr{12, ny, rail_w - 12, ny + 36.0f};
        const bool sel = (st->tab == i);
        const bool hov = hit(nr, SetHitKind::TabNav, i);
        if (sel) {
            dc->FillRoundedRectangle(D2D1::RoundedRect(nr, 8, 8), b_asub.Get());
            dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(nr.left, nr.top + 8, nr.left + 3.5f, nr.bottom - 8), 2, 2), b_acc.Get());
        } else if (hov) {
            dc->FillRoundedRectangle(D2D1::RoundedRect(nr, 8, 8), b_hov.Get());
        }
        txt(navs[i], D2D1::RectF(nr.left + 16, nr.top, nr.right - 8, nr.bottom), st->f_body.Get(), sel ? b_acc.Get() : b_txt.Get());
    }

    // Quick jump buttons on bottom of left rail
    pill({14, foot_y - 84, rail_w - 14, foot_y - 52}, L"◐ 外观与毛玻璃 ↗", SetHitKind::BtnOpenAppearance, 0, false);
    pill({14, foot_y - 44, rail_w - 14, foot_y - 12}, L"⇄ Blink 共享中心 ↗", SetHitKind::BtnOpenShare, 0, false);

    // Frameless Close button
    const D2D1_RECT_F close_r{W - 44.0f, 8.0f, W - 10.0f, 36.0f};
    const bool hov_close = hit(close_r, SetHitKind::CaptionClose);
    if (hov_close) dc->FillRoundedRectangle(D2D1::RoundedRect(close_r, 6, 6), b_red.Get());
    txt(L"✕", close_r, st->f_center.Get(), hov_close ? b_wht.Get() : b_mut.Get());

    const float cx = rail_w + 20.0f;
    const float cw = W - cx - 22.0f;

    if (st->tab == 0) {
        txt(L"常规与系统托盘", D2D1::RectF(cx, 16, cx + cw - 40, 42), st->f_title.Get(), b_txt.Get());

        // Card 1: Close button behavior
        const D2D1_RECT_F c1{cx, 54, cx + cw, 152};
        card(c1);
        txt(L"按下窗口关闭按钮 (×) 时的行为", D2D1::RectF(c1.left + 16, c1.top + 12, c1.right - 16, c1.top + 34), st->f_h2.Get(), b_txt.Get());
        txt(L"后台常驻可保持局域网文件共享与剪贴板同步在线，并支持从任务栏托盘秒开",
            D2D1::RectF(c1.left + 16, c1.top + 35, c1.right - 16, c1.top + 54), st->f_small.Get(), b_mut.Get());
        const float bw = (cw - 48.0f) / 3.0f;
        const wchar_t* clbls[] = {L"每次询问", L"直接退出", L"后台常驻托盘"};
        for (int i = 0; i < 3; ++i) {
            const float bx = c1.left + 16.0f + i * (bw + 8.0f);
            pill({bx, c1.top + 60, bx + bw, c1.top + 88}, clbls[i], SetHitKind::CloseAction, i, st->work.close_action == i);
        }

        // Card 2: Default View & Hidden files
        const D2D1_RECT_F c2{cx, 164, cx + cw, 292};
        card(c2);
        txt(L"默认视图与浏览偏好", D2D1::RectF(c2.left + 16, c2.top + 12, c2.right - 16, c2.top + 34), st->f_h2.Get(), b_txt.Get());
        const wchar_t* vlbls[] = {L"详细信息", L"网格 / 缩略图", L"紧凑列表"};
        for (int i = 0; i < 3; ++i) {
            const float bx = c2.left + 16.0f + i * (bw + 8.0f);
            pill({bx, c2.top + 42, bx + bw, c2.top + 70}, vlbls[i], SetHitKind::DefaultView, i,
                 static_cast<int>(st->work.default_view) == i);
        }
        dc->DrawLine(D2D1::Point2F(c2.left + 16, c2.top + 82), D2D1::Point2F(c2.right - 16, c2.top + 82), b_bdr.Get(), 0.8f);
        txt(L"显示隐藏文件与系统隐藏文件夹", D2D1::RectF(c2.left + 16, c2.top + 92, c2.right - 74, c2.top + 116), st->f_body.Get(), b_txt.Get());
        toggle(c2.right - 58, c2.top + 93, st->work.show_hidden, SetHitKind::ToggleHidden);

        // Card 3: Default File Manager + Auto-Start + Desktop Shortcut
        const D2D1_RECT_F c3{cx, 302, cx + cw, 480};
        card(c3);
        txt(L"设为 Windows 默认文件管理器", D2D1::RectF(c3.left + 16, c3.top + 8, c3.right - 74, c3.top + 28), st->f_h2.Get(), b_txt.Get());
        txt(L"采用易失性内存注册表（REG_OPTION_VOLATILE），删掉程序重启即无痕还原",
            D2D1::RectF(c3.left + 16, c3.top + 29, c3.right - 74, c3.top + 48), st->f_small.Get(), b_mut.Get());
        toggle(c3.right - 58, c3.top + 16, st->is_default_fm, SetHitKind::ToggleDefaultFm);

        dc->DrawLine(D2D1::Point2F(c3.left + 16, c3.top + 56), D2D1::Point2F(c3.right - 16, c3.top + 56), b_bdr.Get(), 0.8f);
        txt(L"开机自动启动 Blink（静默驻留系统托盘）", D2D1::RectF(c3.left + 16, c3.top + 64, c3.right - 74, c3.top + 84), st->f_h2.Get(), b_txt.Get());
        txt(L"登录后静默驻留右下角托盘，不弹窗打扰，保持局域网共享与秒开体验",
            D2D1::RectF(c3.left + 16, c3.top + 85, c3.right - 74, c3.top + 104), st->f_small.Get(), b_mut.Get());
        toggle(c3.right - 58, c3.top + 72, st->is_autostart, SetHitKind::ToggleAutoStart);

        dc->DrawLine(D2D1::Point2F(c3.left + 16, c3.top + 114), D2D1::Point2F(c3.right - 16, c3.top + 114), b_bdr.Get(), 0.8f);
        txt(L"桌面快捷方式与程序本体位置", D2D1::RectF(c3.left + 16, c3.top + 122, c3.right - 156, c3.top + 142), st->f_h2.Get(), b_txt.Get());
        txt(L"在桌面生成干净的「Blink」快捷方式，并可选把本体移至固定目录",
            D2D1::RectF(c3.left + 16, c3.top + 144, c3.right - 156, c3.top + 164), st->f_small.Get(), b_mut.Get());
        pill({c3.right - 148, c3.top + 130, c3.right - 16, c3.top + 160}, L"创建桌面快捷方式…", SetHitKind::BtnCreateDesktopShortcut, 0, false);
    } else if (st->tab == 1) {
        txt(L"系统右键菜单管理", D2D1::RectF(cx, 16, cx + cw - 120, 42), st->f_title.Get(), b_txt.Get());
        pill({cx + cw - 110, 14, cx + cw - 36, 40}, L"↻ 刷新", SetHitKind::BtnRefreshCtxList, 0, false);
        txt(L"直接修改当前用户注册表开关（免管理员权限），同时对 Blink 与原生 Windows 资源管理器生效",
            D2D1::RectF(cx, 46, cx + cw, 64), st->f_small.Get(), b_mut.Get());

        if (!st->managed_ctx_loaded) {
            st->managed_ctx = EnumerateManagedContextMenuItems();
            st->managed_ctx_loaded = true;
        }

        const D2D1_RECT_F vp{cx, 70, cx + cw, foot_y - 12};
        card(vp);
        const float row_h = 40.0f;
        const float content_h = static_cast<float>(st->managed_ctx.size()) * row_h + 12.0f;
        const float vp_h = vp.bottom - vp.top;
        st->ctx_max_scroll = std::max(0.0f, content_h - vp_h);
        st->ctx_scroll_y = std::clamp(st->ctx_scroll_y, 0.0f, st->ctx_max_scroll);

        dc->PushAxisAlignedClip(vp, D2D1_ANTIALIAS_MODE_ALIASED);
        if (st->managed_ctx.empty()) {
            txt(L"未检测到可管理的第三方注册表右键菜单项",
                D2D1::RectF(vp.left + 16, vp.top + 20, vp.right - 16, vp.top + 48), st->f_body.Get(), b_mut.Get());
        } else {
            for (size_t i = 0; i < st->managed_ctx.size(); ++i) {
                const float ry = vp.top + 6.0f + static_cast<float>(i) * row_h - st->ctx_scroll_y;
                if (ry + row_h < vp.top || ry > vp.bottom) continue;
                const auto& item = st->managed_ctx[i];
                if (i > 0) {
                    dc->DrawLine(D2D1::Point2F(vp.left + 12, ry), D2D1::Point2F(vp.right - 12, ry), b_bdr.Get(), 0.6f);
                }
                bool drew_ic = false;
                if (!item.icon.empty()) {
                    ui::ComPtr<ID2D1Bitmap> bmp;
                    const D2D1_BITMAP_PROPERTIES bp = D2D1::BitmapProperties(
                        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
                    if (SUCCEEDED(dc->CreateBitmap(D2D1::SizeU(item.icon.width, item.icon.height),
                                                   item.icon.bgra.data(),
                                                   static_cast<UINT32>(item.icon.width) * 4u,
                                                   &bp, &bmp)) && bmp) {
                        dc->DrawBitmap(bmp.Get(), D2D1::RectF(vp.left + 14, ry + 12, vp.left + 30, ry + 28),
                                       1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                        drew_ic = true;
                    }
                }
                if (!drew_ic) {
                    txt(item.is_com_ext ? L"❖" : L"◆", D2D1::RectF(vp.left + 10, ry + 8, vp.left + 32, ry + 32),
                        st->f_center.Get(), b_mut.Get());
                }
                txt(item.label, D2D1::RectF(vp.left + 38, ry + 8, vp.right - 146, ry + 32),
                    st->f_body.Get(), item.enabled ? b_txt.Get() : b_mut.Get());
                const D2D1_RECT_F badge{vp.right - 138, ry + 10, vp.right - 74, ry + 30};
                dc->FillRoundedRectangle(D2D1::RoundedRect(badge, 5, 5), b_hov.Get());
                txt(item.category, badge, st->f_center.Get(), b_mut.Get());
                if (ry + 9.0f >= vp.top && ry + 31.0f <= vp.bottom) {
                    toggle(vp.right - 60, ry + 9.0f, item.enabled, SetHitKind::ToggleManagedCtx, static_cast<int>(i));
                }
            }
        }
        dc->PopAxisAlignedClip();
    } else if (st->tab == 2) {
        txt(L"左侧栏快捷入口管理", D2D1::RectF(cx, 16, cx + cw - 136, 42), st->f_title.Get(), b_txt.Get());
        pill({cx + cw - 130, 14, cx + cw - 36, 40}, L"恢复全部显示", SetHitKind::BtnResetSidebarPlaces, 0, false);
        txt(L"控制左侧栏常用位置的显示与隐藏，与左侧栏右键菜单实时双向同步",
            D2D1::RectF(cx, 46, cx + cw, 64), st->f_small.Get(), b_mut.Get());

        const D2D1_RECT_F c1{cx, 72, cx + cw, foot_y - 14};
        card(c1);
        static constexpr const wchar_t* kPlaceNames[] = {L"桌面", L"下载", L"文档", L"图片", L"音乐", L"视频", L"OneDrive"};
        static constexpr const wchar_t* kPlaceIcons[] = {L"▣", L"↓", L"▤", L"◫", L"♪", L"▶", L"☁"};
        for (int i = 0; i < 7; ++i) {
            const float ry = c1.top + 10.0f + i * 44.0f;
            if (ry + 40.0f > c1.bottom) break;
            if (i > 0) {
                dc->DrawLine(D2D1::Point2F(c1.left + 16, ry), D2D1::Point2F(c1.right - 16, ry), b_bdr.Get(), 0.7f);
            }
            const bool visible = !core::IsSidebarPlaceHidden(st->work, kPlaceNames[i]);
            txt(kPlaceIcons[i], D2D1::RectF(c1.left + 14, ry + 9, c1.left + 38, ry + 33), st->f_center.Get(), b_acc.Get());
            txt(kPlaceNames[i], D2D1::RectF(c1.left + 44, ry + 9, c1.right - 80, ry + 33),
                st->f_body.Get(), visible ? b_txt.Get() : b_mut.Get());
            toggle(c1.right - 60, ry + 11.0f, visible, SetHitKind::ToggleSidebarPlace, i);
        }
    } else if (st->tab == 3) {
        txt(L"快捷键与滚轮方案", D2D1::RectF(cx, 16, cx + cw - 136, 42), st->f_title.Get(), b_txt.Get());
        pill({cx + cw - 130, 14, cx + cw - 36, 40}, L"恢复全部默认", SetHitKind::BtnResetShortcuts, 0, false);

        // Top Global Hotkeys card (Blink Window + Blink QuickSearch Bar)
        const D2D1_RECT_F gh_r{cx, 50, cx + cw, 168};
        card(gh_r);
        txt(L"全局呼出 Blink 窗口", D2D1::RectF(gh_r.left + 16, gh_r.top + 8, gh_r.right - 210, gh_r.top + 30), st->f_h2.Get(), b_txt.Get());
        txt(L"任意界面一键唤出或新开 Blink 文件管理器窗口",
            D2D1::RectF(gh_r.left + 16, gh_r.top + 31, gh_r.right - 210, gh_r.top + 50), st->f_small.Get(), b_mut.Get());
        const std::wstring gh_lbl = st->capturing_global_summon
            ? L"请按下组合键…"
            : core::FormatShortcutText(st->work.global_summon_hotkey);
        pill({gh_r.right - 202, gh_r.top + 14, gh_r.right - 68, gh_r.top + 42}, gh_lbl,
             SetHitKind::GlobalSummonKeycap, 0, st->capturing_global_summon);
        toggle(gh_r.right - 58, gh_r.top + 17, st->work.global_summon_enabled, SetHitKind::ToggleGlobalSummon);

        dc->DrawLine(D2D1::Point2F(gh_r.left + 16, gh_r.top + 58), D2D1::Point2F(gh_r.right - 16, gh_r.top + 58), b_bdr.Get(), 0.7f);

        txt(L"全局呼出 Blink 瞬搜浮窗（类 Wox）", D2D1::RectF(gh_r.left + 16, gh_r.top + 66, gh_r.right - 210, gh_r.top + 88), st->f_h2.Get(), b_txt.Get());
        txt(L"随时秒搜应用与全盘文件，按 Tab 一键展开成完整 Blink 或定位所在目录",
            D2D1::RectF(gh_r.left + 16, gh_r.top + 89, gh_r.right - 210, gh_r.top + 110), st->f_small.Get(), b_mut.Get());
        const std::wstring qs_lbl = st->capturing_quick_search
            ? L"请按下组合键…"
            : core::FormatShortcutText(st->work.quick_search_hotkey);
        pill({gh_r.right - 202, gh_r.top + 74, gh_r.right - 68, gh_r.top + 102}, qs_lbl,
             SetHitKind::QuickSearchKeycap, 0, st->capturing_quick_search);
        toggle(gh_r.right - 58, gh_r.top + 77, st->work.quick_search_enabled, SetHitKind::ToggleQuickSearch);

        const D2D1_RECT_F wc_r{cx, 176, cx + cw, 250};
        card(wc_r);
        wchar_t zbuf[96]{};
        swprintf_s(zbuf, L"Ctrl + 滚轮 缩放视图大小（当前 %d%%，Ctrl+0 重置）",
                   static_cast<int>(st->work.view_zoom * 100.0f + 0.5f));
        txt(zbuf, D2D1::RectF(wc_r.left + 16, wc_r.top + 8, wc_r.right - 74, wc_r.top + 32), st->f_body.Get(), b_txt.Get());
        toggle(wc_r.right - 58, wc_r.top + 9, st->work.ctrl_wheel_zoom, SetHitKind::ToggleCtrlWheelZoom);
        dc->DrawLine(D2D1::Point2F(wc_r.left + 16, wc_r.top + 39), D2D1::Point2F(wc_r.right - 16, wc_r.top + 39), b_bdr.Get(), 0.7f);
        txt(L"Shift + 上下滚轮 切换查看方式（详细信息 ↔ 网格 ↔ 紧凑）",
            D2D1::RectF(wc_r.left + 16, wc_r.top + 46, wc_r.right - 74, wc_r.top + 70), st->f_body.Get(), b_txt.Get());
        toggle(wc_r.right - 58, wc_r.top + 47, st->work.shift_wheel_view, SetHitKind::ToggleShiftWheelView);

        const D2D1_RECT_F vp{cx, 258, cx + cw, foot_y - 12};
        card(vp);
        const auto& acts = core::AllShortcutActions();
        const float row_h = 36.0f;
        const float content_h = static_cast<float>(acts.size()) * row_h + 10.0f;
        st->key_max_scroll = std::max(0.0f, content_h - (vp.bottom - vp.top));
        st->key_scroll_y = std::clamp(st->key_scroll_y, 0.0f, st->key_max_scroll);

        dc->PushAxisAlignedClip(vp, D2D1_ANTIALIAS_MODE_ALIASED);
        for (size_t i = 0; i < acts.size(); ++i) {
            const float ry = vp.top + 5.0f + static_cast<float>(i) * row_h - st->key_scroll_y;
            if (ry + row_h < vp.top || ry > vp.bottom) continue;
            if (i > 0) {
                dc->DrawLine(D2D1::Point2F(vp.left + 14, ry), D2D1::Point2F(vp.right - 14, ry), b_bdr.Get(), 0.6f);
            }
            txt(acts[i].label, D2D1::RectF(vp.left + 16, ry + 6, vp.right - 164, ry + 30), st->f_body.Get(), b_txt.Get());
            const bool cap = (st->capturing_shortcut_idx == static_cast<int>(i));
            const std::wstring key_lbl = cap
                ? L"请按下快捷键…"
                : core::FormatShortcutText(core::ResolveShortcut(st->work, acts[i].id));
            if (ry + 4.0f >= vp.top && ry + 32.0f <= vp.bottom) {
                pill({vp.right - 154, ry + 4.0f, vp.right - 14, ry + 32.0f}, key_lbl,
                     SetHitKind::ShortcutKeycap, static_cast<int>(i), cap);
            }
        }
        dc->PopAxisAlignedClip();
    } else if (st->tab == 4) {
        txt(L"全盘索引与缓存管理", D2D1::RectF(cx, 16, cx + cw - 40, 42), st->f_title.Get(), b_txt.Get());

        const D2D1_RECT_F c1{cx, 52, cx + cw, 146};
        card(c1);
        txt(L"BLK6 全盘极速索引", D2D1::RectF(c1.left + 16, c1.top + 10, c1.right - 16, c1.top + 32), st->f_h2.Get(), b_txt.Get());
        const std::wstring idx_txt = st->cbs.index_status_text.empty() ? L"状态未知" : st->cbs.index_status_text;
        txt(L"当前状态：" + idx_txt, D2D1::RectF(c1.left + 16, c1.top + 34, c1.right - 180, c1.top + 56), st->f_small.Get(), b_mut.Get());
        pill({c1.left + 16, c1.top + 58, c1.left + 178, c1.top + 84}, L"⚡ 立即重建全盘索引", SetHitKind::BtnRebuildIndex, 0, true);

        const D2D1_RECT_F c2{cx, 156, cx + cw, 246};
        card(c2);
        txt(L"缩略图磁盘缓存", D2D1::RectF(c2.left + 16, c2.top + 10, c2.right - 16, c2.top + 32), st->f_h2.Get(), b_txt.Get());
        wchar_t cbuf[128]{};
        swprintf_s(cbuf, L"已缓存 %u 个缩略图 · 占用 %.2f MB",
                   st->thumb_stats.files, static_cast<double>(st->thumb_stats.bytes) / (1024.0 * 1024.0));
        txt(cbuf, D2D1::RectF(c2.left + 16, c2.top + 34, c2.right - 16, c2.top + 54), st->f_small.Get(), b_mut.Get());
        pill({c2.left + 16, c2.top + 56, c2.left + 164, c2.top + 82}, L"清理缩略图缓存", SetHitKind::BtnClearThumbCache, 0, false);

        const D2D1_RECT_F c3{cx, 256, cx + cw, foot_y - 12};
        card(c3);
        txt(L"远端小文件本地缓存（图片 / 文档秒开）", D2D1::RectF(c3.left + 16, c3.top + 10, c3.right - 16, c3.top + 32), st->f_h2.Get(), b_txt.Get());
        const std::wstring cur_dir = core::ResolveRemoteFileCacheDir(st->work);
        txt(L"缓存目录：" + cur_dir, D2D1::RectF(c3.left + 16, c3.top + 36, c3.right - 142, c3.top + 58), st->f_small.Get(), b_mut.Get());
        pill({c3.right - 134, c3.top + 33, c3.right - 72, c3.top + 59}, L"浏览…", SetHitKind::BtnPickRemoteCacheDir, 0, false);
        pill({c3.right - 66, c3.top + 33, c3.right - 14, c3.top + 59}, L"默认", SetHitKind::BtnResetRemoteCacheDir, 0, false);

        txt(L"保留天数", D2D1::RectF(c3.left + 16, c3.top + 70, c3.left + 84, c3.top + 94), st->f_small.Get(), b_mut.Get());
        static constexpr int kDays[] = {1, 3, 7};
        static constexpr const wchar_t* kDayLbls[] = {L"1 天", L"3 天", L"7 天"};
        for (int i = 0; i < 3; ++i) {
            pill({c3.left + 90.0f + i * 66.0f, c3.top + 68, c3.left + 150.0f + i * 66.0f, c3.top + 94},
                 kDayLbls[i], SetHitKind::RemoteCacheDays, kDays[i], st->work.remote_cache_days == kDays[i]);
        }

        txt(L"小文件上限", D2D1::RectF(c3.left + 16, c3.top + 106, c3.left + 84, c3.top + 130), st->f_small.Get(), b_mut.Get());
        static constexpr int kMbs[] = {20, 50, 100};
        static constexpr const wchar_t* kMbLbls[] = {L"20 MB", L"50 MB", L"100 MB"};
        for (int i = 0; i < 3; ++i) {
            pill({c3.left + 90.0f + i * 74.0f, c3.top + 104, c3.left + 158.0f + i * 74.0f, c3.top + 130},
                 kMbLbls[i], SetHitKind::RemoteCacheMaxMb, kMbs[i], st->work.remote_cache_max_mb == kMbs[i]);
        }

        wchar_t rbuf[128]{};
        swprintf_s(rbuf, L"当前已缓存 %u 个远端小文件 · 占用 %.2f MB（超期启动自动清理）",
                   st->remote_cache_stats.files, static_cast<double>(st->remote_cache_stats.bytes) / (1024.0 * 1024.0));
        txt(rbuf, D2D1::RectF(c3.left + 16, c3.top + 144, c3.right - 120, c3.top + 166), st->f_small.Get(), b_mut.Get());
        pill({c3.right - 110, c3.top + 140, c3.right - 14, c3.top + 166}, L"立即清理", SetHitKind::BtnClearRemoteFileCache, 0, false);
    } else {
        txt(L"关于 Blink", D2D1::RectF(cx, 14, cx + cw - 40, 40), st->f_title.Get(), b_txt.Get());

        // Semantic brushes for version freshness badges
        auto b_new_bg  = st->host.CreateBrush(p.is_dark ? core::ColorRgba{0.10f, 0.42f, 0.25f, 0.36f}
                                                        : core::ColorRgba{0.08f, 0.62f, 0.34f, 0.16f});
        auto b_new_fg  = st->host.CreateBrush(p.is_dark ? core::ColorRgba{0.34f, 0.92f, 0.60f, 1.0f}
                                                        : core::ColorRgba{0.06f, 0.50f, 0.26f, 1.0f});
        auto b_ok_bg   = st->host.CreateBrush(p.is_dark ? core::ColorRgba{0.16f, 0.38f, 0.56f, 0.30f}
                                                        : core::ColorRgba{0.12f, 0.48f, 0.78f, 0.14f});
        auto b_old_bg  = st->host.CreateBrush(p.is_dark ? core::ColorRgba{0.52f, 0.36f, 0.08f, 0.32f}
                                                        : core::ColorRgba{0.82f, 0.52f, 0.06f, 0.15f});
        auto b_old_fg  = st->host.CreateBrush(p.is_dark ? core::ColorRgba{0.96f, 0.76f, 0.34f, 1.0f}
                                                        : core::ColorRgba{0.68f, 0.40f, 0.04f, 1.0f});
        auto b_err_bg  = st->host.CreateBrush(p.is_dark ? core::ColorRgba{0.52f, 0.16f, 0.18f, 0.30f}
                                                        : core::ColorRgba{0.84f, 0.20f, 0.22f, 0.14f});

        // Brand, Selectable Update Channels & Simultaneous 3-Channel Version Comparison Card
        const D2D1_RECT_F c1{cx, 46, cx + cw, 250};
        card(c1);
        if (st->logo_bmp) {
            if (!p.is_dark) {
                auto b_badge = st->host.CreateBrush({0.09f, 0.11f, 0.16f, 0.90f});
                dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(c1.left + 14, c1.top + 10, c1.left + 62, c1.top + 58), 11, 11), b_badge.Get());
            }
            dc->DrawBitmap(st->logo_bmp.Get(), D2D1::RectF(c1.left + 17, c1.top + 13, c1.left + 59, c1.top + 55),
                           1.0f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
        }
        txt(L"Blink 文件管理器", D2D1::RectF(c1.left + 74, c1.top + 10, c1.right - 134, c1.top + 34), st->f_h2.Get(), b_txt.Get());
        txt(L"当前版本：v" + std::wstring(kAppVersion) + L"（C++20 · Direct2D · 零依赖单文件版）",
            D2D1::RectF(c1.left + 74, c1.top + 34, c1.right - 134, c1.top + 56), st->f_small.Get(), b_acc.Get());
        pill({c1.right - 122, c1.top + 18, c1.right - 14, c1.top + 48},
             st->upd_checking ? L"正在检测…" : L"↻ 检查更新", SetHitKind::BtnCheckUpdate, 0, true);

        dc->DrawLine(D2D1::Point2F(c1.left + 14, c1.top + 64), D2D1::Point2F(c1.right - 14, c1.top + 64), b_bdr.Get(), 0.8f);
        txt(L"可选更新渠道（点击切换默认渠道，点击检查更新同步探测三渠道当前最新版本与新旧）",
            D2D1::RectF(c1.left + 14, c1.top + 69, c1.right - 14, c1.top + 88), st->f_small.Get(), b_mut.Get());

        static constexpr const wchar_t* kChNames[3] = {L"GitHub", L"GitHub 镜像站", L"官网"};
        for (int ch = 0; ch < 3; ++ch) {
            const float ry = c1.top + 92.0f + ch * 36.0f;
            const D2D1_RECT_F row_r{c1.left + 12.0f, ry, c1.right - 12.0f, ry + 32.0f};
            const bool is_sel = (static_cast<int>(st->work.update_channel) == ch);
            const auto& cst = st->upd_report.channels[ch];
            const bool has_new = (!st->upd_checking && st->upd_has_probed &&
                                  cst.relation == UpdateVersionRelation::NewerAvailable && cst.result.ok);

            // Hit rect for channel selection excludes the trailing "立即更新" button when present
            const D2D1_RECT_F sel_hit_r{row_r.left, row_r.top, has_new ? (row_r.right - 78.0f) : row_r.right, row_r.bottom};
            const bool row_hov = hit(sel_hit_r, SetHitKind::SelectUpdateChannel, ch);

            if (is_sel) {
                dc->FillRoundedRectangle(D2D1::RoundedRect(row_r, 7, 7), b_asub.Get());
                dc->DrawRoundedRectangle(D2D1::RoundedRect(row_r, 7, 7), b_acc.Get(), 1.0f);
            } else {
                if (row_hov) dc->FillRoundedRectangle(D2D1::RoundedRect(row_r, 7, 7), b_hov.Get());
                dc->DrawRoundedRectangle(D2D1::RoundedRect(row_r, 7, 7), b_bdr.Get(), 0.7f);
            }

            // Radio button
            const float rad_cx = row_r.left + 16.0f;
            const float rad_cy = ry + 16.0f;
            dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(rad_cx, rad_cy), 6.5f, 6.5f),
                            is_sel ? b_acc.Get() : b_mut.Get(), 1.3f);
            if (is_sel) {
                dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(rad_cx, rad_cy), 3.6f, 3.6f), b_acc.Get());
            }

            std::wstring ch_lbl = kChNames[ch];
            if (is_sel) ch_lbl += L" · 默认";
            txt(ch_lbl, D2D1::RectF(row_r.left + 30.0f, ry + 5.0f, row_r.left + 176.0f, ry + 27.0f),
                st->f_body.Get(), is_sel ? b_acc.Get() : b_txt.Get());

            // Trailing version & new/old freshness status right behind each channel
            IDWriteTextFormat* fmt_r = st->f_right ? st->f_right.Get() : st->f_small.Get();
            IDWriteTextFormat* fmt_b = st->f_badge ? st->f_badge.Get() : st->f_center.Get();
            if (st->upd_checking || cst.relation == UpdateVersionRelation::Checking) {
                txt(L"正在检测…", D2D1::RectF(row_r.left + 180.0f, ry + 6.0f, row_r.right - 12.0f, ry + 26.0f),
                    fmt_r, b_acc.Get());
            } else if (!st->upd_has_probed || cst.relation == UpdateVersionRelation::Unknown) {
                txt(L"点击上方检查更新", D2D1::RectF(row_r.left + 180.0f, ry + 6.0f, row_r.right - 12.0f, ry + 26.0f),
                    fmt_r, b_mut.Get());
            } else if (cst.relation == UpdateVersionRelation::NewerAvailable && cst.result.ok) {
                const std::wstring ver_txt = L"最新 v" + cst.result.latest_version;
                txt(ver_txt, D2D1::RectF(row_r.left + 176.0f, ry + 6.0f, row_r.right - 152.0f, ry + 26.0f),
                    fmt_r, b_new_fg.Get());
                const D2D1_RECT_F badge_r{row_r.right - 146.0f, ry + 5.5f, row_r.right - 80.0f, ry + 26.5f};
                dc->FillRoundedRectangle(D2D1::RoundedRect(badge_r, 5, 5), b_new_bg.Get());
                txt(L"发现新版", badge_r, fmt_b, b_new_fg.Get());
                pill({row_r.right - 74.0f, ry + 4.5f, row_r.right - 8.0f, ry + 27.5f},
                     L"立即更新", SetHitKind::BtnUpdateFromChannel, ch, true);
            } else if (cst.relation == UpdateVersionRelation::UpToDate && cst.result.ok) {
                const std::wstring ver_txt = L"最新 v" + cst.result.latest_version;
                txt(ver_txt, D2D1::RectF(row_r.left + 176.0f, ry + 6.0f, row_r.right - 84.0f, ry + 26.0f),
                    fmt_r, b_txt.Get());
                const D2D1_RECT_F badge_r{row_r.right - 78.0f, ry + 5.5f, row_r.right - 8.0f, ry + 26.5f};
                dc->FillRoundedRectangle(D2D1::RoundedRect(badge_r, 5, 5), b_ok_bg.Get());
                txt(L"已是最新", badge_r, fmt_b, b_acc.Get());
            } else if (cst.relation == UpdateVersionRelation::OlderThanCurrent && cst.result.ok) {
                const std::wstring ver_txt = L"最新 v" + cst.result.latest_version;
                txt(ver_txt, D2D1::RectF(row_r.left + 176.0f, ry + 6.0f, row_r.right - 84.0f, ry + 26.0f),
                    fmt_r, b_mut.Get());
                const D2D1_RECT_F badge_r{row_r.right - 78.0f, ry + 5.5f, row_r.right - 8.0f, ry + 26.5f};
                dc->FillRoundedRectangle(D2D1::RoundedRect(badge_r, 5, 5), b_old_bg.Get());
                txt(L"旧于当前", badge_r, fmt_b, b_old_fg.Get());
            } else {
                std::wstring err_s = cst.result.error.empty() ? L"无法连接" : cst.result.error;
                if (err_s.size() > 16) err_s = err_s.substr(0, 16) + L"…";
                txt(err_s, D2D1::RectF(row_r.left + 176.0f, ry + 6.0f, row_r.right - 84.0f, ry + 26.0f),
                    fmt_r, b_mut.Get());
                const D2D1_RECT_F badge_r{row_r.right - 78.0f, ry + 5.5f, row_r.right - 8.0f, ry + 26.5f};
                dc->FillRoundedRectangle(D2D1::RoundedRect(badge_r, 5, 5), b_err_bg.Get());
                txt(L"暂不可用", badge_r, fmt_b, b_red.Get());
            }
        }

        // Author & Contact Card
        const D2D1_RECT_F c2{cx, 258, cx + cw, 382};
        card(c2);
        txt(L"开发者信息", D2D1::RectF(c2.left + 16, c2.top + 10, c2.right - 16, c2.top + 32), st->f_h2.Get(), b_txt.Get());
        txt(L"网名", D2D1::RectF(c2.left + 16, c2.top + 38, c2.left + 88, c2.top + 58), st->f_small.Get(), b_mut.Get());
        txt(L"CreeperOF / OFEOFAGF", D2D1::RectF(c2.left + 92, c2.top + 36, c2.right - 16, c2.top + 58), st->f_body.Get(), b_txt.Get());

        txt(L"QQ", D2D1::RectF(c2.left + 16, c2.top + 66, c2.left + 88, c2.top + 88), st->f_small.Get(), b_mut.Get());
        txt(L"3477349297", D2D1::RectF(c2.left + 92, c2.top + 64, c2.right - 110, c2.top + 88), st->f_body.Get(), b_txt.Get());
        pill({c2.right - 102, c2.top + 62, c2.right - 16, c2.top + 88}, L"复制 QQ", SetHitKind::BtnCopyQq, 0, false);

        txt(L"Bilibili", D2D1::RectF(c2.left + 16, c2.top + 96, c2.left + 88, c2.top + 118), st->f_small.Get(), b_mut.Get());
        txt(L"https://space.bilibili.com/326214", D2D1::RectF(c2.left + 92, c2.top + 95, c2.right - 118, c2.top + 118), st->f_small.Get(), b_acc.Get());
        pill({c2.right - 110, c2.top + 92, c2.right - 16, c2.top + 118}, L"访问主页 ↗", SetHitKind::BtnOpenBilibili, 0, true);

        // Full Diagnostic Logger & UI Freeze Watchdog Card
        const D2D1_RECT_F c3{cx, 390, cx + cw, 482};
        card(c3);
        txt(L"全量运行与网络诊断日志（含 500ms 卡死看门狗）",
            D2D1::RectF(c3.left + 16, c3.top + 10, c3.right - 72, c3.top + 32), st->f_h2.Get(), b_txt.Get());
        toggle(c3.right - 58, c3.top + 10, st->work.full_debug_log, SetHitKind::ToggleFullDebugLog);
        txt(L"开启后完整记录每步 UI / SFTP / WebDAV / WinFsp 调用与返回耗时，卡死时自动落盘精确现场",
            D2D1::RectF(c3.left + 16, c3.top + 34, c3.right - 16, c3.top + 54), st->f_small.Get(), b_mut.Get());
        pill({c3.left + 16, c3.top + 58, c3.left + 148, c3.top + 84}, L"打开日志目录 ↗", SetHitKind::BtnOpenLogDir, 0, false);
        pill({c3.left + 158, c3.top + 58, c3.left + 298, c3.top + 84}, L"复制最新日志路径", SetHitKind::BtnCopyLogPath, 0, false);
    }

    // Bottom footer
    dc->DrawLine(D2D1::Point2F(rail_w, foot_y), D2D1::Point2F(W, foot_y), b_bdr.Get(), 1.0f);
    if (!st->toast.empty()) {
        txt(st->toast, D2D1::RectF(cx, foot_y + 14, W - 210, H - 10), st->f_small.Get(), b_acc.Get());
    }
    pill({W - 202, foot_y + 12, W - 114, foot_y + 44}, L"关闭", SetHitKind::BtnCancel, 0, false);
    pill({W - 104, foot_y + 12, W - 18, foot_y + 44}, L"保存", SetHitKind::BtnSave, 0, true);
    st->host.EndDraw(true);
}

LRESULT CALLBACK SettingsDlgProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = reinterpret_cast<SettingsDlgState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
        case WM_NCCALCSIZE:
            return wp ? 0 : DefWindowProcW(hwnd, msg, wp, lp);
        case WM_NCACTIVATE:
            return DefWindowProcW(hwnd, msg, TRUE, lp);
        case WM_NCHITTEST: {
            if (!st) return HTCLIENT;
            POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            ScreenToClient(hwnd, &pt);
            const float sc = 96.0f / st->host.Dpi();
            const float x = pt.x * sc, y = pt.y * sc;
            if (y < 44.0f) {
                for (const auto& h : st->hits) {
                    if (x >= h.r.left && x <= h.r.right && y >= h.r.top && y <= h.r.bottom) return HTCLIENT;
                }
                return HTCAPTION;
            }
            return HTCLIENT;
        }
        case WM_MOUSEMOVE:
            if (st) {
                const float sc = 96.0f / st->host.Dpi();
                const float x = GET_X_LPARAM(lp) * sc, y = GET_Y_LPARAM(lp) * sc;
                int hov = -1;
                for (int i = static_cast<int>(st->hits.size()) - 1; i >= 0; --i) {
                    const auto& r = st->hits[static_cast<size_t>(i)].r;
                    if (x >= r.left && x <= r.right && y >= r.top && y <= r.bottom) { hov = i; break; }
                }
                if (hov != st->hover_idx) { st->hover_idx = hov; RenderSettingsDlg(st); }
            }
            return 0;
        case WM_LBUTTONUP:
            if (st) {
                const float sc = 96.0f / st->host.Dpi();
                const float x = GET_X_LPARAM(lp) * sc, y = GET_Y_LPARAM(lp) * sc;
                for (int i = static_cast<int>(st->hits.size()) - 1; i >= 0; --i) {
                    const auto h = st->hits[static_cast<size_t>(i)];
                    if (x < h.r.left || x > h.r.right || y < h.r.top || y > h.r.bottom) continue;
                    switch (h.kind) {
                        case SetHitKind::CaptionClose:
                        case SetHitKind::BtnCancel:
                            st->done = true; DestroyWindow(hwnd); return 0;
                        case SetHitKind::BtnSave:
                            st->accepted = true;
                            ApplyLive(st);
                            st->toast = L"✓ 已保存并应用设置";
                            RenderSettingsDlg(st);
                            return 0;
                        case SetHitKind::TabNav:
                            st->capturing_shortcut_idx = -1;
                            st->capturing_global_summon = false;
                            st->tab = h.param; RenderSettingsDlg(st); return 0;
                        case SetHitKind::BtnRefreshCtxList:
                            st->managed_ctx = EnumerateManagedContextMenuItems();
                            st->managed_ctx_loaded = true;
                            st->toast = L"已刷新系统右键菜单列表";
                            RenderSettingsDlg(st);
                            return 0;
                        case SetHitKind::ToggleManagedCtx:
                            if (h.param >= 0 && h.param < static_cast<int>(st->managed_ctx.size())) {
                                auto& it = st->managed_ctx[static_cast<size_t>(h.param)];
                                std::wstring ctx_msg;
                                if (SetManagedContextMenuItemEnabled(it, !it.enabled, &ctx_msg)) {
                                    it.enabled = !it.enabled;
                                }
                                st->toast = ctx_msg;
                                RenderSettingsDlg(st);
                            }
                            return 0;
                        case SetHitKind::ToggleSidebarPlace: {
                            static constexpr const wchar_t* kPlaceNames[] = {L"桌面", L"下载", L"文档", L"图片", L"音乐", L"视频", L"OneDrive"};
                            if (h.param >= 0 && h.param < 7) {
                                const bool cur_hidden = core::IsSidebarPlaceHidden(st->work, kPlaceNames[h.param]);
                                core::SetSidebarPlaceHidden(st->work, kPlaceNames[h.param], !cur_hidden);
                                ApplyLive(st);
                                st->toast = cur_hidden
                                    ? (L"已显示左侧栏入口：" + std::wstring(kPlaceNames[h.param]))
                                    : (L"已隐藏左侧栏入口：" + std::wstring(kPlaceNames[h.param]));
                                RenderSettingsDlg(st);
                            }
                            return 0;
                        }
                        case SetHitKind::BtnResetSidebarPlaces:
                            st->work.hidden_places.clear();
                            ApplyLive(st);
                            st->toast = L"已恢复全部左侧栏快捷入口";
                            RenderSettingsDlg(st);
                            return 0;
                        case SetHitKind::ToggleGlobalSummon:
                            st->work.global_summon_enabled = !st->work.global_summon_enabled;
                            st->capturing_global_summon = false;
                            ApplyLive(st);
                            st->toast = st->work.global_summon_enabled
                                ? (L"已开启全局呼出快捷键：" + core::FormatShortcutText(st->work.global_summon_hotkey))
                                : L"已关闭全局呼出快捷键";
                            RenderSettingsDlg(st);
                            return 0;
                        case SetHitKind::GlobalSummonKeycap:
                            st->capturing_shortcut_idx = -1;
                            st->capturing_quick_search = false;
                            st->capturing_global_summon = !st->capturing_global_summon;
                            st->toast = st->capturing_global_summon
                                ? L"请按下包含 Ctrl/Alt/Shift 的全局组合键（按 Esc 取消）"
                                : L"";
                            RenderSettingsDlg(st);
                            return 0;
                        case SetHitKind::ToggleQuickSearch:
                            st->work.quick_search_enabled = !st->work.quick_search_enabled;
                            st->capturing_quick_search = false;
                            ApplyLive(st);
                            st->toast = st->work.quick_search_enabled
                                ? (L"已开启全局瞬搜快捷键：" + core::FormatShortcutText(st->work.quick_search_hotkey))
                                : L"已关闭全局瞬搜快捷键";
                            RenderSettingsDlg(st);
                            return 0;
                        case SetHitKind::QuickSearchKeycap:
                            st->capturing_shortcut_idx = -1;
                            st->capturing_global_summon = false;
                            st->capturing_quick_search = !st->capturing_quick_search;
                            st->toast = st->capturing_quick_search
                                ? L"请按下包含 Ctrl/Alt/Shift 的瞬搜全局组合键（按 Esc 取消）"
                                : L"";
                            RenderSettingsDlg(st);
                            return 0;
                        case SetHitKind::ToggleCtrlWheelZoom:
                            st->work.ctrl_wheel_zoom = !st->work.ctrl_wheel_zoom;
                            ApplyLive(st);
                            RenderSettingsDlg(st);
                            return 0;
                        case SetHitKind::ToggleShiftWheelView:
                            st->work.shift_wheel_view = !st->work.shift_wheel_view;
                            ApplyLive(st);
                            RenderSettingsDlg(st);
                            return 0;
                        case SetHitKind::ShortcutKeycap:
                            st->capturing_global_summon = false;
                            st->capturing_shortcut_idx = (st->capturing_shortcut_idx == h.param) ? -1 : h.param;
                            st->toast = (st->capturing_shortcut_idx >= 0) ? L"请直接按下新的组合键（按 Esc 取消）" : L"";
                            RenderSettingsDlg(st);
                            return 0;
                        case SetHitKind::BtnResetShortcuts:
                            st->work.shortcuts.clear();
                            st->work.global_summon_enabled = true;
                            st->work.global_summon_hotkey = {'E', false, true, true};
                            st->work.quick_search_enabled = true;
                            st->work.quick_search_hotkey = {VK_SPACE, false, false, true};
                            st->work.ctrl_wheel_zoom = true;
                            st->work.shift_wheel_view = true;
                            st->work.view_zoom = 1.0f;
                            ApplyLive(st);
                            st->capturing_shortcut_idx = -1;
                            st->capturing_global_summon = false;
                            st->capturing_quick_search = false;
                            st->toast = L"已恢复全部默认快捷键（窗口 Alt+Shift+E，瞬搜 Alt+Space）";
                            RenderSettingsDlg(st);
                            return 0;
                        case SetHitKind::CloseAction:
                            st->work.close_action = h.param; ApplyLive(st); RenderSettingsDlg(st); return 0;
                        case SetHitKind::DefaultView:
                            st->work.default_view = static_cast<core::ViewMode>(h.param); ApplyLive(st); RenderSettingsDlg(st); return 0;
                        case SetHitKind::ToggleHidden:
                            st->work.show_hidden = !st->work.show_hidden; ApplyLive(st); RenderSettingsDlg(st); return 0;
                        case SetHitKind::ToggleDefaultFm:
                            if (st->cbs.on_toggle_default_fm) {
                                std::wstring msg_out;
                                st->is_default_fm = st->cbs.on_toggle_default_fm(!st->is_default_fm, &msg_out);
                                st->toast = msg_out;
                            }
                            RenderSettingsDlg(st);
                            return 0;
                        case SetHitKind::ToggleAutoStart:
                            if (st->cbs.on_toggle_autostart) {
                                std::wstring msg_out;
                                st->is_autostart = st->cbs.on_toggle_autostart(!st->is_autostart, &msg_out);
                                st->toast = msg_out;
                            }
                            RenderSettingsDlg(st);
                            return 0;
                        case SetHitKind::BtnClearThumbCache:
                            ClearDiskThumbCache();
                            st->thumb_stats = MeasureThumbCache();
                            st->toast = L"已清空全部远端与内存缩略图缓存";
                            RenderSettingsDlg(st);
                            return 0;
                        case SetHitKind::BtnPickRemoteCacheDir: {
                            std::wstring picked;
                            if (ShowBlinkFolderPicker(hwnd, st->work.theme, st->pal, picked, L"选择远端小文件缓存目录") && !picked.empty()) {
                                st->work.remote_cache_dir = picked;
                                st->remote_cache_stats = MeasureDirFiles(picked);
                                ApplyLive(st);
                                st->toast = L"已更新远端缓存目录";
                                RenderSettingsDlg(st);
                            }
                            return 0;
                        }
                        case SetHitKind::BtnResetRemoteCacheDir:
                            st->work.remote_cache_dir.clear();
                            st->remote_cache_stats = MeasureDirFiles(core::ResolveRemoteFileCacheDir(st->work));
                            ApplyLive(st);
                            st->toast = L"已恢复默认远端缓存目录";
                            RenderSettingsDlg(st);
                            return 0;
                        case SetHitKind::RemoteCacheDays:
                            st->work.remote_cache_days = h.param;
                            ApplyLive(st);
                            st->toast = L"已设置远端缓存保留 " + std::to_wstring(h.param) + L" 天";
                            RenderSettingsDlg(st);
                            return 0;
                        case SetHitKind::RemoteCacheMaxMb:
                            st->work.remote_cache_max_mb = h.param;
                            ApplyLive(st);
                            st->toast = L"已设置仅缓存 ≤ " + std::to_wstring(h.param) + L" MB 的远端小文件";
                            RenderSettingsDlg(st);
                            return 0;
                        case SetHitKind::BtnClearRemoteFileCache:
                            ClearDirFiles(core::ResolveRemoteFileCacheDir(st->work));
                            remote::ClearRemotePreviewCache();
                            remote::PruneInvalidSavedRemoteFiles();
                            st->remote_cache_stats = MeasureDirFiles(core::ResolveRemoteFileCacheDir(st->work));
                            st->toast = L"已清理全部远端文件缓存与预览临时缓存";
                            RenderSettingsDlg(st);
                            return 0;
                        case SetHitKind::BtnRebuildIndex: {
                            auto cb = st->cbs.on_rebuild_index;
                            st->accepted = true;
                            if (st->out) *st->out = st->work;
                            st->done = true; DestroyWindow(hwnd);
                            if (cb) cb();
                            return 0;
                        }
                        case SetHitKind::BtnOpenAppearance: {
                            auto cb = st->cbs.on_open_appearance;
                            st->accepted = true;
                            if (st->out) *st->out = st->work;
                            st->done = true; DestroyWindow(hwnd);
                            if (cb) cb();
                            return 0;
                        }
                        case SetHitKind::BtnOpenShare: {
                            auto cb = st->cbs.on_open_share_center;
                            st->accepted = true;
                            if (st->out) *st->out = st->work;
                            st->done = true; DestroyWindow(hwnd);
                            if (cb) cb();
                            return 0;
                        }
                        case SetHitKind::BtnCopyQq: {
                            const wchar_t* qq = L"3477349297";
                            if (OpenClipboard(hwnd)) {
                                EmptyClipboard();
                                const size_t bytes = (wcslen(qq) + 1) * sizeof(wchar_t);
                                if (HGLOBAL hg = GlobalAlloc(GMEM_MOVEABLE, bytes)) {
                                    if (void* ptr = GlobalLock(hg)) {
                                        std::memcpy(ptr, qq, bytes);
                                        GlobalUnlock(hg);
                                        if (!SetClipboardData(CF_UNICODETEXT, hg)) GlobalFree(hg);
                                    } else GlobalFree(hg);
                                }
                                CloseClipboard();
                            }
                            st->toast = L"已复制 QQ 号：3477349297";
                            RenderSettingsDlg(st);
                            return 0;
                        }
                        case SetHitKind::BtnOpenBilibili:
                            ShellExecuteW(hwnd, L"open", L"https://space.bilibili.com/326214", nullptr, nullptr, SW_SHOWNORMAL);
                            st->toast = L"已在浏览器打开 Bilibili 主页";
                            RenderSettingsDlg(st);
                            return 0;
                        case SetHitKind::ToggleFullDebugLog:
                            st->work.full_debug_log = !st->work.full_debug_log;
                            core::SetFullLogEnabled(st->work.full_debug_log);
                            st->toast = st->work.full_debug_log
                                ? L"已开启全量诊断日志（立即生效，日志位于 LocalAppData\\BlinkV2\\logs）"
                                : L"已关闭全量诊断日志";
                            break;
                        case SetHitKind::BtnOpenLogDir: {
                            const std::wstring dir = core::GetLogDirectory();
                            if (!dir.empty()) {
                                CreateDirectoryW(dir.c_str(), nullptr);
                                ShellExecuteW(hwnd, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                            }
                            break;
                        }
                        case SetHitKind::BtnCopyLogPath: {
                            const std::wstring lp_path = core::GetCurrentLogFilePath();
                            const std::wstring copy_s = lp_path.empty() ? core::GetLogDirectory() : lp_path;
                            if (!copy_s.empty() && OpenClipboard(hwnd)) {
                                EmptyClipboard();
                                const size_t bytes = (copy_s.size() + 1) * sizeof(wchar_t);
                                if (HGLOBAL hg = GlobalAlloc(GMEM_MOVEABLE, bytes)) {
                                    std::memcpy(GlobalLock(hg), copy_s.c_str(), bytes);
                                    GlobalUnlock(hg);
                                    SetClipboardData(CF_UNICODETEXT, hg);
                                }
                                CloseClipboard();
                                st->toast = L"已复制日志路径：" + copy_s;
                            }
                            break;
                        }
                        case SetHitKind::SelectUpdateChannel:
                            if (h.param >= 0 && h.param <= 2) {
                                st->work.update_channel = static_cast<core::UpdateChannel>(h.param);
                                st->upd_report.preferred_channel = st->work.update_channel;
                                ApplyLive(st);
                                st->toast = std::wstring(L"已切换默认更新渠道为：") +
                                            core::UpdateChannelDisplayName(st->work.update_channel);
                                RenderSettingsDlg(st);
                            }
                            return 0;
                        case SetHitKind::BtnUpdateFromChannel:
                            if (h.param >= 0 && h.param <= 2) {
                                const auto& cst = st->upd_report.channels[h.param];
                                if (cst.result.ok && st->cbs.on_install_channel_update) {
                                    auto cb = st->cbs.on_install_channel_update;
                                    const UpdateCheckResult info = cst.result;
                                    cb(info);
                                }
                            }
                            return 0;
                        case SetHitKind::BtnCheckUpdate:
                            if (!st->upd_checking) {
                                st->upd_checking = true;
                                for (int ch = 0; ch < 3; ++ch) {
                                    st->upd_report.channels[ch].channel = static_cast<core::UpdateChannel>(ch);
                                    st->upd_report.channels[ch].relation = UpdateVersionRelation::Checking;
                                }
                                st->toast = L"正在同步检测 GitHub / GitHub 镜像站 / 官网 三个渠道的最新版本…";
                                SetTimer(hwnd, kTimerSettingsUpdTimeout, 12000, nullptr);
                                RenderSettingsDlg(st);
                                if (st->cbs.on_check_update) st->cbs.on_check_update();
                            }
                            return 0;
                        case SetHitKind::BtnCreateDesktopShortcut:
                            if (st->cbs.on_create_desktop_shortcut) st->cbs.on_create_desktop_shortcut();
                            return 0;
                        default: break;
                    }
                }
            }
            return 0;
        case WM_MOUSEWHEEL:
            if (st) {
                const int delta = GET_WHEEL_DELTA_WPARAM(wp);
                const float step = -static_cast<float>(delta) / 120.0f * 64.0f;
                if (st->tab == 1 && st->ctx_max_scroll > 0.0f) {
                    st->ctx_scroll_y = std::clamp(st->ctx_scroll_y + step, 0.0f, st->ctx_max_scroll);
                    RenderSettingsDlg(st);
                } else if (st->tab == 3 && st->key_max_scroll > 0.0f) {
                    st->key_scroll_y = std::clamp(st->key_scroll_y + step, 0.0f, st->key_max_scroll);
                    RenderSettingsDlg(st);
                }
            }
            return 0;
        case WM_SYSKEYDOWN:
        case WM_KEYDOWN:
            if (st && (st->capturing_global_summon || st->capturing_quick_search || st->capturing_shortcut_idx >= 0)) {
                if (wp == VK_ESCAPE) {
                    st->capturing_shortcut_idx = -1;
                    st->capturing_global_summon = false;
                    st->capturing_quick_search = false;
                    st->toast = L"已取消快捷键录制";
                    RenderSettingsDlg(st);
                    return 0;
                }
                if (wp == VK_CONTROL || wp == VK_SHIFT || wp == VK_MENU ||
                    wp == VK_LCONTROL || wp == VK_RCONTROL || wp == VK_LSHIFT || wp == VK_RSHIFT ||
                    wp == VK_LMENU || wp == VK_RMENU || wp == VK_LWIN || wp == VK_RWIN) {
                    return 0;
                }
                core::ShortcutBinding nb;
                nb.vk = static_cast<uint32_t>(wp);
                nb.ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
                nb.shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
                nb.alt = (GetKeyState(VK_MENU) & 0x8000) != 0;
                if (st->capturing_global_summon) {
                    if (!nb.ctrl && !nb.shift && !nb.alt) {
                        st->toast = L"全局快捷键必须至少包含 Ctrl / Alt / Shift 之一";
                        RenderSettingsDlg(st);
                        return 0;
                    }
                    st->work.global_summon_hotkey = nb;
                    st->work.global_summon_enabled = true;
                    st->capturing_global_summon = false;
                    ApplyLive(st);
                    st->toast = L"已更新全局呼出快捷键为 " + core::FormatShortcutText(nb);
                    RenderSettingsDlg(st);
                    return 0;
                }
                if (st->capturing_quick_search) {
                    if (!nb.ctrl && !nb.shift && !nb.alt) {
                        st->toast = L"全局瞬搜快捷键必须至少包含 Ctrl / Alt / Shift 之一";
                        RenderSettingsDlg(st);
                        return 0;
                    }
                    st->work.quick_search_hotkey = nb;
                    st->work.quick_search_enabled = true;
                    st->capturing_quick_search = false;
                    ApplyLive(st);
                    st->toast = L"已更新全局瞬搜快捷键为 " + core::FormatShortcutText(nb);
                    RenderSettingsDlg(st);
                    return 0;
                }
                const auto& acts = core::AllShortcutActions();
                if (st->capturing_shortcut_idx < static_cast<int>(acts.size())) {
                    const auto& meta = acts[static_cast<size_t>(st->capturing_shortcut_idx)];
                    st->work.shortcuts[meta.id] = nb;
                    ApplyLive(st);
                    st->toast = std::wstring(L"已更新「") + meta.label + L"」为 " + core::FormatShortcutText(nb);
                }
                st->capturing_shortcut_idx = -1;
                RenderSettingsDlg(st);
                return 0;
            }
            if (msg == WM_KEYDOWN && wp == VK_ESCAPE && st) { st->done = true; DestroyWindow(hwnd); return 0; }
            break;
        case WM_TIMER:
            if (wp == kTimerSettingsUpdTimeout && st) {
                KillTimer(hwnd, kTimerSettingsUpdTimeout);
                st->upd_checking = false;
                st->upd_has_probed = true;
                for (int ch = 0; ch < 3; ++ch) {
                    if (st->upd_report.channels[ch].relation == UpdateVersionRelation::Checking) {
                        st->upd_report.channels[ch].relation = UpdateVersionRelation::CheckFailed;
                        st->upd_report.channels[ch].result.ok = false;
                        st->upd_report.channels[ch].result.error = L"响应超时";
                    }
                }
                st->toast = L"检查更新超时（12 秒内未收到部分服务器响应）";
                RenderSettingsDlg(st);
                return 0;
            }
            break;
        case WM_PAINT: {
            PAINTSTRUCT ps{}; BeginPaint(hwnd, &ps);
            if (st) RenderSettingsDlg(st);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_ERASEBKGND: return 1;
        case WM_CLOSE:
            if (st) st->done = true;
            DestroyWindow(hwnd);
            return 0;
        case WM_NCDESTROY:
            if (g_settings_hwnd == hwnd) g_settings_hwnd = nullptr;
            if (st && st->modeless) {
                SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
                delete st;
            }
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace

void SyncSettingsDialogTheme(const core::ThemeConfig& theme, const core::ThemePalette& palette) {
    if (!g_settings_hwnd || !IsWindow(g_settings_hwnd)) return;
    if (auto* st = reinterpret_cast<SettingsDlgState*>(GetWindowLongPtrW(g_settings_hwnd, GWLP_USERDATA))) {
        st->work.theme = theme;
        st->pal = palette;
        st->host.ApplyWindowBackdrop(g_settings_hwnd, theme.backdrop, palette.is_dark,
                                     theme.glass_intensity, theme.surface_opacity);
        RenderSettingsDlg(st);
    }
}

void SetSettingsDialogToast(const std::wstring& msg) {
    if (!g_settings_hwnd || !IsWindow(g_settings_hwnd)) return;
    KillTimer(g_settings_hwnd, kTimerSettingsUpdTimeout);
    if (auto* st = reinterpret_cast<SettingsDlgState*>(GetWindowLongPtrW(g_settings_hwnd, GWLP_USERDATA))) {
        st->upd_checking = false;
        st->toast = msg;
        RenderSettingsDlg(st);
    }
}

void SetSettingsDialogUpdateReport(const MultiChannelUpdateReport& report) {
    g_last_upd_report = report;
    g_has_last_upd_report = true;
    if (!g_settings_hwnd || !IsWindow(g_settings_hwnd)) return;
    KillTimer(g_settings_hwnd, kTimerSettingsUpdTimeout);
    if (auto* st = reinterpret_cast<SettingsDlgState*>(GetWindowLongPtrW(g_settings_hwnd, GWLP_USERDATA))) {
        st->upd_report = report;
        st->upd_checking = false;
        st->upd_has_probed = true;
        RenderSettingsDlg(st);
    }
}

void CloseSettingsDialogIfOpen() {
    if (g_settings_hwnd && IsWindow(g_settings_hwnd)) {
        DestroyWindow(g_settings_hwnd);
    }
    g_settings_hwnd = nullptr;
}

void OpenModelessSettingsDialog(
    HWND owner,
    const core::AppSettings& settings,
    const core::ThemePalette& palette,
    const SettingsDialogCallbacks& cbs) {
    if (g_settings_hwnd && IsWindow(g_settings_hwnd)) {
        ShowWindow(g_settings_hwnd, SW_RESTORE);
        SetForegroundWindow(g_settings_hwnd);
        return;
    }

    HINSTANCE inst = GetModuleHandleW(nullptr);
    static bool reg = false;
    if (!reg) {
        WNDCLASSEXW wc{sizeof(wc)};
        wc.style = CS_HREDRAW | CS_VREDRAW;
        wc.lpfnWndProc = SettingsDlgProc;
        wc.hInstance = inst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hIcon = static_cast<HICON>(LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, 32, 32, LR_DEFAULTCOLOR));
        wc.lpszClassName = L"BlinkV2SettingsGlassDlg";
        RegisterClassExW(&wc);
        reg = true;
    }

    auto* st = new SettingsDlgState();
    st->work = settings;
    st->out = nullptr;
    st->modeless = true;
    st->pal = palette;
    st->cbs = cbs;
    st->is_default_fm = cbs.is_default_fm;
    st->is_autostart = cbs.is_autostart;
    st->thumb_stats = MeasureThumbCache();
    if (g_has_last_upd_report) {
        st->upd_report = g_last_upd_report;
        st->upd_has_probed = true;
    }

    const UINT dpi_u = owner ? GetDpiForWindow(owner) : 96u;
    const float sc = static_cast<float>(dpi_u) / 96.0f;
    const int w = static_cast<int>(700.0f * sc);
    const int h = static_cast<int>(548.0f * sc);
    RECT orc{};
    if (owner && GetWindowRect(owner, &orc)) {
        // offset slightly so both Blink and Settings Center are visible side-by-side
    } else {
        orc = {100, 100, 1100, 760};
    }
    const int x = orc.left + ((orc.right - orc.left) - w) / 2 + 24;
    const int y = orc.top + ((orc.bottom - orc.top) - h) / 2 + 20;

    // Independent top-level window (hWndParent = nullptr) so Blink stays 100% interactive!
    // Strip WS_SYSMENU so Win11 DWM never draws duplicate native _ / □ / × over our custom close button!
    const DWORD style = (WS_OVERLAPPEDWINDOW & ~WS_SYSMENU & ~WS_MAXIMIZEBOX & ~WS_THICKFRAME) | WS_CLIPCHILDREN;
    HWND hwnd = CreateWindowExW(
        WS_EX_NOREDIRECTIONBITMAP,
        L"BlinkV2SettingsGlassDlg", L"Blink 设置中心",
        style,
        x, y, w, h, nullptr, nullptr, inst, nullptr);
    if (!hwnd) {
        delete st;
        return;
    }
    st->hwnd = hwnd;
    g_settings_hwnd = hwnd;
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));

    if (!st->host.Initialize(hwnd, static_cast<uint32_t>(w), static_cast<uint32_t>(h), static_cast<float>(dpi_u))) {
        DestroyWindow(hwnd);
        return;
    }
    st->host.ApplyWindowBackdrop(hwnd, settings.theme.backdrop, palette.is_dark,
                                 settings.theme.glass_intensity, settings.theme.surface_opacity, false);
    st->logo_bmp = ui::LoadBitmapFromResource(st->host.Context(), inst, 101);
    st->f_title = st->host.CreateTextFormat(L"Segoe UI Variable Display", 16.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    st->f_h2 = st->host.CreateTextFormat(L"Segoe UI Variable Text", 13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    st->f_body = st->host.CreateTextFormat(L"Segoe UI Variable Text", 12.5f, DWRITE_FONT_WEIGHT_NORMAL);
    st->f_small = st->host.CreateTextFormat(L"Segoe UI Variable Text", 11.0f, DWRITE_FONT_WEIGHT_NORMAL);
    st->f_center = st->host.CreateTextFormat(L"Segoe UI Variable Text", 12.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                             DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    st->f_right = st->host.CreateTextFormat(L"Segoe UI Variable Text", 11.2f, DWRITE_FONT_WEIGHT_MEDIUM,
                                            DWRITE_TEXT_ALIGNMENT_TRAILING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    st->f_badge = st->host.CreateTextFormat(L"Segoe UI Variable Text", 10.6f, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                            DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    SetWindowPos(hwnd, nullptr, 0, 0, 0, 0, SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER);
    {
        RECT nrc{};
        GetClientRect(hwnd, &nrc);
        st->host.Resize(static_cast<uint32_t>(std::max<LONG>(1, nrc.right - nrc.left)),
                        static_cast<uint32_t>(std::max<LONG>(1, nrc.bottom - nrc.top)), static_cast<float>(GetDpiForWindow(hwnd)));
    }
    ui::ShowGlassWindow(hwnd, SW_SHOW, [st]() { RenderSettingsDlg(st); }, &st->host);
}

namespace {

struct FirstRunState {
    core::ThemePalette pal;
    bool def_fm = true;
    bool autostart = true;
    bool create_shortcut = true;
    bool accepted = false;
    bool done = false;
    int hover_idx = -1;
    std::vector<SetHit> hits;
    HWND hwnd = nullptr;
    ui::DCompHost host;
    ui::ComPtr<IDWriteTextFormat> f_title, f_h2, f_small, f_center;
};

void RenderFirstRunDlg(FirstRunState* st) {
    auto* dc = st->host.BeginDraw();
    if (!dc) return;
    const float W = st->host.WidthDip();
    const float H = st->host.HeightDip();
    st->hits.clear();

    const auto& p = st->pal;
    auto b_tint = st->host.CreateBrush(p.window_tint);
    auto b_card = st->host.CreateBrush(p.card_bg);
    auto b_hov = st->host.CreateBrush(p.card_hover);
    auto b_bdr = st->host.CreateBrush(p.border);
    auto b_txt = st->host.CreateBrush(p.text_primary);
    auto b_mut = st->host.CreateBrush(p.text_secondary);
    auto b_acc = st->host.CreateBrush(p.accent);
    auto b_wht = st->host.CreateBrush({1.0f, 1.0f, 1.0f, 1.0f});
    auto b_red = st->host.CreateBrush(p.danger);

    dc->Clear(D2D1::ColorF(0, 0.0f));
    dc->FillRectangle(D2D1::RectF(0, 0, W, H), b_tint.Get());

    auto hit = [&](const D2D1_RECT_F& r, SetHitKind k) -> bool {
        const int idx = static_cast<int>(st->hits.size());
        st->hits.push_back({r, k, 0});
        return idx == st->hover_idx;
    };
    auto txt = [&](const std::wstring& s, const D2D1_RECT_F& r, IDWriteTextFormat* f, ID2D1Brush* br) {
        dc->DrawTextW(s.c_str(), static_cast<UINT32>(s.size()), f, r, br, D2D1_DRAW_TEXT_OPTIONS_CLIP);
    };
    auto toggle = [&](float x, float y, bool on, SetHitKind k) {
        const D2D1_RECT_F r{x, y, x + 44.0f, y + 24.0f};
        hit(r, k);
        dc->FillRoundedRectangle(D2D1::RoundedRect(r, 12, 12), on ? b_acc.Get() : b_hov.Get());
        if (!on) dc->DrawRoundedRectangle(D2D1::RoundedRect(r, 12, 12), b_bdr.Get(), 1.0f);
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(on ? (x + 32.0f) : (x + 12.0f), y + 12.0f), 8.0f, 8.0f), b_wht.Get());
    };
    auto pill = [&](const D2D1_RECT_F& r, const std::wstring& lbl, SetHitKind k, bool primary) {
        const bool hov = hit(r, k);
        dc->FillRoundedRectangle(D2D1::RoundedRect(r, 7, 7),
                                 primary ? b_acc.Get() : (hov ? b_hov.Get() : b_card.Get()));
        if (!primary) dc->DrawRoundedRectangle(D2D1::RoundedRect(r, 7, 7), b_bdr.Get(), 0.9f);
        txt(lbl, r, st->f_center.Get(), primary ? b_wht.Get() : b_txt.Get());
    };

    const D2D1_RECT_F close_r{W - 42.0f, 8.0f, W - 10.0f, 34.0f};
    const bool hov_c = hit(close_r, SetHitKind::CaptionClose);
    if (hov_c) dc->FillRoundedRectangle(D2D1::RoundedRect(close_r, 6, 6), b_red.Get());
    txt(L"✕", close_r, st->f_center.Get(), hov_c ? b_wht.Get() : b_mut.Get());

    txt(L"欢迎使用 Blink", D2D1::RectF(22, 16, W - 50, 44), st->f_title.Get(), b_txt.Get());
    txt(L"按需开启首次启动推荐项，点确定即可生效", D2D1::RectF(22, 44, W - 22, 64), st->f_small.Get(), b_mut.Get());

    const D2D1_RECT_F c1{22, 74, W - 22, 146};
    dc->FillRoundedRectangle(D2D1::RoundedRect(c1, 10, 10), b_card.Get());
    dc->DrawRoundedRectangle(D2D1::RoundedRect(c1, 10, 10), b_bdr.Get(), 0.9f);
    txt(L"设为 Windows 默认文件管理器", D2D1::RectF(c1.left + 16, c1.top + 12, c1.right - 76, c1.top + 34), st->f_h2.Get(), b_txt.Get());
    txt(L"采用易失性内存注册表，删除程序重启后自动无痕还原系统资源管理器",
        D2D1::RectF(c1.left + 16, c1.top + 38, c1.right - 76, c1.bottom - 8), st->f_small.Get(), b_mut.Get());
    toggle(c1.right - 60, c1.top + 24, st->def_fm, SetHitKind::ToggleDefaultFm);

    const D2D1_RECT_F c2{22, 158, W - 22, 230};
    dc->FillRoundedRectangle(D2D1::RoundedRect(c2, 10, 10), b_card.Get());
    dc->DrawRoundedRectangle(D2D1::RoundedRect(c2, 10, 10), b_bdr.Get(), 0.9f);
    txt(L"开机自动启动 Blink（静默驻留托盘）", D2D1::RectF(c2.left + 16, c2.top + 12, c2.right - 76, c2.top + 34), st->f_h2.Get(), b_txt.Get());
    txt(L"开机静默驻留任务栏右下角托盘，不弹窗打扰，随时秒开并保持共享在线",
        D2D1::RectF(c2.left + 16, c2.top + 38, c2.right - 76, c2.bottom - 8), st->f_small.Get(), b_mut.Get());
    toggle(c2.right - 60, c2.top + 24, st->autostart, SetHitKind::ToggleAutoStart);

    const D2D1_RECT_F c3{22, 242, W - 22, 314};
    dc->FillRoundedRectangle(D2D1::RoundedRect(c3, 10, 10), b_card.Get());
    dc->DrawRoundedRectangle(D2D1::RoundedRect(c3, 10, 10), b_bdr.Get(), 0.9f);
    txt(L"创建桌面快捷方式（Blink）", D2D1::RectF(c3.left + 16, c3.top + 12, c3.right - 76, c3.top + 34), st->f_h2.Get(), b_txt.Get());
    txt(L"开启后可选择把程序本体移至固定目录，桌面仅保留干净的 Blink 快捷方式",
        D2D1::RectF(c3.left + 16, c3.top + 38, c3.right - 76, c3.bottom - 8), st->f_small.Get(), b_mut.Get());
    toggle(c3.right - 60, c3.top + 24, st->create_shortcut, SetHitKind::BtnCreateDesktopShortcut);

    txt(L"提示：后续如果想开启或关闭，随时点击左上角 Blink → 设置中心（或右键托盘图标）调整",
        D2D1::RectF(22, 326, W - 22, 348), st->f_small.Get(), b_mut.Get());

    pill({W - 216, H - 48, W - 124, H - 16}, L"暂不开启", SetHitKind::BtnCancel, false);
    pill({W - 114, H - 48, W - 22, H - 16}, L"确定", SetHitKind::BtnSave, true);
    st->host.EndDraw(true);
}

LRESULT CALLBACK FirstRunDlgProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = reinterpret_cast<FirstRunState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
        case WM_NCCALCSIZE: return wp ? 0 : DefWindowProcW(hwnd, msg, wp, lp);
        case WM_NCACTIVATE: return DefWindowProcW(hwnd, msg, TRUE, lp);
        case WM_NCHITTEST: {
            if (!st) return HTCLIENT;
            POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            ScreenToClient(hwnd, &pt);
            const float sc = 96.0f / st->host.Dpi();
            const float x = pt.x * sc, y = pt.y * sc;
            if (y < 44.0f) {
                for (const auto& h : st->hits) {
                    if (x >= h.r.left && x <= h.r.right && y >= h.r.top && y <= h.r.bottom) return HTCLIENT;
                }
                return HTCAPTION;
            }
            return HTCLIENT;
        }
        case WM_MOUSEMOVE:
            if (st) {
                const float sc = 96.0f / st->host.Dpi();
                const float x = GET_X_LPARAM(lp) * sc, y = GET_Y_LPARAM(lp) * sc;
                int hov = -1;
                for (int i = static_cast<int>(st->hits.size()) - 1; i >= 0; --i) {
                    const auto& r = st->hits[static_cast<size_t>(i)].r;
                    if (x >= r.left && x <= r.right && y >= r.top && y <= r.bottom) { hov = i; break; }
                }
                if (hov != st->hover_idx) { st->hover_idx = hov; RenderFirstRunDlg(st); }
            }
            return 0;
        case WM_LBUTTONUP:
            if (st) {
                const float sc = 96.0f / st->host.Dpi();
                const float x = GET_X_LPARAM(lp) * sc, y = GET_Y_LPARAM(lp) * sc;
                for (int i = static_cast<int>(st->hits.size()) - 1; i >= 0; --i) {
                    const auto h = st->hits[static_cast<size_t>(i)];
                    if (x < h.r.left || x > h.r.right || y < h.r.top || y > h.r.bottom) continue;
                    if (h.kind == SetHitKind::ToggleDefaultFm) { st->def_fm = !st->def_fm; RenderFirstRunDlg(st); return 0; }
                    if (h.kind == SetHitKind::ToggleAutoStart) { st->autostart = !st->autostart; RenderFirstRunDlg(st); return 0; }
                    if (h.kind == SetHitKind::BtnCreateDesktopShortcut) { st->create_shortcut = !st->create_shortcut; RenderFirstRunDlg(st); return 0; }
                    if (h.kind == SetHitKind::BtnSave) { st->accepted = true; st->done = true; DestroyWindow(hwnd); return 0; }
                    if (h.kind == SetHitKind::BtnCancel || h.kind == SetHitKind::CaptionClose) { st->done = true; DestroyWindow(hwnd); return 0; }
                }
            }
            return 0;
        case WM_KEYDOWN:
            if (wp == VK_ESCAPE && st) { st->done = true; DestroyWindow(hwnd); return 0; }
            if (wp == VK_RETURN && st) { st->accepted = true; st->done = true; DestroyWindow(hwnd); return 0; }
            break;
        case WM_PAINT: {
            PAINTSTRUCT ps{}; BeginPaint(hwnd, &ps);
            if (st) RenderFirstRunDlg(st);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_ERASEBKGND: return 1;
        case WM_CLOSE:
            if (st) st->done = true;
            DestroyWindow(hwnd);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace

bool ShowFirstRunDialog(
    HWND owner,
    const core::ThemeConfig& theme,
    const core::ThemePalette& palette,
    bool& out_default_fm,
    bool& out_autostart,
    bool& out_create_shortcut) {
    HINSTANCE inst = GetModuleHandleW(nullptr);
    static bool reg = false;
    if (!reg) {
        WNDCLASSEXW wc{sizeof(wc)};
        wc.style = CS_HREDRAW | CS_VREDRAW;
        wc.lpfnWndProc = FirstRunDlgProc;
        wc.hInstance = inst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = L"BlinkV2FirstRunGlassDlg";
        RegisterClassExW(&wc);
        reg = true;
    }

    FirstRunState st;
    st.pal = palette;
    st.def_fm = out_default_fm;
    st.autostart = out_autostart;
    st.create_shortcut = out_create_shortcut;

    const UINT dpi_u = owner ? GetDpiForWindow(owner) : 96u;
    const float sc = static_cast<float>(dpi_u) / 96.0f;
    const int w = static_cast<int>(546.0f * sc);
    const int h = static_cast<int>(408.0f * sc);
    RECT orc{100, 100, 1100, 760};
    if (owner) GetWindowRect(owner, &orc);
    const int x = orc.left + ((orc.right - orc.left) - w) / 2;
    const int y = orc.top + ((orc.bottom - orc.top) - h) / 2;

    const DWORD style = (WS_OVERLAPPEDWINDOW & ~WS_SYSMENU & ~WS_MAXIMIZEBOX & ~WS_MINIMIZEBOX & ~WS_THICKFRAME) | WS_CLIPCHILDREN;
    HWND hwnd = CreateWindowExW(
        WS_EX_NOREDIRECTIONBITMAP,
        L"BlinkV2FirstRunGlassDlg", L"欢迎使用 Blink",
        style,
        x, y, w, h, owner, nullptr, inst, nullptr);
    if (!hwnd) return false;
    st.hwnd = hwnd;
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&st));

    if (!st.host.Initialize(hwnd, static_cast<uint32_t>(w), static_cast<uint32_t>(h), static_cast<float>(dpi_u))) {
        DestroyWindow(hwnd);
        return false;
    }
    st.host.ApplyWindowBackdrop(hwnd, theme.backdrop, palette.is_dark,
                                theme.glass_intensity, theme.surface_opacity, false);
    st.f_title = st.host.CreateTextFormat(L"Segoe UI Variable Display", 17.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    st.f_h2 = st.host.CreateTextFormat(L"Segoe UI Variable Text", 13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    st.f_small = st.host.CreateTextFormat(L"Segoe UI Variable Text", 11.2f, DWRITE_FONT_WEIGHT_NORMAL);
    st.f_center = st.host.CreateTextFormat(L"Segoe UI Variable Text", 12.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                           DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    SetWindowPos(hwnd, nullptr, 0, 0, 0, 0, SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER);
    {
        RECT nrc{};
        GetClientRect(hwnd, &nrc);
        st.host.Resize(static_cast<uint32_t>(std::max<LONG>(1, nrc.right - nrc.left)),
                       static_cast<uint32_t>(std::max<LONG>(1, nrc.bottom - nrc.top)), static_cast<float>(GetDpiForWindow(hwnd)));
    }
    if (owner) EnableWindow(owner, FALSE);
    ui::ShowGlassWindow(hwnd, SW_SHOW, [&st]() { RenderFirstRunDlg(&st); }, &st.host);

    MSG msg{};
    while (!st.done && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (owner) {
        EnableWindow(owner, TRUE);
        SetForegroundWindow(owner);
    }
    if (st.accepted) {
        out_default_fm = st.def_fm;
        out_autostart = st.autostart;
        out_create_shortcut = st.create_shortcut;
    }
    return st.accepted;
}

} // namespace blink::app

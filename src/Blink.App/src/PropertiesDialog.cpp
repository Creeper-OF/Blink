#include "PropertiesDialog.h"
#include "Blink/Core/FileBrowser.h"
#include "Blink/UI/DCompHost.h"

#include <d2d1.h>
#include <dwrite.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <windowsx.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>
#include <thread>
#include <vector>

namespace blink::app {

namespace {

constexpr UINT kMsgSizeReady = WM_APP + 61;

enum class PropHitKind : uint8_t {
    None = 0,
    ToggleAttrRo,
    ToggleAttrHidden,
    ToggleShare,
    ToggleShareRo,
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

struct PropCols {
    D2D1_COLOR_F bg, card, card_hover, input_bg, border, text, muted, accent, accent_sub, green, danger, white;
    COLORREF edit_bg_rgb, edit_fg_rgb;
};

PropCols MakePropCols(bool dark) {
    if (dark) {
        return {
            D2D1::ColorF(0x14171E), D2D1::ColorF(0x1C2029), D2D1::ColorF(0x252B37),
            D2D1::ColorF(0x13161D), D2D1::ColorF(0x2C3342), D2D1::ColorF(0xF0F3F8),
            D2D1::ColorF(0x8D97A8), D2D1::ColorF(0x3B82F6), D2D1::ColorF(0x3B82F6, 0.16f),
            D2D1::ColorF(0x22C55E), D2D1::ColorF(0xEF4444), D2D1::ColorF(0xFFFFFF),
            RGB(19, 22, 29), RGB(240, 243, 248)
        };
    }
    return {
        D2D1::ColorF(0xF4F6FA), D2D1::ColorF(0xFFFFFF), D2D1::ColorF(0xF0F4FC),
        D2D1::ColorF(0xF8FAFC), D2D1::ColorF(0xD8DFEB), D2D1::ColorF(0x161B26),
        D2D1::ColorF(0x636E80), D2D1::ColorF(0x2563EB), D2D1::ColorF(0x2563EB, 0.12f),
        D2D1::ColorF(0x16A34A), D2D1::ColorF(0xDC2626), D2D1::ColorF(0xFFFFFF),
        RGB(248, 250, 252), RGB(22, 27, 38)
    };
}

struct PropsDlgState {
    std::wstring path, name, type_str, size_text, created_str, modified_str, toast;
    bool is_dir = false, is_drive = false, is_dark = true;
    DWORD orig_attr = 0;
    bool attr_ro = false, attr_hidden = false;
    bool folder_shared = false, folder_ro = true;
    remote::ShareConfig* share_cfg = nullptr;
    bool share_dirty = false, done = false;
    std::function<void()> on_sys_props, on_open_mgr;
    std::atomic<bool> cancel_scan{false};
    std::thread scan_thread;

    float dpi_scale = 1.0f, w_dip = 520.0f, h_dip = 460.0f;
    int hover_idx = -1;
    std::vector<PropHit> hits;
    ui::ComPtr<ID2D1Factory> d2d;
    ui::ComPtr<ID2D1HwndRenderTarget> rt;
    ui::ComPtr<IDWriteFactory> dw;
    ui::ComPtr<IDWriteTextFormat> f_title, f_h2, f_body, f_small, f_center;
    HWND ed_alias = nullptr;
    HFONT edit_font = nullptr;
    HBRUSH br_edit = nullptr;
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

std::wstring ReadAlias(PropsDlgState* st) {
    if (!st->ed_alias) return remote::SanitizeShareAlias(st->path);
    wchar_t buf[256]{};
    GetWindowTextW(st->ed_alias, buf, 256);
    return remote::SanitizeShareAlias(buf[0] ? std::wstring(buf) : st->path);
}

void SyncAliasEdit(PropsDlgState* st) {
    if (!st->ed_alias) return;
    const bool show = (st->is_dir || st->is_drive) && st->folder_shared;
    const float s = st->dpi_scale;
    MoveWindow(st->ed_alias, static_cast<int>(108 * s), static_cast<int>(314 * s),
               static_cast<int>(220 * s), static_cast<int>(22 * s), TRUE);
    ShowWindow(st->ed_alias, show ? SW_SHOW : SW_HIDE);
}

void CommitFolderShareState(PropsDlgState* st) {
    if (!st || !st->share_cfg || (!st->is_dir && !st->is_drive)) return;
    const std::wstring alias = ReadAlias(st);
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

void RenderPropsDlg(HWND hwnd, PropsDlgState* st) {
    if (!st || !st->d2d || !st->dw) return;
    RECT cr{};
    GetClientRect(hwnd, &cr);
    const UINT pw = static_cast<UINT>(std::max<LONG>(1, cr.right - cr.left));
    const UINT ph = static_cast<UINT>(std::max<LONG>(1, cr.bottom - cr.top));
    if (!st->rt) {
        auto props = D2D1::RenderTargetProperties();
        props.dpiX = 96.0f * st->dpi_scale;
        props.dpiY = 96.0f * st->dpi_scale;
        st->d2d->CreateHwndRenderTarget(props, D2D1::HwndRenderTargetProperties(hwnd, D2D1::SizeU(pw, ph)), &st->rt);
    }
    if (!st->rt) return;
    st->w_dip = static_cast<float>(pw) / st->dpi_scale;
    st->h_dip = static_cast<float>(ph) / st->dpi_scale;

    const PropCols c = MakePropCols(st->is_dark);
    auto* rt = st->rt.Get();
    auto br = [&](const D2D1_COLOR_F& col) {
        ui::ComPtr<ID2D1SolidColorBrush> b;
        rt->CreateSolidColorBrush(col, &b);
        return b;
    };
    auto b_card = br(c.card), b_hov = br(c.card_hover), b_in = br(c.input_bg), b_bdr = br(c.border);
    auto b_txt = br(c.text), b_mut = br(c.muted), b_acc = br(c.accent), b_asub = br(c.accent_sub);
    auto b_red = br(c.danger), b_wht = br(c.white);

    st->hits.clear();
    auto hit = [&](D2D1_RECT_F r, PropHitKind k) -> bool {
        const int idx = static_cast<int>(st->hits.size());
        st->hits.push_back({r, k});
        return idx == st->hover_idx;
    };
    auto txt = [&](const std::wstring& s, D2D1_RECT_F r, IDWriteTextFormat* f, ID2D1Brush* b) {
        rt->DrawTextW(s.c_str(), static_cast<UINT32>(s.size()), f, r, b, D2D1_DRAW_TEXT_OPTIONS_CLIP);
    };
    auto pill = [&](D2D1_RECT_F r, const std::wstring& lbl, PropHitKind k, bool primary, bool active = false, bool danger = false) {
        const bool h = hit(r, k);
        ID2D1Brush* fill = primary ? b_acc.Get() : (active ? b_asub.Get() : (h ? b_hov.Get() : b_card.Get()));
        rt->FillRoundedRectangle(D2D1::RoundedRect(r, 7, 7), fill);
        if (!primary) rt->DrawRoundedRectangle(D2D1::RoundedRect(r, 7, 7), active ? b_acc.Get() : (danger && h ? b_red.Get() : b_bdr.Get()), 1.0f);
        txt(lbl, r, st->f_center.Get(), primary ? b_wht.Get() : (active ? b_acc.Get() : (danger ? b_red.Get() : b_txt.Get())));
    };
    auto toggle = [&](float x, float y, bool on, PropHitKind k) {
        D2D1_RECT_F tr{x, y, x + 40.0f, y + 22.0f};
        hit(tr, k);
        rt->FillRoundedRectangle(D2D1::RoundedRect(tr, 11, 11), on ? b_acc.Get() : b_bdr.Get());
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(on ? x + 29.0f : x + 11.0f, y + 11.0f), 8, 8), b_wht.Get());
    };

    rt->BeginDraw();
    rt->Clear(c.bg);

    const float pad = 18.0f;
    const float cw = st->w_dip - pad * 2.0f;

    // 1. General Metadata Card
    const D2D1_RECT_F gcard{pad, 16, pad + cw, 224};
    rt->FillRoundedRectangle(D2D1::RoundedRect(gcard, 10, 10), b_card.Get());
    rt->DrawRoundedRectangle(D2D1::RoundedRect(gcard, 10, 10), b_bdr.Get(), 1.0f);
    txt(st->name, D2D1::RectF(gcard.left + 16, gcard.top + 12, gcard.right - 16, gcard.top + 38), st->f_title.Get(), b_txt.Get());

    auto row = [&](float y, const wchar_t* k, const std::wstring& v) {
        txt(k, D2D1::RectF(gcard.left + 16, y, gcard.left + 84, y + 22), st->f_small.Get(), b_mut.Get());
        txt(v, D2D1::RectF(gcard.left + 88, y, gcard.right - 16, y + 22), st->f_body.Get(), b_txt.Get());
    };
    row(60, L"类型", st->type_str);
    row(86, L"位置", st->path);
    row(112, L"大小", st->size_text);
    row(138, L"创建时间", st->created_str + L"   ·   修改：" + st->modified_str);

    if (!st->is_drive) {
        txt(L"属性", D2D1::RectF(gcard.left + 16, 174, gcard.left + 84, 202), st->f_small.Get(), b_mut.Get());
        pill({gcard.left + 88, 174, gcard.left + 158, 202}, st->attr_ro ? L"✓ 只读" : L"只读", PropHitKind::ToggleAttrRo, false, st->attr_ro);
        pill({gcard.left + 168, 174, gcard.left + 238, 202}, st->attr_hidden ? L"✓ 隐藏" : L"隐藏", PropHitKind::ToggleAttrHidden, false, st->attr_hidden);
    }

    // 2. Integrated Blink Sharing Card (fnOS Style)
    const D2D1_RECT_F scard{pad, 236, pad + cw, 392};
    rt->FillRoundedRectangle(D2D1::RoundedRect(scard, 10, 10), b_card.Get());
    rt->DrawRoundedRectangle(D2D1::RoundedRect(scard, 10, 10), b_bdr.Get(), 1.0f);
    txt(L"Blink 文件共享（局域网 / 内网穿透）", D2D1::RectF(scard.left + 16, scard.top + 12, scard.right - 130, scard.top + 36), st->f_h2.Get(), b_txt.Get());
    pill({scard.right - 122, scard.top + 10, scard.right - 14, scard.top + 36}, L"共享中心…", PropHitKind::OpenMgr, false);

    if (st->is_dir || st->is_drive) {
        txt(L"加入集中共享列表", D2D1::RectF(scard.left + 16, scard.top + 44, scard.left + 180, scard.top + 68), st->f_body.Get(), b_txt.Get());
        toggle(scard.left + 150, scard.top + 45, st->folder_shared, PropHitKind::ToggleShare);
        if (st->folder_shared) {
            pill({scard.left + 206, scard.top + 43, scard.left + 296, scard.top + 69},
                 st->folder_ro ? L"只读共享" : L"读写共享", PropHitKind::ToggleShareRo, false, !st->folder_ro);
            txt(L"共享别名", D2D1::RectF(scard.left + 16, 312, scard.left + 90, 338), st->f_small.Get(), b_mut.Get());
            const D2D1_RECT_F air{102, 308, 334, 342};
            rt->FillRoundedRectangle(D2D1::RoundedRect(air, 7, 7), b_in.Get());
            rt->DrawRoundedRectangle(D2D1::RoundedRect(air, 7, 7), b_bdr.Get(), 1.0f);
            pill({344, 310, 418, 340}, L"局域网", PropHitKind::CopyLan, false);
            pill({426, 310, scard.right - 14, 340}, L"公网", PropHitKind::CopyPub, false);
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

    // 3. Bottom Action Bar
    const float fy = st->h_dip - 52.0f;
    pill({pad, fy + 8, pad + 124, fy + 40}, L"系统高级属性…", PropHitKind::SysProps, false);
    pill({st->w_dip - 196, fy + 8, st->w_dip - 114, fy + 40}, L"取消", PropHitKind::BtnCancel, false);
    pill({st->w_dip - 104, fy + 8, st->w_dip - pad, fy + 40}, L"确定", PropHitKind::BtnOk, true);

    if (rt->EndDraw() == D2DERR_RECREATE_TARGET) st->rt.Reset();
}

void HandlePropClick(HWND hwnd, PropsDlgState* st, float x, float y) {
    for (int i = static_cast<int>(st->hits.size()) - 1; i >= 0; --i) {
        const auto& h = st->hits[static_cast<size_t>(i)];
        if (x < h.r.left || x > h.r.right || y < h.r.top || y > h.r.bottom) continue;
        switch (h.kind) {
            case PropHitKind::ToggleAttrRo: st->attr_ro = !st->attr_ro; InvalidateRect(hwnd, nullptr, FALSE); return;
            case PropHitKind::ToggleAttrHidden: st->attr_hidden = !st->attr_hidden; InvalidateRect(hwnd, nullptr, FALSE); return;
            case PropHitKind::ToggleShare:
                st->folder_shared = !st->folder_shared;
                CommitFolderShareState(st);
                SyncAliasEdit(st);
                InvalidateRect(hwnd, nullptr, FALSE);
                return;
            case PropHitKind::ToggleShareRo:
                st->folder_ro = !st->folder_ro;
                CommitFolderShareState(st);
                InvalidateRect(hwnd, nullptr, FALSE);
                return;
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
                InvalidateRect(hwnd, nullptr, FALSE);
                return;
            case PropHitKind::RevokeTempLink: {
                const int idx = FindTempLinkIndex(*st->share_cfg, st->path);
                if (idx >= 0) {
                    st->share_cfg->temp_links.erase(st->share_cfg->temp_links.begin() + idx);
                    st->share_dirty = true;
                    remote::SaveShareConfig(*st->share_cfg);
                    remote::StartOrUpdateShareServer(*st->share_cfg);
                    st->toast = L"已撤销临时下载直链";
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return;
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
                InvalidateRect(hwnd, nullptr, FALSE);
                return;
            }
            case PropHitKind::OpenMgr:
                if (st->on_open_mgr) st->on_open_mgr();
                InvalidateRect(hwnd, nullptr, FALSE);
                return;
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
                st->done = true;
                DestroyWindow(hwnd);
                return;
            case PropHitKind::BtnCancel:
                st->done = true;
                DestroyWindow(hwnd);
                return;
            default: break;
        }
    }
}

LRESULT CALLBACK PropsDlgProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = reinterpret_cast<PropsDlgState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
        case WM_NCCREATE: {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
            return TRUE;
        }
        case kMsgSizeReady:
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_ERASEBKGND: return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            BeginPaint(hwnd, &ps);
            RenderPropsDlg(hwnd, st);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_CTLCOLOREDIT:
            if (st) {
                const PropCols c = MakePropCols(st->is_dark);
                HDC hdc = reinterpret_cast<HDC>(wp);
                SetTextColor(hdc, c.edit_fg_rgb);
                SetBkColor(hdc, c.edit_bg_rgb);
                return reinterpret_cast<LRESULT>(st->br_edit);
            }
            break;
        case WM_MOUSEMOVE:
            if (st) {
                const float x = static_cast<float>(GET_X_LPARAM(lp)) / st->dpi_scale;
                const float y = static_cast<float>(GET_Y_LPARAM(lp)) / st->dpi_scale;
                int nh = -1;
                for (int i = static_cast<int>(st->hits.size()) - 1; i >= 0; --i) {
                    const auto& r = st->hits[static_cast<size_t>(i)].r;
                    if (x >= r.left && x <= r.right && y >= r.top && y <= r.bottom) { nh = i; break; }
                }
                if (nh != st->hover_idx) { st->hover_idx = nh; InvalidateRect(hwnd, nullptr, FALSE); }
            }
            return 0;
        case WM_LBUTTONUP:
            if (st) HandlePropClick(hwnd, st, static_cast<float>(GET_X_LPARAM(lp)) / st->dpi_scale,
                                    static_cast<float>(GET_Y_LPARAM(lp)) / st->dpi_scale);
            return 0;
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
    HWND owner, const std::wstring& path, remote::ShareConfig& share_cfg, bool is_dark,
    const std::function<void()>& on_open_system_props, const std::function<void()>& on_open_share_manager) {
    if (path.empty()) return false;
    static bool reg = false;
    if (!reg) {
        WNDCLASSEXW wc{sizeof(wc)};
        wc.lpfnWndProc = PropsDlgProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = L"BlinkPropertiesD2D";
        RegisterClassExW(&wc);
        reg = true;
    }

    PropsDlgState st;
    st.path = path;
    st.is_dark = is_dark;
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
    st.name = st.is_drive ? path : ((sep == std::wstring::npos) ? path : path.substr(sep + 1));
    SHFILEINFOW sfi{};
    SHGetFileInfoW(path.c_str(), st.orig_attr, &sfi, sizeof(sfi), SHGFI_TYPENAME);
    st.type_str = sfi.szTypeName[0] ? sfi.szTypeName : (st.is_drive ? L"本地磁盘" : (st.is_dir ? L"文件夹" : L"文件"));
    st.created_str = has_attr ? FormatFullFileTime(fad.ftCreationTime) : L"—";
    st.modified_str = has_attr ? FormatFullFileTime(fad.ftLastWriteTime) : L"—";
    st.size_text = L"正在计算…";
    if (st.is_drive) {
        ULARGE_INTEGER avail{}, tot{}, fre{};
        if (GetDiskFreeSpaceExW(path.c_str(), &avail, &tot, &fre)) {
            st.size_text = L"已用 " + core::FormatFileSize(tot.QuadPart - fre.QuadPart) +
                           L" / 共 " + core::FormatFileSize(tot.QuadPart);
        }
    } else if (!st.is_dir && has_attr) {
        const uint64_t fsz = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
        st.size_text = core::FormatFileSize(fsz) + L" (" + std::to_wstring(fsz) + L" 字节)";
    }

    const int sidx = FindShareIndex(share_cfg, path);
    st.folder_shared = (sidx >= 0 && share_cfg.shares[static_cast<size_t>(sidx)].enabled);
    st.folder_ro = (sidx >= 0) ? share_cfg.shares[static_cast<size_t>(sidx)].read_only : true;

    const UINT dpi = owner ? GetDpiForWindow(owner) : 96;
    st.dpi_scale = static_cast<float>(dpi) / 96.0f;
    RECT wr{0, 0, static_cast<LONG>(st.w_dip * st.dpi_scale), static_cast<LONG>(st.h_dip * st.dpi_scale)};
    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN;
    AdjustWindowRectExForDpi(&wr, style, FALSE, 0, dpi);
    RECT orc{};
    if (owner) GetWindowRect(owner, &orc);
    const int win_w = wr.right - wr.left, win_h = wr.bottom - wr.top;
    const int wx = owner ? (orc.left + (orc.right - orc.left - win_w) / 2) : CW_USEDEFAULT;
    const int wy = owner ? (orc.top + (orc.bottom - orc.top - win_h) / 2) : CW_USEDEFAULT;

    HWND dlg = CreateWindowExW(0, L"BlinkPropertiesD2D", (st.name + L" — 属性").c_str(), style,
                               wx, wy, win_w, win_h, owner, nullptr, GetModuleHandleW(nullptr), &st);
    if (!dlg) return false;
    BOOL dark_attr = is_dark ? TRUE : FALSE;
    DwmSetWindowAttribute(dlg, 20, &dark_attr, sizeof(dark_attr));
    D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, st.d2d.GetAddressOf());
    DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(st.dw.GetAddressOf()));
    auto mk_fmt = [&](float sz, DWRITE_FONT_WEIGHT w, DWRITE_TEXT_ALIGNMENT ta, ui::ComPtr<IDWriteTextFormat>& out) {
        if (st.dw && SUCCEEDED(st.dw->CreateTextFormat(L"Segoe UI Variable Text", nullptr, w, DWRITE_FONT_STYLE_NORMAL,
                                                       DWRITE_FONT_STRETCH_NORMAL, sz, L"zh-CN", &out))) {
            out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            out->SetTextAlignment(ta);
            out->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        }
    };
    mk_fmt(16.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, st.f_title);
    mk_fmt(13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, st.f_h2);
    mk_fmt(13.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, st.f_body);
    mk_fmt(12.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, st.f_small);
    mk_fmt(12.5f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_CENTER, st.f_center);

    const PropCols c = MakePropCols(is_dark);
    st.br_edit = CreateSolidBrush(c.edit_bg_rgb);
    st.edit_font = CreateFontW(-static_cast<int>(13.0f * st.dpi_scale), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                               DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                               DEFAULT_PITCH | FF_SWISS, L"Segoe UI Variable Text");
    const std::wstring init_alias = (sidx >= 0) ? share_cfg.shares[static_cast<size_t>(sidx)].alias : remote::SanitizeShareAlias(path);
    st.ed_alias = CreateWindowExW(0, L"EDIT", init_alias.c_str(), WS_CHILD | ES_AUTOHSCROLL | WS_TABSTOP,
                                  0, 0, 200, 22, dlg, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (st.ed_alias) SendMessageW(st.ed_alias, WM_SETFONT, reinterpret_cast<WPARAM>(st.edit_font), TRUE);
    SyncAliasEdit(&st);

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

    if (owner) EnableWindow(owner, FALSE);
    ShowWindow(dlg, SW_SHOW);
    UpdateWindow(dlg);
    MSG m{};
    while (!st.done && GetMessageW(&m, nullptr, 0, 0) > 0) {
        if (!IsDialogMessageW(dlg, &m)) { TranslateMessage(&m); DispatchMessageW(&m); }
    }
    st.cancel_scan.store(true);
    if (st.scan_thread.joinable()) st.scan_thread.join();
    if (owner) { EnableWindow(owner, TRUE); SetForegroundWindow(owner); }
    if (st.edit_font) DeleteObject(st.edit_font);
    if (st.br_edit) DeleteObject(st.br_edit);
    return st.share_dirty;
}

} // namespace blink::app

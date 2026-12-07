#include "Blink/QuickSearch/QuickSearchBar.h"

#include "Blink/Core/FileBrowser.h"
#include "Blink/UI/IconPainter.h"

#include <dwmapi.h>
#include <windowsx.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <thread>
#include <unordered_set>

namespace blink::quicksearch {

namespace {

constexpr UINT_PTR kCaretTimerId = 4101;
constexpr UINT kMsgAppIndexReady = WM_APP + 61;

constexpr UINT kCmdOpen = 5001;
constexpr UINT kCmdOpenFolder = 5002;
constexpr UINT kCmdRunAdmin = 5003;
constexpr UINT kCmdCopyPath = 5004;

D2D1_COLOR_F ToD2D(const core::ColorRgba& c, float alpha_mul = 1.0f) {
    return D2D1::ColorF(c.r, c.g, c.b, std::clamp(c.a * alpha_mul, 0.0f, 1.0f));
}

std::wstring ToLowerWide(const std::wstring& s) {
    std::wstring out = s;
    for (wchar_t& ch : out) ch = static_cast<wchar_t>(towlower(ch));
    return out;
}

std::wstring GetExtensionLower(const std::wstring& path) {
    const size_t dot = path.find_last_of(L'.');
    const size_t sep = path.find_last_of(L"\\/");
    if (dot == std::wstring::npos || (sep != std::wstring::npos && dot < sep)) return {};
    return ToLowerWide(path.substr(dot));
}

core::FileCategory GuessCategory(const SearchResultItem& item) {
    if (item.kind == SearchItemKind::Folder) return core::FileCategory::Folder;
    if (item.kind == SearchItemKind::Application) return core::FileCategory::Executable;
    std::wstring ext = item.extension_lower;
    if (!ext.empty() && ext.front() == L'.') ext.erase(ext.begin());
    return core::ClassifyExtension(ext, false);
}

} // namespace

QuickSearchBar::~QuickSearchBar() {
    Shutdown();
}

bool QuickSearchBar::Initialize(HINSTANCE instance,
                                const core::ThemeConfig& theme,
                                const core::ThemePalette& palette,
                                QuickSearchCallbacks callbacks) {
    instance_ = instance;
    theme_ = theme;
    palette_ = palette;
    callbacks_ = std::move(callbacks);

    app_indexer_.LoadFrequencies();

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = &QuickSearchBar::StaticWndProc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"BlinkQuickSearchBarClass";
    RegisterClassExW(&wc);

    hwnd_ = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOREDIRECTIONBITMAP,
        wc.lpszClassName,
        L"Blink Ray",
        WS_POPUP | WS_CLIPCHILDREN,
        0, 0, kBarWidthDip, kInputHeightDip,
        nullptr, nullptr, instance, this);
    if (!hwnd_) return false;

    // Hidden native EDIT child for rock-solid Chinese/Japanese/English IME + Left/Right cursor + selection.
    edit_hwnd_ = CreateWindowExW(
        0, L"EDIT", L"",
        WS_CHILD | ES_AUTOHSCROLL | ES_LEFT,
        -2000, -2000, 400, 28,
        hwnd_, reinterpret_cast<HMENU>(201), instance, nullptr);
    if (edit_hwnd_) {
        SetWindowLongPtrW(edit_hwnd_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
        orig_edit_proc_ = reinterpret_cast<WNDPROC>(
            SetWindowLongPtrW(edit_hwnd_, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&QuickSearchBar::StaticEditProc)));
    }

    const float dpi = static_cast<float>(GetDpiForWindow(hwnd_));
    const uint32_t w_px = static_cast<uint32_t>(std::lround(kBarWidthDip * dpi / 96.0f));
    const uint32_t h_px = static_cast<uint32_t>(std::lround(kInputHeightDip * dpi / 96.0f));
    if (!host_.Initialize(hwnd_, w_px, h_px, dpi)) {
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
        return false;
    }

    ApplyTheme(theme_, palette_);
    RefreshAppIndexAsync();
    return true;
}

void QuickSearchBar::Shutdown() {
    if (hwnd_) {
        KillTimer(hwnd_, kCaretTimerId);
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
        edit_hwnd_ = nullptr;
    }
}

void QuickSearchBar::ApplyTheme(const core::ThemeConfig& theme, const core::ThemePalette& palette) {
    theme_ = theme;
    palette_ = palette;
    if (hwnd_) {
        host_.ApplyWindowBackdrop(hwnd_, theme_.backdrop, palette_.is_dark,
                                  theme_.glass_intensity, theme_.surface_opacity, false);
        const DWM_WINDOW_CORNER_PREFERENCE corner = DWMWCP_ROUND;
        DwmSetWindowAttribute(hwnd_, DWMWA_WINDOW_CORNER_PREFERENCE, &corner, sizeof(corner));
        if (visible_) Render();
    }
}

void QuickSearchBar::RefreshAppIndexAsync() {
    HWND target = hwnd_;
    std::thread([this, target]() {
        app_indexer_.Rebuild();
        if (target && IsWindow(target)) {
            PostMessageW(target, kMsgAppIndexReady, 0, 0);
        }
    }).detach();
}

void QuickSearchBar::Toggle() {
    if (visible_) {
        Hide();
    } else {
        Show();
    }
}

void QuickSearchBar::Show() {
    if (!hwnd_) return;

    query_.clear();
    if (edit_hwnd_) {
        SetWindowTextW(edit_hwnd_, L"");
        SendMessageW(edit_hwnd_, EM_SETSEL, 0, 0);
    }
    selected_idx_ = 0;
    hovered_idx_ = -1;
    scroll_top_ = 0;
    user_picked_item_ = false;
    caret_visible_ = true;

    RunQueryNow();
    UpdateWindowHeight(true);

    visible_ = true;
    ui::ShowGlassWindow(hwnd_, SW_SHOW, [this]() { Render(); }, &host_);
    SetForegroundWindow(hwnd_);
    if (edit_hwnd_) SetFocus(edit_hwnd_);
    SetTimer(hwnd_, kCaretTimerId, 530, nullptr);
    Render();
}

void QuickSearchBar::Hide() {
    if (!hwnd_ || !visible_) return;
    visible_ = false;
    KillTimer(hwnd_, kCaretTimerId);
    ShowWindow(hwnd_, SW_HIDE);
}

void QuickSearchBar::UpdateWindowHeight(bool reposition) {
    if (!hwnd_) return;

    POINT pt{};
    GetCursorPos(&pt);
    HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(mon, &mi);

    const float dpi = static_cast<float>(GetDpiForWindow(hwnd_));
    const float scale = dpi / 96.0f;

    const int visible_rows = std::min<int>(static_cast<int>(results_.size()), kMaxVisibleRows);
    int h_dip = kInputHeightDip + kFooterHeightDip;
    if (visible_rows > 0) {
        h_dip = kInputHeightDip + visible_rows * kRowHeightDip + kFooterHeightDip + 8;
    }

    const int w_px = static_cast<int>(std::lround(kBarWidthDip * scale));
    const int h_px = static_cast<int>(std::lround(h_dip * scale));

    if (reposition) {
        const int work_w = mi.rcWork.right - mi.rcWork.left;
        const int work_h = mi.rcWork.bottom - mi.rcWork.top;
        const int x = mi.rcWork.left + (work_w - w_px) / 2;
        const int y = mi.rcWork.top + std::max(60, work_h / 5);
        SetWindowPos(hwnd_, HWND_TOPMOST, x, y, w_px, h_px, SWP_NOACTIVATE);
    } else {
        SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, w_px, h_px, SWP_NOMOVE | SWP_NOACTIVATE);
    }
    host_.Resize(static_cast<uint32_t>(std::max(1, w_px)),
                 static_cast<uint32_t>(std::max(1, h_px)), dpi);
}

void QuickSearchBar::RunQueryNow() {
    const auto t0 = std::chrono::steady_clock::now();
    results_.clear();
    total_file_matches_ = 0;

    if (query_.empty()) {
        results_ = app_indexer_.TopApps(6);
        selected_idx_ = 0;
        scroll_top_ = 0;
        user_picked_item_ = false;
        last_elapsed_ms_ = 0.0;
        return;
    }

    // 1. Search installed apps first (fast, Pinyin-enabled, frequency-ranked)
    auto app_hits = app_indexer_.Search(query_, 8);
    std::unordered_set<std::wstring> seen_paths;
    for (auto& a : app_hits) {
        seen_paths.insert(ToLowerWide(a.target_path));
        seen_paths.insert(ToLowerWide(a.launch_path));
        results_.push_back(std::move(a));
    }

    // 2. Search full-disk BLK6 index (zero-copy memory-mapped, ~5ms across 1M+ files)
    const core::BlkIndex* idx = callbacks_.get_file_index ? callbacks_.get_file_index() : nullptr;
    if (idx && idx->IsOpen()) {
        core::BlkSearchQuery bq;
        bq.text = query_;
        bq.max_results = 36;
        const auto fres = idx->Search(bq, nullptr);
        total_file_matches_ = fres.total_matches;
        for (const auto& h : fres.hits) {
            if (seen_paths.count(ToLowerWide(h.full_path)) > 0) continue;
            SearchResultItem item;
            const bool is_dir = (h.flags & core::kBlkFlagDir) != 0;
            item.kind = is_dir ? SearchItemKind::Folder : SearchItemKind::File;
            item.title = h.name;
            item.subtitle = core::ParentDirectoryPath(h.full_path);
            item.launch_path = h.full_path;
            item.target_path = h.full_path;
            item.extension_lower = is_dir ? std::wstring{} : GetExtensionLower(h.name);
            item.flags = h.flags;
            item.score = h.score + app_indexer_.GetUsageBoost(h.full_path);
            results_.push_back(std::move(item));
            if (results_.size() >= 40) break;
        }
    }

    const auto t1 = std::chrono::steady_clock::now();
    last_elapsed_ms_ = std::chrono::duration<double, std::milli>(t1 - t0).count();

    selected_idx_ = 0;
    hovered_idx_ = -1;
    scroll_top_ = 0;
    user_picked_item_ = false;
}

void QuickSearchBar::EnsureSelectionVisible() {
    if (results_.empty()) {
        selected_idx_ = 0;
        scroll_top_ = 0;
        return;
    }
    selected_idx_ = std::clamp(selected_idx_, 0, static_cast<int>(results_.size()) - 1);
    if (selected_idx_ < scroll_top_) {
        scroll_top_ = selected_idx_;
    } else if (selected_idx_ >= scroll_top_ + kMaxVisibleRows) {
        scroll_top_ = selected_idx_ - kMaxVisibleRows + 1;
    }
}

void QuickSearchBar::ExecuteSelected(bool run_as_admin) {
    if (selected_idx_ >= 0 && selected_idx_ < static_cast<int>(results_.size())) {
        const auto item = results_[static_cast<size_t>(selected_idx_)];
        app_indexer_.RecordUsage(item.launch_path);
        Hide();
        if (item.kind == SearchItemKind::Folder && callbacks_.on_open_in_folder) {
            // Opening a folder directly navigates Blink into it
            if (callbacks_.on_expand_to_blink && !item.target_path.empty()) {
                LaunchItemWithFreshEnv(item.launch_path, run_as_admin);
                return;
            }
        }
        LaunchItemWithFreshEnv(item.launch_path, run_as_admin);
        return;
    }

    // Fallback: if user typed a raw path (e.g., C:\Windows) or URL, open it directly
    if (!query_.empty()) {
        const std::wstring q = query_;
        Hide();
        LaunchItemWithFreshEnv(q, run_as_admin);
    }
}

void QuickSearchBar::HandleTabKey() {
    if (user_picked_item_ && selected_idx_ >= 0 && selected_idx_ < static_cast<int>(results_.size())) {
        const std::wstring target = results_[static_cast<size_t>(selected_idx_)].target_path;
        Hide();
        if (callbacks_.on_open_in_folder) {
            callbacks_.on_open_in_folder(target);
        } else {
            RevealInFileManagerFallback(target);
        }
        return;
    }

    // Not explicitly picking a single file -> expand straight into full Blink File Manager
    // (showing full-disk search results if query_ is non-empty, or Blink Home if empty).
    const std::wstring q = query_;
    Hide();
    if (callbacks_.on_expand_to_blink) {
        callbacks_.on_expand_to_blink(q);
    }
}

void QuickSearchBar::CopyTextToClipboard(const std::wstring& text) const {
    if (text.empty() || !OpenClipboard(hwnd_)) return;
    EmptyClipboard();
    const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (mem) {
        void* dst = GlobalLock(mem);
        if (dst) {
            memcpy(dst, text.c_str(), bytes);
            GlobalUnlock(mem);
            SetClipboardData(CF_UNICODETEXT, mem);
        } else {
            GlobalFree(mem);
        }
    }
    CloseClipboard();
}

void QuickSearchBar::ShowItemContextMenu(int item_idx, POINT screen_pt) {
    if (item_idx < 0 || item_idx >= static_cast<int>(results_.size())) return;
    selected_idx_ = item_idx;
    user_picked_item_ = true;
    Render();

    const auto item = results_[static_cast<size_t>(item_idx)];
    HMENU menu = CreatePopupMenu();
    if (!menu) return;

    AppendMenuW(menu, MF_STRING, kCmdOpen,
                item.kind == SearchItemKind::Application ? L"启动应用\tEnter" : L"打开\tEnter");
    AppendMenuW(menu, MF_STRING, kCmdOpenFolder, L"打开文件所在位置 (Blink)\tTab");
    if (item.kind == SearchItemKind::Application || item.extension_lower == L".exe" ||
        item.extension_lower == L".bat" || item.extension_lower == L".cmd") {
        AppendMenuW(menu, MF_STRING, kCmdRunAdmin, L"以管理员身份运行");
    }
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kCmdCopyPath, L"复制完整路径");

    suppress_deactivate_hide_ = true;
    const UINT cmd = static_cast<UINT>(
        TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_LEFTALIGN,
                         screen_pt.x, screen_pt.y, hwnd_, nullptr));
    suppress_deactivate_hide_ = false;
    DestroyMenu(menu);

    if (cmd == kCmdOpen) {
        ExecuteSelected(false);
    } else if (cmd == kCmdOpenFolder) {
        const std::wstring target = item.target_path;
        Hide();
        if (callbacks_.on_open_in_folder) {
            callbacks_.on_open_in_folder(target);
        } else {
            RevealInFileManagerFallback(target);
        }
    } else if (cmd == kCmdRunAdmin) {
        ExecuteSelected(true);
    } else if (cmd == kCmdCopyPath) {
        CopyTextToClipboard(item.target_path);
    } else if (visible_ && edit_hwnd_) {
        SetFocus(edit_hwnd_);
    }
}

int QuickSearchBar::HitTestRow(float dip_x, float dip_y) const {
    if (results_.empty()) return -1;
    if (dip_x < 8.0f || dip_x > static_cast<float>(kBarWidthDip) - 8.0f) return -1;
    const float list_top = static_cast<float>(kInputHeightDip) + 4.0f;
    if (dip_y < list_top) return -1;
    const int rel = static_cast<int>((dip_y - list_top) / static_cast<float>(kRowHeightDip));
    if (rel < 0 || rel >= kMaxVisibleRows) return -1;
    const int idx = scroll_top_ + rel;
    if (idx < 0 || idx >= static_cast<int>(results_.size())) return -1;
    return idx;
}

void QuickSearchBar::Render() {
    auto* dc = host_.BeginDraw();
    if (!dc) return;

    const float W = host_.WidthDip();
    const float H = host_.HeightDip();
    const bool is_aero = (theme_.backdrop == core::BackdropMode::AeroGlass);
    const bool is_hollow = (theme_.backdrop == core::BackdropMode::HollowGlass);

    dc->Clear(ToD2D(palette_.window_tint));

    // Aero diagonal reflection streaks & top glossy sheen
    if (is_aero) {
        D2D1_GRADIENT_STOP sheen_stops[2] = {
            {0.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, palette_.is_dark ? 0.16f : 0.34f)},
            {1.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.0f)},
        };
        Microsoft::WRL::ComPtr<ID2D1GradientStopCollection> sc;
        Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush> sheen_br;
        if (SUCCEEDED(dc->CreateGradientStopCollection(sheen_stops, 2, &sc)) &&
            SUCCEEDED(dc->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties({0.0f, 0.0f}, {0.0f, 34.0f}), sc.Get(), &sheen_br))) {
            dc->FillRectangle(D2D1::RectF(0.0f, 0.0f, W, 34.0f), sheen_br.Get());
        }
    }

    // Outer crystal rim for Hollow Glass / Aero / standard border
    {
        auto border_br = host_.CreateBrush(is_hollow
            ? core::ColorRgba{1.0f, 1.0f, 1.0f, palette_.is_dark ? 0.30f : 0.65f}
            : palette_.border);
        dc->DrawRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(0.75f, 0.75f, W - 0.75f, H - 0.75f), 10.0f, 10.0f),
            border_br.Get(), is_hollow ? 1.4f : 1.0f);
    }

    // Magnifying glass icon on the left
    ui::DrawFluentGlyph(dc, {18.0f, 20.0f, 40.0f, 42.0f}, ui::FluentGlyph::Search, palette_.accent, 1.75f);

    // Search text + caret + selection synced from hidden EDIT
    const float text_x = 52.0f;
    const float text_r = W - 122.0f;
    const D2D1_RECT_F input_rc = D2D1::RectF(text_x, 12.0f, text_r, 50.0f);

    auto fmt_input = host_.CreateTextFormat(L"Segoe UI Variable Display", 19.0f,
                                            DWRITE_FONT_WEIGHT_NORMAL,
                                            DWRITE_TEXT_ALIGNMENT_LEADING,
                                            DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    fmt_input->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);

    if (query_.empty()) {
        auto ph_br = host_.CreateBrush(palette_.text_secondary);
        const wchar_t* ph = L"搜索应用、全盘文件，或按 Tab 展开 Blink…";
        dc->DrawTextW(ph, static_cast<UINT32>(wcslen(ph)), fmt_input.Get(), input_rc, ph_br.Get());
        if (caret_visible_) {
            auto caret_br = host_.CreateBrush(palette_.accent);
            dc->FillRectangle(D2D1::RectF(text_x, 18.0f, text_x + 2.0f, 44.0f), caret_br.Get());
        }
    } else {
        DWORD sel_start = 0, sel_end = 0;
        if (edit_hwnd_) {
            SendMessageW(edit_hwnd_, EM_GETSEL,
                         reinterpret_cast<WPARAM>(&sel_start),
                         reinterpret_cast<LPARAM>(&sel_end));
        }

        Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
        if (SUCCEEDED(host_.DWrite()->CreateTextLayout(
                query_.c_str(), static_cast<UINT32>(query_.size()),
                fmt_input.Get(), 4000.0f, 38.0f, &layout)) && layout) {
            DWRITE_HIT_TEST_METRICS htm{};
            float caret_px = 0.0f, caret_py = 0.0f;
            layout->HitTestTextPosition(sel_end, FALSE, &caret_px, &caret_py, &htm);

            const float avail_w = text_r - text_x;
            const float scroll_x = (caret_px > avail_w - 8.0f) ? (caret_px - avail_w + 16.0f) : 0.0f;

            dc->PushAxisAlignedClip(input_rc, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

            if (sel_end > sel_start) {
                float sx1 = 0.0f, sy1 = 0.0f, sx2 = 0.0f, sy2 = 0.0f;
                DWRITE_HIT_TEST_METRICS m1{}, m2{};
                layout->HitTestTextPosition(sel_start, FALSE, &sx1, &sy1, &m1);
                layout->HitTestTextPosition(sel_end, FALSE, &sx2, &sy2, &m2);
                auto sel_br = host_.CreateBrush(core::ColorRgba{
                    palette_.accent.r, palette_.accent.g, palette_.accent.b, 0.35f});
                dc->FillRoundedRectangle(
                    D2D1::RoundedRect(D2D1::RectF(text_x + sx1 - scroll_x, 17.0f,
                                                  text_x + sx2 - scroll_x, 45.0f), 4.0f, 4.0f),
                    sel_br.Get());
            }

            auto txt_br = host_.CreateBrush(palette_.text_primary);
            dc->DrawTextLayout(D2D1::Point2F(text_x - scroll_x, 12.0f), layout.Get(), txt_br.Get());

            if (caret_visible_) {
                auto caret_br = host_.CreateBrush(palette_.accent);
                const float cx = text_x + caret_px - scroll_x;
                dc->FillRectangle(D2D1::RectF(cx, 18.0f, cx + 2.0f, 44.0f), caret_br.Get());
            }
            dc->PopAxisAlignedClip();
        }
    }

    // Right-side "Tab 展开" pill badge inside input bar
    {
        const D2D1_RECT_F pill_rc = D2D1::RectF(W - 112.0f, 18.0f, W - 16.0f, 44.0f);
        auto pill_bg = host_.CreateBrush(palette_.card_hover);
        auto pill_bd = host_.CreateBrush(palette_.border);
        dc->FillRoundedRectangle(D2D1::RoundedRect(pill_rc, 6.0f, 6.0f), pill_bg.Get());
        dc->DrawRoundedRectangle(D2D1::RoundedRect(pill_rc, 6.0f, 6.0f), pill_bd.Get(), 1.0f);

        auto fmt_badge = host_.CreateTextFormat(L"Segoe UI Variable Text", 11.5f,
                                                DWRITE_FONT_WEIGHT_MEDIUM,
                                                DWRITE_TEXT_ALIGNMENT_CENTER,
                                                DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        auto txt_br = host_.CreateBrush(palette_.text_secondary);
        const wchar_t* badge_txt = user_picked_item_ ? L"Tab 定位目录" : L"Tab 展开 Blink";
        dc->DrawTextW(badge_txt, static_cast<UINT32>(wcslen(badge_txt)), fmt_badge.Get(), pill_rc, txt_br.Get());
    }

    // Divider line under input bar
    auto div_br = host_.CreateBrush(palette_.border);
    dc->DrawLine({14.0f, static_cast<float>(kInputHeightDip)},
                 {W - 14.0f, static_cast<float>(kInputHeightDip)}, div_br.Get(), 1.0f);

    // Result rows
    const int visible_rows = std::min<int>(static_cast<int>(results_.size()) - scroll_top_, kMaxVisibleRows);
    if (visible_rows > 0) {
        auto fmt_title = host_.CreateTextFormat(L"Segoe UI Variable Text", 13.5f,
                                                DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                                DWRITE_TEXT_ALIGNMENT_LEADING,
                                                DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        auto fmt_sub = host_.CreateTextFormat(L"Segoe UI Variable Text", 11.0f,
                                              DWRITE_FONT_WEIGHT_NORMAL,
                                              DWRITE_TEXT_ALIGNMENT_LEADING,
                                              DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        auto fmt_tag = host_.CreateTextFormat(L"Segoe UI Variable Text", 10.5f,
                                              DWRITE_FONT_WEIGHT_MEDIUM,
                                              DWRITE_TEXT_ALIGNMENT_CENTER,
                                              DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        fmt_title->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        fmt_sub->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);

        DWRITE_TRIMMING trim{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
        Microsoft::WRL::ComPtr<IDWriteInlineObject> ellipsis;
        if (SUCCEEDED(host_.DWrite()->CreateEllipsisTrimmingSign(fmt_title.Get(), &ellipsis))) {
            fmt_title->SetTrimming(&trim, ellipsis.Get());
            fmt_sub->SetTrimming(&trim, ellipsis.Get());
        }

        auto txt_pri = host_.CreateBrush(palette_.text_primary);
        auto txt_sec = host_.CreateBrush(palette_.text_secondary);
        auto sel_fill = host_.CreateBrush(palette_.card_active);
        auto hov_fill = host_.CreateBrush(palette_.card_hover);
        auto acc_br = host_.CreateBrush(palette_.accent);

        for (int i = 0; i < visible_rows; ++i) {
            const int idx = scroll_top_ + i;
            const auto& item = results_[static_cast<size_t>(idx)];
            const float y = static_cast<float>(kInputHeightDip) + 4.0f + i * static_cast<float>(kRowHeightDip);
            const D2D1_RECT_F row_rc = D2D1::RectF(10.0f, y + 2.0f, W - 10.0f, y + kRowHeightDip - 2.0f);

            if (idx == selected_idx_) {
                dc->FillRoundedRectangle(D2D1::RoundedRect(row_rc, 8.0f, 8.0f), sel_fill.Get());
                dc->FillRoundedRectangle(
                    D2D1::RoundedRect(D2D1::RectF(12.0f, y + 11.0f, 15.5f, y + kRowHeightDip - 11.0f), 2.0f, 2.0f),
                    acc_br.Get());
            } else if (idx == hovered_idx_) {
                dc->FillRoundedRectangle(D2D1::RoundedRect(row_rc, 8.0f, 8.0f), hov_fill.Get());
            }

            // Native system icon (32x32 -> triggers crisp SHGFI_LARGEICON + real .lnk/.exe app icon)
            const ui::RectF icon_rc{20.0f, y + 8.0f, 52.0f, y + 40.0f};
            std::wstring ext_nodot = item.extension_lower;
            if (!ext_nodot.empty() && ext_nodot.front() == L'.') ext_nodot.erase(ext_nodot.begin());
            ui::DrawSystemFileIcon(
                dc, icon_rc, item.launch_path, ext_nodot,
                GuessCategory(item),
                item.kind == SearchItemKind::Folder,
                (item.flags & core::kBlkFlagReparse) != 0,
                (item.flags & core::kBlkFlagCloudOffline) != 0,
                false, palette_.is_dark);

            // Title & subtitle
            const D2D1_RECT_F title_rc = D2D1::RectF(60.0f, y + 5.0f, W - 92.0f, y + 25.0f);
            const D2D1_RECT_F sub_rc = D2D1::RectF(60.0f, y + 24.0f, W - 92.0f, y + 43.0f);
            dc->DrawTextW(item.title.c_str(), static_cast<UINT32>(item.title.size()),
                          fmt_title.Get(), title_rc, txt_pri.Get());
            dc->DrawTextW(item.subtitle.c_str(), static_cast<UINT32>(item.subtitle.size()),
                          fmt_sub.Get(), sub_rc, txt_sec.Get());

            // Kind tag on the right
            const wchar_t* tag_txt = (item.kind == SearchItemKind::Application) ? L"应用"
                                   : (item.kind == SearchItemKind::Folder)      ? L"文件夹"
                                                                                : L"文件";
            const D2D1_RECT_F tag_rc = D2D1::RectF(W - 80.0f, y + 14.0f, W - 22.0f, y + 34.0f);
            auto tag_bg = host_.CreateBrush(item.kind == SearchItemKind::Application
                ? core::ColorRgba{palette_.accent.r, palette_.accent.g, palette_.accent.b, 0.22f}
                : palette_.card_hover);
            dc->FillRoundedRectangle(D2D1::RoundedRect(tag_rc, 5.0f, 5.0f), tag_bg.Get());
            dc->DrawTextW(tag_txt, static_cast<UINT32>(wcslen(tag_txt)), fmt_tag.Get(), tag_rc,
                          item.kind == SearchItemKind::Application ? acc_br.Get() : txt_sec.Get());
        }
    }

    // Bottom status / shortcut hint footer
    {
        const float fy = H - static_cast<float>(kFooterHeightDip);
        dc->DrawLine({14.0f, fy}, {W - 14.0f, fy}, div_br.Get(), 1.0f);

        auto fmt_foot_l = host_.CreateTextFormat(L"Segoe UI Variable Text", 11.0f,
                                                 DWRITE_FONT_WEIGHT_NORMAL,
                                                 DWRITE_TEXT_ALIGNMENT_LEADING,
                                                 DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        auto fmt_foot_r = host_.CreateTextFormat(L"Segoe UI Variable Text", 11.0f,
                                                 DWRITE_FONT_WEIGHT_NORMAL,
                                                 DWRITE_TEXT_ALIGNMENT_TRAILING,
                                                 DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        auto txt_sec = host_.CreateBrush(palette_.text_secondary);

        std::wstring left_str;
        if (query_.empty()) {
            left_str = L"Blink Ray · 已索引 " + std::to_wstring(app_indexer_.Count()) + L" 个应用";
        } else {
            wchar_t buf[160]{};
            swprintf_s(buf, L"命中 %zu 项（全盘文件 %u 项 · %.1f ms）",
                       results_.size(), total_file_matches_, last_elapsed_ms_);
            left_str = buf;
        }
        const std::wstring right_str = user_picked_item_
            ? L"↑↓ 选择  Enter 打开  Tab 定位所在目录  右键 更多"
            : L"↑↓ 选择  Enter 打开  Tab 展开 Blink 窗口  Esc 关闭";

        dc->DrawTextW(left_str.c_str(), static_cast<UINT32>(left_str.size()),
                      fmt_foot_l.Get(), D2D1::RectF(16.0f, fy, W * 0.48f, H), txt_sec.Get());
        dc->DrawTextW(right_str.c_str(), static_cast<UINT32>(right_str.size()),
                      fmt_foot_r.Get(), D2D1::RectF(W * 0.45f, fy, W - 16.0f, H), txt_sec.Get());
    }

    host_.EndDraw(true);
}

LRESULT CALLBACK QuickSearchBar::StaticWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    QuickSearchBar* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        self = static_cast<QuickSearchBar*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        self->hwnd_ = hwnd;
    } else {
        self = reinterpret_cast<QuickSearchBar*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    return self ? self->WndProc(msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT CALLBACK QuickSearchBar::StaticEditProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* self = reinterpret_cast<QuickSearchBar*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    return self ? self->EditProc(msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT QuickSearchBar::EditProc(UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_KEYDOWN) {
        caret_visible_ = true;
        if (wp == VK_ESCAPE) {
            Hide();
            return 0;
        }
        if (wp == VK_RETURN) {
            ExecuteSelected((GetKeyState(VK_CONTROL) & 0x8000) != 0 && (GetKeyState(VK_SHIFT) & 0x8000) != 0);
            return 0;
        }
        if (wp == VK_TAB) {
            HandleTabKey();
            return 0;
        }
        if (wp == VK_DOWN) {
            if (!results_.empty()) {
                if (!user_picked_item_) {
                    user_picked_item_ = true;
                    if (results_.size() > 1) selected_idx_ = 1;
                } else {
                    selected_idx_ = (selected_idx_ + 1) % static_cast<int>(results_.size());
                }
                EnsureSelectionVisible();
                Render();
            }
            return 0;
        }
        if (wp == VK_UP) {
            if (!results_.empty()) {
                user_picked_item_ = true;
                selected_idx_ = (selected_idx_ - 1 + static_cast<int>(results_.size())) %
                                static_cast<int>(results_.size());
                EnsureSelectionVisible();
                Render();
            }
            return 0;
        }
        if (wp == 'A' && (GetKeyState(VK_CONTROL) & 0x8000)) {
            SendMessageW(edit_hwnd_, EM_SETSEL, 0, -1);
            Render();
            return 0;
        }
        // Left / Right / Home / End / Backspace / Delete pass through to EDIT so cursor moves naturally!
        const LRESULT r = CallWindowProcW(orig_edit_proc_, edit_hwnd_, msg, wp, lp);
        Render();
        return r;
    }
    if (msg == WM_CHAR) {
        if (wp == VK_TAB || wp == VK_RETURN || wp == VK_ESCAPE || wp == 1) return 0; // Suppress system beep
    }
    const LRESULT r = CallWindowProcW(orig_edit_proc_, edit_hwnd_, msg, wp, lp);
    if (msg == WM_KEYUP || msg == WM_LBUTTONDOWN || msg == WM_LBUTTONDBLCLK ||
        msg == WM_LBUTTONUP || (msg == WM_MOUSEMOVE && (wp & MK_LBUTTON)) ||
        msg == WM_PASTE || msg == WM_CUT || msg == WM_CLEAR || msg == WM_UNDO ||
        msg == EM_SETSEL || msg == WM_IME_COMPOSITION || msg == WM_IME_ENDCOMPOSITION) {
        Render();
    }
    return r;
}

LRESULT QuickSearchBar::WndProc(UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_ACTIVATE:
            if (LOWORD(wp) == WA_INACTIVE && !suppress_deactivate_hide_) {
                Hide();
            }
            return 0;
        case WM_TIMER:
            if (wp == kCaretTimerId && visible_) {
                caret_visible_ = !caret_visible_;
                Render();
            }
            return 0;
        case kMsgAppIndexReady:
            if (visible_) {
                RunQueryNow();
                UpdateWindowHeight(false);
                Render();
            }
            return 0;
        case WM_COMMAND:
            if (HIWORD(wp) == EN_CHANGE && reinterpret_cast<HWND>(lp) == edit_hwnd_) {
                wchar_t buf[512]{};
                GetWindowTextW(edit_hwnd_, buf, static_cast<int>(std::size(buf)));
                query_ = buf;
                caret_visible_ = true;
                RunQueryNow();
                UpdateWindowHeight(false);
                Render();
            }
            return 0;
        case WM_MOUSEMOVE: {
            const float sc = 96.0f / host_.Dpi();
            const int hit = HitTestRow(GET_X_LPARAM(lp) * sc, GET_Y_LPARAM(lp) * sc);
            if (hit != hovered_idx_) {
                hovered_idx_ = hit;
                Render();
            }
            return 0;
        }
        case WM_LBUTTONDOWN: {
            const float sc = 96.0f / host_.Dpi();
            const float dx = GET_X_LPARAM(lp) * sc;
            const float dy = GET_Y_LPARAM(lp) * sc;
            // Click on right-side "Tab 展开" pill
            if (dy >= 14.0f && dy <= 48.0f && dx >= static_cast<float>(kBarWidthDip) - 116.0f) {
                HandleTabKey();
                return 0;
            }
            const int hit = HitTestRow(dx, dy);
            if (hit >= 0) {
                selected_idx_ = hit;
                user_picked_item_ = true;
                ExecuteSelected(false);
            } else if (edit_hwnd_) {
                SetFocus(edit_hwnd_);
            }
            return 0;
        }
        case WM_RBUTTONUP: {
            const float sc = 96.0f / host_.Dpi();
            const int hit = HitTestRow(GET_X_LPARAM(lp) * sc, GET_Y_LPARAM(lp) * sc);
            if (hit >= 0) {
                POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
                ClientToScreen(hwnd_, &pt);
                ShowItemContextMenu(hit, pt);
            }
            return 0;
        }
        case WM_MOUSEWHEEL: {
            if (static_cast<int>(results_.size()) > kMaxVisibleRows) {
                const int delta = GET_WHEEL_DELTA_WPARAM(wp);
                scroll_top_ -= (delta > 0) ? 2 : -2;
                scroll_top_ = std::clamp(scroll_top_, 0,
                                         std::max(0, static_cast<int>(results_.size()) - kMaxVisibleRows));
                Render();
            }
            return 0;
        }
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            BeginPaint(hwnd_, &ps);
            EndPaint(hwnd_, &ps);
            Render();
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        default:
            break;
    }
    return DefWindowProcW(hwnd_, msg, wp, lp);
}

} // namespace blink::quicksearch

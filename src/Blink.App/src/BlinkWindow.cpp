#include "BlinkWindow.h"

#include <algorithm>
#include <fstream>
#include <psapi.h>
#include <windowsx.h>

namespace blink::app {

namespace {

constexpr core::ColorRgba kAccentSwatches[] = {
    {0.29f, 0.62f, 1.00f, 1.0f}, // Fluent Sky
    {0.56f, 0.44f, 0.98f, 1.0f}, // Iris Violet
    {0.16f, 0.76f, 0.62f, 1.0f}, // Mint Teal
    {0.96f, 0.56f, 0.24f, 1.0f}, // Warm Amber
    {0.93f, 0.36f, 0.54f, 1.0f}, // Rose Coral
};

double CurrentWorkingSetMb() {
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    if (GetProcessMemoryInfo(GetCurrentProcess(),
                             reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc),
                             sizeof(pmc))) {
        return static_cast<double>(pmc.WorkingSetSize) / (1024.0 * 1024.0);
    }
    return 0.0;
}

std::wstring DriveTypeName(UINT t) {
    switch (t) {
        case DRIVE_FIXED: return L"本地磁盘";
        case DRIVE_REMOVABLE: return L"可移动设备";
        case DRIVE_REMOTE: return L"网络映射盘";
        case DRIVE_CDROM: return L"光驱 / ISO";
        case DRIVE_RAMDISK: return L"内存盘";
        default: return L"存储卷";
    }
}

} // namespace

BlinkWindow::BlinkWindow(StartupOptions opts)
    : opts_(std::move(opts)) {
    theme_cfg_.accent = core::QuerySystemAccentColor();
    palette_ = core::ResolvePalette(theme_cfg_);

    tabs_.push_back({L"主页 · 快速访问", L"Blink://Home"});
    tabs_.push_back({L"工作区 · Blink v2", L"D:\\Work\\project\\Blink_文件管理器"});
    tabs_.push_back({L"下载", L"C:\\Users\\Downloads"});
}

BlinkWindow::~BlinkWindow() {
    if (hwnd_ && animating_) {
        KillTimer(hwnd_, kAnimTimerId);
    }
}

bool BlinkWindow::Create(HINSTANCE instance, int cmd_show) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
    wc.lpfnWndProc = &BlinkWindow::StaticWndProc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"BlinkV2MainWindowClass";
    RegisterClassExW(&wc);

    const DWORD style = WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN;
    const DWORD ex_style = WS_EX_NOREDIRECTIONBITMAP;

    hwnd_ = CreateWindowExW(
        ex_style,
        wc.lpszClassName,
        L"Blink v2",
        style,
        CW_USEDEFAULT, CW_USEDEFAULT,
        1180, 740,
        nullptr, nullptr, instance, this);
    if (!hwnd_) return false;

    const float dpi = static_cast<float>(GetDpiForWindow(hwnd_));
    RECT rc{};
    GetClientRect(hwnd_, &rc);
    const uint32_t w = static_cast<uint32_t>(std::max<LONG>(1, rc.right - rc.left));
    const uint32_t h = static_cast<uint32_t>(std::max<LONG>(1, rc.bottom - rc.top));

    if (!host_.Initialize(hwnd_, w, h, dpi)) return false;
    InitTextFormats();
    RefreshTheme();

    // Ensure non-client frame recalculates once before showing.
    SetWindowPos(hwnd_, nullptr, 0, 0, 0, 0,
                 SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER);
    ShowWindow(hwnd_, cmd_show);
    UpdateWindow(hwnd_);

    QueryDrivesAsync();
    Render();
    return true;
}

int BlinkWindow::RunMessageLoop() {
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return static_cast<int>(msg.wParam);
}

LRESULT CALLBACK BlinkWindow::StaticWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    BlinkWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        self = static_cast<BlinkWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        self->hwnd_ = hwnd;
    } else {
        self = reinterpret_cast<BlinkWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    return self ? self->WndProc(msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT BlinkWindow::WndProc(UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_NCCALCSIZE:
            return OnNcCalcSize(wp, lp);
        case WM_NCHITTEST:
            return OnNcHitTest({GET_X_LPARAM(lp), GET_Y_LPARAM(lp)});
        case WM_GETMINMAXINFO: {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lp);
            mmi->ptMinTrackSize = {760, 480};
            return 0;
        }
        case WM_SIZE:
            if (wp != SIZE_MINIMIZED) {
                OnSize(LOWORD(lp), HIWORD(lp));
            }
            return 0;
        case WM_DPICHANGED: {
            const auto* suggested = reinterpret_cast<RECT*>(lp);
            SetWindowPos(hwnd_, nullptr, suggested->left, suggested->top,
                         suggested->right - suggested->left, suggested->bottom - suggested->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
            RECT rc{};
            GetClientRect(hwnd_, &rc);
            host_.Resize(static_cast<uint32_t>(std::max<LONG>(1, rc.right - rc.left)),
                         static_cast<uint32_t>(std::max<LONG>(1, rc.bottom - rc.top)),
                         static_cast<float>(HIWORD(wp)));
            Render();
            return 0;
        }
        case WM_SETTINGCHANGE:
            RefreshTheme();
            Render();
            return 0;
        case WM_MOUSEMOVE: {
            const float scale = 96.0f / host_.Dpi();
            OnMouseMove(static_cast<float>(GET_X_LPARAM(lp)) * scale,
                        static_cast<float>(GET_Y_LPARAM(lp)) * scale);
            return 0;
        }
        case WM_MOUSELEAVE:
            OnMouseLeave();
            return 0;
        case WM_LBUTTONUP: {
            const float scale = 96.0f / host_.Dpi();
            OnLButtonUp(static_cast<float>(GET_X_LPARAM(lp)) * scale,
                        static_cast<float>(GET_Y_LPARAM(lp)) * scale);
            return 0;
        }
        case WM_TIMER:
            OnTimer(wp);
            return 0;
        case kMsgDrivesReady:
            Render();
            return 0;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            BeginPaint(hwnd_, &ps);
            Render();
            EndPaint(hwnd_, &ps);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        default:
            return DefWindowProcW(hwnd_, msg, wp, lp);
    }
}

LRESULT BlinkWindow::OnNcCalcSize(WPARAM wp, LPARAM lp) {
    if (!wp) return 0;
    auto* params = reinterpret_cast<NCCALCSIZE_PARAMS*>(lp);
    if (IsZoomed(hwnd_)) {
        MONITORINFO mi{sizeof(mi)};
        if (GetMonitorInfoW(MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST), &mi)) {
            params->rgrc[0] = mi.rcWork;
        }
    }
    return 0;
}

LRESULT BlinkWindow::OnNcHitTest(POINT screen_pt) {
    RECT wr{};
    GetWindowRect(hwnd_, &wr);
    const int border = static_cast<int>(6.0f * host_.Dpi() / 96.0f);

    if (!IsZoomed(hwnd_)) {
        const bool left = screen_pt.x < wr.left + border;
        const bool right = screen_pt.x >= wr.right - border;
        const bool top = screen_pt.y < wr.top + border;
        const bool bottom = screen_pt.y >= wr.bottom - border;
        if (top && left) return HTTOPLEFT;
        if (top && right) return HTTOPRIGHT;
        if (bottom && left) return HTBOTTOMLEFT;
        if (bottom && right) return HTBOTTOMRIGHT;
        if (left) return HTLEFT;
        if (right) return HTRIGHT;
        if (top) return HTTOP;
        if (bottom) return HTBOTTOM;
    }

    POINT client_pt = screen_pt;
    ScreenToClient(hwnd_, &client_pt);
    const float scale = 96.0f / host_.Dpi();
    const float x = static_cast<float>(client_pt.x) * scale;
    const float y = static_cast<float>(client_pt.y) * scale;

    if (max_button_rect_.Contains(x, y)) {
        return HTMAXBUTTON; // Enables native Win11 Snap Layouts flyout!
    }

    if (y < kTitleBarHeight) {
        for (const auto& h : hits_) {
            if (h.rect.Contains(x, y)) return HTCLIENT;
        }
        return HTCAPTION;
    }
    return HTCLIENT;
}

void BlinkWindow::OnSize(uint32_t width_px, uint32_t height_px) {
    if (width_px == 0 || height_px == 0) return;
    host_.Resize(width_px, height_px, static_cast<float>(GetDpiForWindow(hwnd_)));
    Render();
}

void BlinkWindow::OnMouseMove(float x_dip, float y_dip) {
    if (!tracking_mouse_) {
        TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd_, 0};
        TrackMouseEvent(&tme);
        tracking_mouse_ = true;
    }
    int found = -1;
    for (int i = static_cast<int>(hits_.size()) - 1; i >= 0; --i) {
        if (hits_[static_cast<size_t>(i)].rect.Contains(x_dip, y_dip)) {
            found = i;
            break;
        }
    }
    if (found != hovered_hit_) {
        hovered_hit_ = found;
        Render();
    }
}

void BlinkWindow::OnMouseLeave() {
    tracking_mouse_ = false;
    if (hovered_hit_ != -1) {
        hovered_hit_ = -1;
        Render();
    }
}

void BlinkWindow::OnLButtonUp(float x_dip, float y_dip) {
    for (int i = static_cast<int>(hits_.size()) - 1; i >= 0; --i) {
        const auto& h = hits_[static_cast<size_t>(i)];
        if (!h.rect.Contains(x_dip, y_dip)) continue;

        switch (h.kind) {
            case HitKind::CaptionMin:
                ShowWindow(hwnd_, SW_MINIMIZE);
                return;
            case HitKind::CaptionMax:
                ShowWindow(hwnd_, IsZoomed(hwnd_) ? SW_RESTORE : SW_MAXIMIZE);
                return;
            case HitKind::CaptionClose:
                PostMessageW(hwnd_, WM_CLOSE, 0, 0);
                return;
            case HitKind::TabSelect:
                active_tab_ = h.param;
                KickAnimation();
                Render();
                return;
            case HitKind::TabClose:
                if (tabs_.size() > 1 && h.param >= 0 && h.param < static_cast<int>(tabs_.size())) {
                    tabs_.erase(tabs_.begin() + h.param);
                    active_tab_ = std::min(active_tab_, static_cast<int>(tabs_.size()) - 1);
                    KickAnimation();
                    Render();
                }
                return;
            case HitKind::TabAdd:
                if (tabs_.size() < 8) {
                    const int num = static_cast<int>(tabs_.size()) + 1;
                    tabs_.push_back({L"新标签页 " + std::to_wstring(num), L"Blink://NewTab"});
                    active_tab_ = static_cast<int>(tabs_.size()) - 1;
                    KickAnimation();
                    Render();
                }
                return;
            case HitKind::SidebarItem:
                active_sidebar_ = h.param;
                Render();
                return;
            case HitKind::BackdropMode:
                theme_cfg_.backdrop = static_cast<core::BackdropMode>(h.param);
                RefreshTheme();
                Render();
                return;
            case HitKind::ColorMode:
                theme_cfg_.color_mode = static_cast<core::ColorMode>(h.param);
                RefreshTheme();
                Render();
                return;
            case HitKind::AccentSwatch:
                if (h.param >= 0 && h.param < static_cast<int>(std::size(kAccentSwatches))) {
                    theme_cfg_.accent = kAccentSwatches[h.param];
                    RefreshTheme();
                    Render();
                }
                return;
            case HitKind::AnimPreset:
                theme_cfg_.animation = static_cast<core::AnimationPreset>(h.param);
                KickAnimation();
                Render();
                return;
            default:
                break;
        }
    }
}

void BlinkWindow::OnTimer(UINT_PTR timer_id) {
    if (timer_id != kAnimTimerId) return;
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    const float dt = std::clamp(
        static_cast<float>(now.QuadPart - last_tick_qpc_) / static_cast<float>(opts_.qpc_freq),
        0.001f, 0.05f);
    last_tick_qpc_ = now.QuadPart;

    const bool m1 = tab_ind_x_.Step(dt, theme_cfg_.animation);
    const bool m2 = tab_ind_w_.Step(dt, theme_cfg_.animation);
    Render();

    if (!m1 && !m2) {
        KillTimer(hwnd_, kAnimTimerId);
        animating_ = false;
    }
}

void BlinkWindow::RefreshTheme() {
    palette_ = core::ResolvePalette(theme_cfg_);
    host_.ApplyWindowBackdrop(hwnd_, theme_cfg_.backdrop, palette_.is_dark);
}

void BlinkWindow::KickAnimation() {
    if (!hwnd_) return;
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    last_tick_qpc_ = now.QuadPart;
    if (!animating_) {
        SetTimer(hwnd_, kAnimTimerId, 8, nullptr);
        animating_ = true;
    }
}

void BlinkWindow::QueryDrivesAsync() {
    HWND target = hwnd_;
    pool_.Post(core::TaskLane::Realtime, [this, target]() {
        std::vector<DriveSummary> found;
        const DWORD mask = GetLogicalDrives();
        for (int i = 0; i < 26; ++i) {
            if ((mask & (1u << i)) == 0) continue;
            wchar_t root[4] = {static_cast<wchar_t>(L'A' + i), L':', L'\\', L'\0'};
            const UINT dtype = GetDriveTypeW(root);
            if (dtype == DRIVE_UNKNOWN || dtype == DRIVE_NO_ROOT_DIR) continue;

            DriveSummary d;
            d.root = root;
            d.type_text = DriveTypeName(dtype);

            wchar_t vol_name[MAX_PATH]{};
            if (GetVolumeInformationW(root, vol_name, MAX_PATH, nullptr, nullptr, nullptr, nullptr, 0) &&
                vol_name[0] != L'\0') {
                d.label = vol_name;
            } else {
                d.label = d.type_text;
            }

            ULARGE_INTEGER avail{}, total{}, free_b{};
            if (GetDiskFreeSpaceExW(root, &avail, &total, &free_b)) {
                d.total_bytes = total.QuadPart;
                d.free_bytes = avail.QuadPart;
            }
            found.push_back(std::move(d));
        }

        {
            std::lock_guard<std::mutex> lock(drives_mutex_);
            drives_ = std::move(found);
        }
        PostMessageW(target, kMsgDrivesReady, 0, 0);
    });
}

void BlinkWindow::RecordFirstFrameMetrics() {
    if (first_frame_recorded_) return;
    first_frame_recorded_ = true;

    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    startup_ms_ = static_cast<double>(now.QuadPart - opts_.start_qpc) * 1000.0 /
                  static_cast<double>(opts_.qpc_freq);
    working_set_mb_ = CurrentWorkingSetMb();

    if (opts_.measure_startup) {
        if (!opts_.measure_out_path.empty()) {
            std::ofstream out(opts_.measure_out_path, std::ios::binary | std::ios::trunc);
            if (out) {
                out << "startup_ms=" << startup_ms_ << "\n"
                    << "first_frame_ms=" << last_frame_ms_ << "\n"
                    << "working_set_mb=" << working_set_mb_ << "\n"
                    << "workers=" << pool_.WorkerCount() << "\n";
            }
        }
        PostMessageW(hwnd_, WM_CLOSE, 0, 0);
    }
}

} // namespace blink::app

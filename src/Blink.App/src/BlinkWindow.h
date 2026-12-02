#pragma once

#include "Blink/Core/Theme.h"
#include "Blink/Core/ThreadPool.h"
#include "Blink/UI/Animation.h"
#include "Blink/UI/DCompHost.h"

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>
#include <windows.h>

namespace blink::app {

enum class HitKind : uint8_t {
    None = 0,
    CaptionMin,
    CaptionMax,
    CaptionClose,
    TabSelect,
    TabClose,
    TabAdd,
    SidebarItem,
    BackdropMode,
    ColorMode,
    AccentSwatch,
    AnimPreset
};

struct HitTarget {
    ui::RectF rect;
    HitKind kind = HitKind::None;
    int param = 0;
};

struct TabState {
    std::wstring title;
    std::wstring path;
};

struct DriveSummary {
    std::wstring root;
    std::wstring label;
    std::wstring type_text;
    uint64_t total_bytes = 0;
    uint64_t free_bytes = 0;
};

struct StartupOptions {
    int64_t start_qpc = 0;
    int64_t qpc_freq = 1;
    bool measure_startup = false;
    std::wstring measure_out_path;
};

class BlinkWindow final {
public:
    explicit BlinkWindow(StartupOptions opts);
    ~BlinkWindow();

    bool Create(HINSTANCE instance, int cmd_show);
    int RunMessageLoop();

private:
    static LRESULT CALLBACK StaticWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT WndProc(UINT msg, WPARAM wp, LPARAM lp);

    LRESULT OnNcCalcSize(WPARAM wp, LPARAM lp);
    LRESULT OnNcHitTest(POINT screen_pt);
    void OnSize(uint32_t width_px, uint32_t height_px);
    void OnMouseMove(float x_dip, float y_dip);
    void OnMouseLeave();
    void OnLButtonUp(float x_dip, float y_dip);
    void OnTimer(UINT_PTR timer_id);

    void RefreshTheme();
    void KickAnimation();
    void QueryDrivesAsync();
    void RecordFirstFrameMetrics();

    // Implemented in BlinkRenderer.cpp
    void InitTextFormats();
    void Render();

    static constexpr UINT kMsgDrivesReady = WM_APP + 1;
    static constexpr UINT_PTR kAnimTimerId = 1;
    static constexpr float kTitleBarHeight = 42.0f;
    static constexpr float kSidebarWidth = 228.0f;

    StartupOptions opts_;
    HWND hwnd_ = nullptr;
    bool tracking_mouse_ = false;
    bool first_frame_recorded_ = false;
    double startup_ms_ = 0.0;
    double last_frame_ms_ = 0.0;
    double working_set_mb_ = 0.0;

    core::ThreadPool pool_;
    core::ThemeConfig theme_cfg_;
    core::ThemePalette palette_;
    ui::DCompHost host_;

    std::vector<TabState> tabs_;
    int active_tab_ = 0;
    int active_sidebar_ = 0;
    int hovered_hit_ = -1;
    ui::RectF max_button_rect_{};
    std::vector<HitTarget> hits_;

    ui::SpringFloat tab_ind_x_;
    ui::SpringFloat tab_ind_w_;
    bool tab_ind_initialized_ = false;
    int64_t last_tick_qpc_ = 0;
    bool animating_ = false;

    std::mutex drives_mutex_;
    std::vector<DriveSummary> drives_;

    ui::ComPtr<IDWriteTextFormat> fmt_title_;
    ui::ComPtr<IDWriteTextFormat> fmt_body_;
    ui::ComPtr<IDWriteTextFormat> fmt_body_bold_;
    ui::ComPtr<IDWriteTextFormat> fmt_small_;
    ui::ComPtr<IDWriteTextFormat> fmt_metric_;
    ui::ComPtr<IDWriteTextFormat> fmt_center_;
};

} // namespace blink::app

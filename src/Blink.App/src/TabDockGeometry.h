#pragma once

#include <windows.h>
#include <dwmapi.h>

#include <cmath>
#include <cwchar>

namespace blink::app {

// Pure DIP-aware hit test for whether `screen_pt` lies strictly inside a target Blink window's
// Tab Bar strip lane:
//   - Vertical: [win_rect.top, win_rect.top + ceil(40.0f * dpi_scale)] (top 40 DIP tab bar ONLY;
//     never the 48 DIP navigation/address toolbar below, file list body, or empty space above!)
//   - Horizontal: [win_rect.left + floor(88.0f * dpi_scale), win_rect.right - ceil(138.0f * dpi_scale)]
//     (strictly between the left Brand wordmark [0..92 DIP] and right Min/Max/Close buttons [W-138..W])
inline bool IsPointInBlinkTabBarStrip(const RECT& win_rect, float dpi_scale, POINT screen_pt) noexcept {
    if (dpi_scale <= 0.0f) dpi_scale = 1.0f;
    const LONG left_limit  = win_rect.left + static_cast<LONG>(std::floor(88.0f * dpi_scale));
    const LONG right_limit = win_rect.right - static_cast<LONG>(std::ceil(138.0f * dpi_scale));
    const LONG top_limit   = win_rect.top;
    const LONG bot_limit   = win_rect.top + static_cast<LONG>(std::ceil(40.0f * dpi_scale));
    if (right_limit <= left_limit || bot_limit <= top_limit) return false;
    return screen_pt.x >= left_limit && screen_pt.x <= right_limit &&
           screen_pt.y >= top_limit  && screen_pt.y <= bot_limit;
}

inline RECT QueryVisibleWindowFrameRect(HWND hw) noexcept {
    RECT wr{};
    if (FAILED(DwmGetWindowAttribute(hw, DWMWA_EXTENDED_FRAME_BOUNDS, &wr, sizeof(wr))) ||
        wr.right <= wr.left || wr.bottom <= wr.top) {
        GetWindowRect(hw, &wr);
    }
    return wr;
}

// Z-order-aware target Blink Tab Bar finder used EXCLUSIVELY during an active Tab drag (dragging_tab_ >= 0).
// Walks visible top-level windows front-to-back: if any foreground window (including `self_hwnd` or a
// third-party window) covers `screen_pt` above a background Blink window, docking is rejected.
inline HWND FindTargetBlinkTabBarWindow(HWND self_hwnd, HWND ghost_hwnd, POINT screen_pt) noexcept {
    struct EnumCtx {
        HWND self;
        HWND ghost;
        POINT pt;
        HWND target;
    };
    EnumCtx ctx{self_hwnd, ghost_hwnd, screen_pt, nullptr};
    EnumWindows([](HWND hw, LPARAM lp) -> BOOL {
        auto* c = reinterpret_cast<EnumCtx*>(lp);
        if (!hw || hw == c->ghost || !IsWindowVisible(hw) || IsIconic(hw)) return TRUE;
        const LONG_PTR ex = GetWindowLongPtrW(hw, GWL_EXSTYLE);
        if ((ex & WS_EX_TRANSPARENT) != 0) return TRUE; // Click-through overlay (e.g. ghost pill)

        const RECT wr = QueryVisibleWindowFrameRect(hw);
        if (c->pt.x < wr.left || c->pt.x >= wr.right || c->pt.y < wr.top || c->pt.y >= wr.bottom) {
            return TRUE;
        }

        // Topmost non-transparent visible window at `c->pt` wins occlusion
        if (hw == c->self) {
            return FALSE;
        }
        wchar_t cls[64]{};
        if (GetClassNameW(hw, cls, 64) == 0 || std::wcscmp(cls, L"BlinkV2MainWindowClass") != 0) {
            return FALSE;
        }
        const UINT dpi = GetDpiForWindow(hw);
        const float dpi_sc = (dpi > 0) ? (static_cast<float>(dpi) / 96.0f) : 1.0f;
        if (IsPointInBlinkTabBarStrip(wr, dpi_sc, c->pt)) {
            c->target = hw;
        }
        return FALSE;
    }, reinterpret_cast<LPARAM>(&ctx));
    return ctx.target;
}

} // namespace blink::app

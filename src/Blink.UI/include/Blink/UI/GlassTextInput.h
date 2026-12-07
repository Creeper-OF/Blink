#pragma once

#include "Blink/Core/Theme.h"

#include <d2d1_1.h>
#include <dwrite.h>
#include <string>
#include <windows.h>

namespace blink::ui {

// Draws a single-line DirectWrite text input with real Win32 EDIT selection highlight,
// exact caret positioning (synced with arrow keys, Shift+Arrows, Home/End, Ctrl+A),
// and smooth horizontal scroll tracking.
void DrawGlassEditField(
    ID2D1DeviceContext* dc,
    IDWriteFactory* dwrite,
    IDWriteTextFormat* fmt,
    const D2D1_RECT_F& box_rect,
    const std::wstring& raw_text,
    const std::wstring& placeholder,
    bool focused,
    bool mask_password,
    HWND edit_hwnd,
    ID2D1Brush* br_text,
    ID2D1Brush* br_muted,
    ID2D1Brush* br_accent,
    ID2D1Brush* br_sel,
    float* out_scroll_x = nullptr);

// Returns the exact UTF-16 character index at x_dip inside box_rect using DirectWrite HitTestPoint.
DWORD HitTestGlassEditIndex(
    IDWriteFactory* dwrite,
    IDWriteTextFormat* fmt,
    const D2D1_RECT_F& box_rect,
    const std::wstring& display_text,
    float scroll_x,
    float x_dip);

// Computes word selection bounds around char_idx (for double-click selection).
void SelectWordRangeInText(const std::wstring& text, DWORD char_idx, DWORD& out_start, DWORD& out_end);

// Reusable mouse drag-selection state for custom D2D glass dialogs backed by a hidden Win32 EDIT.
struct GlassEditDragState {
    bool dragging = false;
    DWORD anchor = 0;
    D2D1_RECT_F active_rect{};
    float active_scroll_x = 0.0f;
    bool active_mask = false;

    void BeginMouseSelect(HWND dlg, HWND edit_hwnd, IDWriteFactory* dwrite, IDWriteTextFormat* fmt,
                          const std::wstring& raw_text, float x_dip);
    bool UpdateMouseSelect(HWND edit_hwnd, IDWriteFactory* dwrite, IDWriteTextFormat* fmt,
                           const std::wstring& raw_text, float x_dip);
    void DoubleClickSelect(HWND edit_hwnd, IDWriteFactory* dwrite, IDWriteTextFormat* fmt,
                           const std::wstring& raw_text, float x_dip);
    void EndMouseSelect(HWND dlg);
};

} // namespace blink::ui

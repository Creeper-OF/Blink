#include "Blink/UI/GlassTextInput.h"

#include <algorithm>
#include <cwctype>
#include <wrl/client.h>

namespace blink::ui {

using Microsoft::WRL::ComPtr;

namespace {

std::wstring MakeDisplayText(const std::wstring& raw, bool mask) {
    return mask ? std::wstring(raw.size(), L'\u2022') : raw;
}

bool IsWordChar(wchar_t c) {
    return iswalnum(c) != 0 || c == L'_' || c == L'-' || c == L'.';
}

} // namespace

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
    float* out_scroll_x) {
    if (!dc || !fmt) return;
    const D2D1_RECT_F inner{box_rect.left + 9.0f, box_rect.top + 2.0f,
                            box_rect.right - 9.0f, box_rect.bottom - 2.0f};
    const float inner_w = std::max(10.0f, inner.right - inner.left);
    const float inner_h = std::max(10.0f, inner.bottom - inner.top);
    if (out_scroll_x) *out_scroll_x = 0.0f;

    if (!focused) {
        const std::wstring shown = raw_text.empty() ? placeholder : MakeDisplayText(raw_text, mask_password);
        dc->DrawTextW(shown.c_str(), static_cast<UINT32>(shown.size()), fmt, inner,
                      raw_text.empty() ? br_muted : br_text, D2D1_DRAW_TEXT_OPTIONS_CLIP);
        return;
    }

    const std::wstring display = MakeDisplayText(raw_text, mask_password);
    DWORD sel_start = static_cast<DWORD>(display.size());
    DWORD sel_end = sel_start;
    if (edit_hwnd) {
        SendMessageW(edit_hwnd, EM_GETSEL, reinterpret_cast<WPARAM>(&sel_start),
                     reinterpret_cast<LPARAM>(&sel_end));
        const DWORD max_len = static_cast<DWORD>(display.size());
        sel_start = std::min(sel_start, max_len);
        sel_end = std::min(sel_end, max_len);
    }

    dc->PushAxisAlignedClip(inner, D2D1_ANTIALIAS_MODE_ALIASED);

    if (dwrite) {
        ComPtr<IDWriteTextLayout> layout;
        if (SUCCEEDED(dwrite->CreateTextLayout(display.c_str(), static_cast<UINT32>(display.size()),
                                               fmt, 8192.0f, inner_h, &layout))) {
            FLOAT caret_x = 0.0f, caret_y = 0.0f;
            DWRITE_HIT_TEST_METRICS cm{};
            layout->HitTestTextPosition(sel_end, FALSE, &caret_x, &caret_y, &cm);

            const float scroll_x = (caret_x > inner_w - 6.0f) ? (caret_x - (inner_w - 6.0f)) : 0.0f;
            if (out_scroll_x) *out_scroll_x = scroll_x;
            const float origin_x = inner.left - scroll_x;

            if (sel_end != sel_start && br_sel) {
                const DWORD s0 = std::min(sel_start, sel_end);
                const DWORD s1 = std::max(sel_start, sel_end);
                FLOAT sx0 = 0.0f, sy0 = 0.0f, sx1 = 0.0f, sy1 = 0.0f;
                DWRITE_HIT_TEST_METRICS m0{}, m1{};
                layout->HitTestTextPosition(s0, FALSE, &sx0, &sy0, &m0);
                layout->HitTestTextPosition(s1, FALSE, &sx1, &sy1, &m1);
                dc->FillRoundedRectangle(
                    D2D1::RoundedRect(D2D1::RectF(origin_x + sx0, inner.top + 3.0f,
                                                  origin_x + sx1, inner.bottom - 3.0f), 3.0f, 3.0f),
                    br_sel);
            }

            if (display.empty() && !placeholder.empty() && br_muted) {
                dc->DrawTextW(placeholder.c_str(), static_cast<UINT32>(placeholder.size()),
                              fmt, inner, br_muted, D2D1_DRAW_TEXT_OPTIONS_CLIP);
            } else {
                dc->DrawTextLayout(D2D1::Point2F(origin_x, inner.top), layout.Get(), br_text,
                                   D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }

            if (br_accent) {
                const float cx = origin_x + caret_x;
                dc->FillRectangle(D2D1::RectF(cx, inner.top + 4.0f, cx + 1.8f, inner.bottom - 4.0f),
                                  br_accent);
            }
        }
    }

    dc->PopAxisAlignedClip();
}

DWORD HitTestGlassEditIndex(
    IDWriteFactory* dwrite,
    IDWriteTextFormat* fmt,
    const D2D1_RECT_F& box_rect,
    const std::wstring& display_text,
    float scroll_x,
    float x_dip) {
    if (!dwrite || !fmt || display_text.empty()) return 0;
    const float inner_left = box_rect.left + 9.0f;
    const float inner_h = std::max(10.0f, (box_rect.bottom - box_rect.top) - 4.0f);
    ComPtr<IDWriteTextLayout> layout;
    if (FAILED(dwrite->CreateTextLayout(display_text.c_str(), static_cast<UINT32>(display_text.size()),
                                        fmt, 8192.0f, inner_h, &layout))) {
        return static_cast<DWORD>(display_text.size());
    }
    BOOL is_trailing = FALSE;
    BOOL is_inside = FALSE;
    DWRITE_HIT_TEST_METRICS htm{};
    const float rel_x = std::max(0.0f, x_dip - (inner_left - scroll_x));
    layout->HitTestPoint(rel_x, inner_h * 0.5f, &is_trailing, &is_inside, &htm);
    const DWORD idx = htm.textPosition + (is_trailing ? 1u : 0u);
    return std::min(idx, static_cast<DWORD>(display_text.size()));
}

void SelectWordRangeInText(const std::wstring& text, DWORD char_idx, DWORD& out_start, DWORD& out_end) {
    const DWORD n = static_cast<DWORD>(text.size());
    if (n == 0) {
        out_start = out_end = 0;
        return;
    }
    DWORD pos = std::min(char_idx, n - 1);
    if (!IsWordChar(text[pos])) {
        out_start = pos;
        out_end = pos + 1;
        return;
    }
    DWORD s = pos;
    while (s > 0 && IsWordChar(text[s - 1])) --s;
    DWORD e = pos + 1;
    while (e < n && IsWordChar(text[e])) ++e;
    out_start = s;
    out_end = e;
}

void GlassEditDragState::BeginMouseSelect(
    HWND dlg, HWND edit_hwnd, IDWriteFactory* dwrite, IDWriteTextFormat* fmt,
    const std::wstring& raw_text, float x_dip) {
    if (!edit_hwnd) return;
    const std::wstring disp = MakeDisplayText(raw_text, active_mask);
    const DWORD idx = HitTestGlassEditIndex(dwrite, fmt, active_rect, disp, active_scroll_x, x_dip);
    anchor = idx;
    dragging = true;
    SetFocus(edit_hwnd);
    SendMessageW(edit_hwnd, EM_SETSEL, idx, idx);
    if (dlg) SetCapture(dlg);
}

bool GlassEditDragState::UpdateMouseSelect(
    HWND edit_hwnd, IDWriteFactory* dwrite, IDWriteTextFormat* fmt,
    const std::wstring& raw_text, float x_dip) {
    if (!dragging || !edit_hwnd) return false;
    if (!(GetKeyState(VK_LBUTTON) & 0x8000)) {
        dragging = false;
        return false;
    }
    const std::wstring disp = MakeDisplayText(raw_text, active_mask);
    const DWORD cur = HitTestGlassEditIndex(dwrite, fmt, active_rect, disp, active_scroll_x, x_dip);
    const DWORD s0 = std::min(anchor, cur);
    const DWORD s1 = std::max(anchor, cur);
    SendMessageW(edit_hwnd, EM_SETSEL, s0, s1);
    return true;
}

void GlassEditDragState::DoubleClickSelect(
    HWND edit_hwnd, IDWriteFactory* dwrite, IDWriteTextFormat* fmt,
    const std::wstring& raw_text, float x_dip) {
    if (!edit_hwnd) return;
    const std::wstring disp = MakeDisplayText(raw_text, active_mask);
    const DWORD idx = HitTestGlassEditIndex(dwrite, fmt, active_rect, disp, active_scroll_x, x_dip);
    DWORD s0 = 0, s1 = static_cast<DWORD>(disp.size());
    if (!active_mask) {
        SelectWordRangeInText(raw_text, idx, s0, s1);
    }
    dragging = false;
    SetFocus(edit_hwnd);
    SendMessageW(edit_hwnd, EM_SETSEL, s0, s1);
}

void GlassEditDragState::EndMouseSelect(HWND dlg) {
    dragging = false;
    if (dlg && GetCapture() == dlg) {
        ReleaseCapture();
    }
}

} // namespace blink::ui

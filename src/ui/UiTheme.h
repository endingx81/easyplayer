#pragma once

// clearMax v1.46 style design refresh (2027-01-01), auxiliary
// windows only: settings, file info, subtitle extraction /
// translation / editing, URL open, and the modeless text window.
// The player body (video area, playback bar, fullscreen bar,
// subtitle overlay, context menu, hidden Chrome window, playlist
// skin) is deliberately NOT touched by this header.
//
// Keep the existing UI structure, layout, click areas, input
// alignment, scroll behavior and rendering protections exactly as
// they are. Only the surface language changes (v2.0.70, clearMax
// v1.46 confirmed standard; v2.0.69 was the v1.41 gray-face step):
//   background / cards / list content / edit fields : white
//   body text #1F2937, secondary text #6B7280, section titles
//   small gray, primary buttons blue, checkboxes blue,
//   secondary buttons white with a pale border
//   combo, progress track, scrollbar track, disabled controls
//                                           : light gray #F4F5F7
//   scrollbar thumb                         : #D6DAE0
//   group boxes are white cards (pale border, no gray fill, no
//   shadow); every corner is square (radius 0-2px, no pills)
// Elements the Windows visual style paints over any background
// color (combo, group box, progress bar, scrollbars) are owner
// painted in subclasses, double-buffered, invalidating only the
// changed control and never exposing an erased intermediate
// frame. Scrollbar geometry comes from GetScrollBarInfo, so the
// painted thumb matches the real scroll position and the click
// areas are unchanged. Adapted from clearMax v1.46 Style.cpp and
// EasyZip v1.4.11 UiTheme.h.

#include <windows.h>
#include <stdlib.h>  // _countof
#include <commctrl.h>

namespace EasyPlayer
{
namespace UiTheme
{
    inline constexpr COLORREF kBackground     = RGB(255, 255, 255);
    inline constexpr COLORREF kLightGray      = RGB(244, 245, 247);
    inline constexpr COLORREF kLightGraySel   = RGB(233, 235, 239);
    inline constexpr COLORREF kBorder         = RGB(216, 219, 224);
    inline constexpr COLORREF kThumb          = RGB(214, 218, 224);
    inline constexpr COLORREF kThumbPressed   = RGB(196, 201, 209);
    inline constexpr COLORREF kText           = RGB(31, 41, 55);   // #1F2937
    inline constexpr COLORREF kTextSub        = RGB(107, 114, 128);  // #6B7280
    inline constexpr COLORREF kPrimary        = RGB(37, 99, 235);
    inline constexpr COLORREF kPrimaryHover   = RGB(29, 78, 216);
    inline constexpr COLORREF kPrimaryPress   = RGB(30, 64, 175);
    inline constexpr COLORREF kSecondaryHover = RGB(244, 245, 247);  // #F4F5F7
    inline constexpr COLORREF kSecondaryPress = RGB(233, 235, 239);
    inline constexpr COLORREF kDisabledFill   = kLightGray;
    inline constexpr COLORREF kDisabledText   = RGB(154, 161, 171);

    inline HBRUSH BrushFor(COLORREF color)
    {
        // One brush per color, created once and kept for the
        // process lifetime (a handful of GDI objects, same
        // pattern as a class brush).
        struct Entry { COLORREF color; HBRUSH brush; };
        static Entry entries[16] = {};
        static int count = 0;
        for (int i = 0; i < count; ++i)
        {
            if (entries[i].color == color) return entries[i].brush;
        }
        HBRUSH brush = CreateSolidBrush(color);
        if (count < 16)
        {
            entries[count++] = { color, brush };
        }
        return brush;
    }

    inline HBRUSH WhiteBrush()     { return BrushFor(kBackground); }
    inline HBRUSH LightGrayBrush() { return BrushFor(kLightGray); }

    inline bool ClassIs(HWND hWnd, const wchar_t* name)
    {
        wchar_t cls[64] = {};
        return GetClassNameW(hWnd, cls, _countof(cls)) &&
               lstrcmpiW(cls, name) == 0;
    }

    inline bool IsGroupBox(HWND hWnd)
    {
        return ClassIs(hWnd, L"Button") &&
               (GetWindowLongPtrW(hWnd, GWL_STYLE) & BS_TYPEMASK) ==
                   BS_GROUPBOX;
    }

    // Is the control's center inside a group box of the same
    // parent? (Kept for surface checks; group box cards are
    // white now, same as the window body.)
    inline bool InsideGroupBox(HWND hWnd)
    {
        HWND parent = GetParent(hWnd);
        if (!parent || IsGroupBox(hWnd)) return false;
        RECT rc;
        if (!GetWindowRect(hWnd, &rc)) return false;
        POINT center{(rc.left + rc.right) / 2,
                     (rc.top + rc.bottom) / 2};
        for (HWND child = GetWindow(parent, GW_CHILD); child;
             child = GetWindow(child, GW_HWNDNEXT))
        {
            if (child == hWnd || !IsGroupBox(child)) continue;
            RECT grc;
            if (GetWindowRect(child, &grc) &&
                PtInRect(&grc, center))
                return true;
        }
        return false;
    }

    inline void FillColor(HDC dc, const RECT& rc, COLORREF color)
    {
        FillRect(dc, &rc, BrushFor(color));
    }

    inline void FrameColor(HDC dc, const RECT& rc, COLORREF color)
    {
        FrameRect(dc, &rc, BrushFor(color));
    }

    // Rounded rectangle fill + border (GDI; the corners are a
    // few pixels and the parent background shows through them).
    inline void RoundedRect(HDC dc, const RECT& rc, int radius,
                            COLORREF fill, COLORREF border)
    {
        int w = rc.right - rc.left;
        int h = rc.bottom - rc.top;
        if (w <= 0 || h <= 0) return;
        if (radius > 2) radius = 2;  // square corners (v1.46)
        if (radius * 2 > h) radius = h / 2;
        if (radius * 2 > w) radius = w / 2;
        HBRUSH hFill = CreateSolidBrush(fill);
        HPEN hPen = CreatePen(PS_SOLID, 1, border);
        HGDIOBJ oldBrush = SelectObject(dc, hFill);
        HGDIOBJ oldPen = SelectObject(dc, hPen);
        ::RoundRect(dc, rc.left, rc.top, rc.right, rc.bottom,
                    radius * 2, radius * 2);
        SelectObject(dc, oldBrush);
        SelectObject(dc, oldPen);
        DeleteObject(hFill);
        DeleteObject(hPen);
    }

    inline HGDIOBJ SelectControlFont(HDC dc, HWND hWnd)
    {
        HFONT font =
            (HFONT)SendMessageW(hWnd, WM_GETFONT, 0, 0);
        return font ? SelectObject(dc, font) : nullptr;
    }

    inline void DrawLabel(HDC dc, HWND hWnd, const wchar_t* text,
                          RECT rc, UINT format, COLORREF color)
    {
        HGDIOBJ oldFont = SelectControlFont(dc, hWnd);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, color);
        DrawTextW(dc, text, -1, &rc,
                  format | DT_SINGLELINE | DT_END_ELLIPSIS);
        if (oldFont) SelectObject(dc, oldFont);
    }

    // Client-area double-buffered paint: compose in a memory DC,
    // copy only the invalid region once.
    template <typename DrawFn>
    inline void PaintClient(HWND hWnd, DrawFn&& draw)
    {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hWnd, &ps);
        RECT rc;
        GetClientRect(hWnd, &rc);
        int w = rc.right - rc.left, h = rc.bottom - rc.top;
        if (w > 0 && h > 0)
        {
            HDC mem = CreateCompatibleDC(dc);
            HBITMAP bmp = CreateCompatibleBitmap(dc, w, h);
            HGDIOBJ oldBmp = SelectObject(mem, bmp);
            draw(mem, rc);
            BitBlt(dc, ps.rcPaint.left, ps.rcPaint.top,
                   ps.rcPaint.right - ps.rcPaint.left,
                   ps.rcPaint.bottom - ps.rcPaint.top, mem,
                   ps.rcPaint.left, ps.rcPaint.top, SRCCOPY);
            SelectObject(mem, oldBmp);
            DeleteObject(bmp);
            DeleteDC(mem);
        }
        EndPaint(hWnd, &ps);
    }

    inline const wchar_t* SubclassProp()
    {
        return L"EasyPlayerUiSubclassed";
    }

    inline bool SubclassOnce(HWND hWnd, SUBCLASSPROC proc,
                             UINT_PTR id)
    {
        // One subclass slot per control type; re-applying the
        // theme (lazily built settings tabs) must not stack.
        wchar_t prop[64];
        wsprintfW(prop, L"EasyPlayerUiSub%u", (unsigned)id);
        if (GetPropW(hWnd, prop)) return false;
        if (!SetWindowSubclass(hWnd, proc, id, 0)) return false;
        SetPropW(hWnd, prop, (HANDLE)1);
        return true;
    }

    // ---- Scrollbars: track #F4F5F7, thumb #D6DAE0 ----
    // Standard controls ignore scrollbar colors, so the
    // non-client area is painted directly. Thumb position/size
    // come from GetScrollBarInfo (the real values), so painting
    // never disagrees with scrolling and click areas are
    // untouched.

    inline void DrawArrow(HDC dc, const RECT& rc, int dir,
                          bool enabled)
    {
        int cx = (rc.left + rc.right) / 2;
        int cy = (rc.top + rc.bottom) / 2;
        POINT pts[3];
        if (dir == 0) { pts[0] = {cx - 4, cy + 2}; pts[1] = {cx + 4, cy + 2}; pts[2] = {cx, cy - 3}; }
        else if (dir == 1) { pts[0] = {cx - 4, cy - 2}; pts[1] = {cx + 4, cy - 2}; pts[2] = {cx, cy + 3}; }
        else if (dir == 2) { pts[0] = {cx + 2, cy - 4}; pts[1] = {cx + 2, cy + 4}; pts[2] = {cx - 3, cy}; }
        else { pts[0] = {cx - 2, cy - 4}; pts[1] = {cx - 2, cy + 4}; pts[2] = {cx + 3, cy}; }
        COLORREF color = enabled ? RGB(107, 118, 132) : kBorder;
        HBRUSH brush = CreateSolidBrush(color);
        HPEN pen = CreatePen(PS_SOLID, 1, color);
        HGDIOBJ oldBrush = SelectObject(dc, brush);
        HGDIOBJ oldPen = SelectObject(dc, pen);
        Polygon(dc, pts, 3);
        SelectObject(dc, oldBrush);
        SelectObject(dc, oldPen);
        DeleteObject(brush);
        DeleteObject(pen);
    }

    inline void PaintScrollBar(HDC dc, const RECT& bar,
                               const SCROLLBARINFO& sbi,
                               bool vertical)
    {
        FillColor(dc, bar, kLightGray);
        int arrow = sbi.dxyLineButton;
        if (arrow <= 0)
            arrow = vertical ? GetSystemMetrics(SM_CYVSCROLL)
                             : GetSystemMetrics(SM_CXHSCROLL);
        RECT first = bar, last = bar;
        if (vertical)
        {
            first.bottom = first.top + arrow;
            last.top = last.bottom - arrow;
        }
        else
        {
            first.right = first.left + arrow;
            last.left = last.right - arrow;
        }
        DrawArrow(dc, first, vertical ? 0 : 2,
                  !(sbi.rgstate[1] & STATE_SYSTEM_UNAVAILABLE));
        DrawArrow(dc, last, vertical ? 1 : 3,
                  !(sbi.rgstate[5] & STATE_SYSTEM_UNAVAILABLE));
        int thumbStart = sbi.xyThumbTop;
        int thumbEnd = sbi.xyThumbBottom;
        if (thumbEnd > thumbStart)
        {
            RECT thumb = bar;
            if (vertical)
            {
                thumb.top = bar.top + thumbStart;
                thumb.bottom = bar.top + thumbEnd;
                thumb.left += 2;
                thumb.right -= 2;
            }
            else
            {
                thumb.left = bar.left + thumbStart;
                thumb.right = bar.left + thumbEnd;
                thumb.top += 2;
                thumb.bottom -= 2;
            }
            COLORREF color =
                (sbi.rgstate[3] & STATE_SYSTEM_PRESSED)
                    ? kThumbPressed
                    : kThumb;
            RoundedRect(dc, thumb, 2, color, color);
        }
    }

    inline void PaintNonClient(HWND hWnd)
    {
        RECT wr;
        if (!GetWindowRect(hWnd, &wr)) return;
        int w = wr.right - wr.left, h = wr.bottom - wr.top;
        if (w <= 0 || h <= 0) return;
        RECT cr;
        GetClientRect(hWnd, &cr);
        POINT clientOrigin{0, 0};
        ClientToScreen(hWnd, &clientOrigin);
        RECT clientInWindow{
            clientOrigin.x - wr.left, clientOrigin.y - wr.top,
            clientOrigin.x - wr.left + (cr.right - cr.left),
            clientOrigin.y - wr.top + (cr.bottom - cr.top)};

        HDC dc = GetWindowDC(hWnd);
        HDC mem = CreateCompatibleDC(dc);
        HBITMAP bmp = CreateCompatibleBitmap(dc, w, h);
        HGDIOBJ oldBmp = SelectObject(mem, bmp);
        RECT whole{0, 0, w, h};
        FillColor(mem, whole, kBackground);
        FrameColor(mem, whole, kBorder);

        SCROLLBARINFO vInfo{};
        vInfo.cbSize = sizeof(vInfo);
        bool hasV =
            GetScrollBarInfo(hWnd, OBJID_VSCROLL, &vInfo) &&
            !(vInfo.rgstate[0] &
              (STATE_SYSTEM_INVISIBLE | STATE_SYSTEM_OFFSCREEN));
        SCROLLBARINFO hInfo{};
        hInfo.cbSize = sizeof(hInfo);
        bool hasH =
            GetScrollBarInfo(hWnd, OBJID_HSCROLL, &hInfo) &&
            !(hInfo.rgstate[0] &
              (STATE_SYSTEM_INVISIBLE | STATE_SYSTEM_OFFSCREEN));
        if (hasV)
        {
            RECT bar{vInfo.rcScrollBar.left - wr.left,
                     vInfo.rcScrollBar.top - wr.top,
                     vInfo.rcScrollBar.right - wr.left,
                     vInfo.rcScrollBar.bottom - wr.top};
            PaintScrollBar(mem, bar, vInfo, true);
        }
        if (hasH)
        {
            RECT bar{hInfo.rcScrollBar.left - wr.left,
                     hInfo.rcScrollBar.top - wr.top,
                     hInfo.rcScrollBar.right - wr.left,
                     hInfo.rcScrollBar.bottom - wr.top};
            PaintScrollBar(mem, bar, hInfo, false);
        }
        if (hasV && hasH)
        {
            RECT corner{vInfo.rcScrollBar.left - wr.left,
                        hInfo.rcScrollBar.top - wr.top,
                        vInfo.rcScrollBar.right - wr.left,
                        hInfo.rcScrollBar.bottom - wr.top};
            FillColor(mem, corner, kLightGray);
        }
        // Never touch the client area.
        ExcludeClipRect(dc, clientInWindow.left,
                        clientInWindow.top, clientInWindow.right,
                        clientInWindow.bottom);
        BitBlt(dc, 0, 0, w, h, mem, 0, 0, SRCCOPY);
        SelectObject(mem, oldBmp);
        DeleteObject(bmp);
        DeleteDC(mem);
        ReleaseDC(hWnd, dc);
    }

    inline LRESULT CALLBACK ScrollSubclassProc(
        HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam,
        UINT_PTR, DWORD_PTR)
    {
        if (msg == WM_NCPAINT)
        {
            PaintNonClient(hWnd);
            return 0;
        }
        if (msg == WM_NCACTIVATE)
        {
            PaintNonClient(hWnd);
            return TRUE;
        }
        if (msg == WM_NCDESTROY)
            RemoveWindowSubclass(hWnd, ScrollSubclassProc, 14);
        return DefSubclassProc(hWnd, msg, wParam, lParam);
    }

    inline void ApplyScrollTheme(HWND hWnd)
    {
        if (SubclassOnce(hWnd, ScrollSubclassProc, 14))
            RedrawWindow(hWnd, nullptr, nullptr,
                         RDW_FRAME | RDW_INVALIDATE);
    }

    // ---- WM_CTLCOLOR* ----
    // Opaque everywhere: transparent statics do not erase their
    // old text, and themed checkboxes / trackbars draw their
    // background from this brush, so it must match the surface
    // the control sits on (white window body and white group
    // box cards). Read-only edits arrive as
    // WM_CTLCOLORSTATIC; the combo dropdown list arrives as
    // WM_CTLCOLORLISTBOX with the ComboLBox class.
    inline INT_PTR HandleCtlColor(UINT msg, WPARAM wParam,
                                  LPARAM lParam)
    {
        HDC hdc = reinterpret_cast<HDC>(wParam);
        HWND ctrl = reinterpret_cast<HWND>(lParam);
        COLORREF bg = kBackground;
        bool enabled = !ctrl || IsWindowEnabled(ctrl) != FALSE;
        switch (msg)
        {
        case WM_CTLCOLORLISTBOX:
            if (ctrl && ClassIs(ctrl, L"ComboLBox"))
            {
                // Dropdown list: light gray, with the same
                // scrollbar painting as other lists.
                ApplyScrollTheme(ctrl);
                bg = kLightGray;
            }
            break;  // plain list content stays white
        case WM_CTLCOLOREDIT:
            bg = enabled ? kBackground : kLightGray;
            break;
        case WM_CTLCOLORBTN:
            break;  // white body / white card
        case WM_CTLCOLORSTATIC:
            if (ctrl && ClassIs(ctrl, L"Edit"))
                bg = enabled ? kBackground : kLightGray;
            break;
        case WM_CTLCOLORSCROLLBAR:
            bg = kLightGray;
            break;
        case WM_CTLCOLORDLG:
            break;
        default:
            return 0;
        }
        SetBkMode(hdc, OPAQUE);
        SetBkColor(hdc, bg);
        SetTextColor(hdc, enabled ? kText : kDisabledText);
        return reinterpret_cast<INT_PTR>(BrushFor(bg));
    }

    // ---- Combo box (closed state): light gray owner paint ----
    // The dropdown list is handled by WM_CTLCOLORLISTBOX above.
    inline void PaintCombo(HWND hWnd, HDC dc, const RECT& rc)
    {
        FillColor(dc, rc, kBackground);
        bool enabled = IsWindowEnabled(hWnd) != FALSE;
        bool open =
            SendMessageW(hWnd, CB_GETDROPPEDSTATE, 0, 0) != 0;
        bool focused = GetFocus() == hWnd;
        COLORREF border = (focused || open) ? kPrimary : kBorder;
        RoundedRect(dc, rc, 2, kLightGray, border);

        wchar_t text[512] = {};
        int sel = (int)SendMessageW(hWnd, CB_GETCURSEL, 0, 0);
        if (sel >= 0)
        {
            int len =
                (int)SendMessageW(hWnd, CB_GETLBTEXTLEN, sel, 0);
            if (len > 0 && len < 512)
                SendMessageW(hWnd, CB_GETLBTEXT, sel,
                             (LPARAM)text);
        }
        if (!text[0]) GetWindowTextW(hWnd, text, _countof(text));
        int btnW = GetSystemMetrics(SM_CXVSCROLL);
        RECT textRc{rc.left + 6, rc.top, rc.right - btnW - 2,
                    rc.bottom};
        DrawLabel(dc, hWnd, text, textRc, DT_LEFT | DT_VCENTER,
                  enabled ? kText : kDisabledText);
        int cx = rc.right - btnW / 2;
        int cy = (rc.top + rc.bottom) / 2;
        HPEN pen = CreatePen(PS_SOLID, 2,
                             enabled ? kTextSub : kDisabledText);
        HGDIOBJ oldPen = SelectObject(dc, pen);
        POINT pts[3] = {{cx - 4, cy - 2}, {cx, cy + 2},
                        {cx + 4, cy - 2}};
        Polyline(dc, pts, 3);
        SelectObject(dc, oldPen);
        DeleteObject(pen);
        if (focused && enabled)
        {
            RECT focus = rc;
            InflateRect(&focus, -3, -3);
            SetTextColor(dc, kPrimary);
            DrawFocusRect(dc, &focus);
        }
    }

    inline LRESULT CALLBACK ComboSubclassProc(
        HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam,
        UINT_PTR, DWORD_PTR)
    {
        if (msg == WM_ERASEBKGND) return 1;
        if (msg == WM_PAINT)
        {
            PaintClient(hWnd, [&](HDC dc, const RECT& rc) {
                PaintCombo(hWnd, dc, rc);
            });
            return 0;
        }
        if (msg == WM_NCDESTROY)
        {
            RemoveWindowSubclass(hWnd, ComboSubclassProc, 11);
            return DefSubclassProc(hWnd, msg, wParam, lParam);
        }
        LRESULT result =
            DefSubclassProc(hWnd, msg, wParam, lParam);
        switch (msg)
        {
        case WM_SETFOCUS:
        case WM_KILLFOCUS:
        case WM_LBUTTONDOWN:
        case WM_LBUTTONUP:
        case WM_KEYDOWN:
        case WM_KEYUP:
        case WM_ENABLE:
        case WM_SETTEXT:
        case CB_SETCURSEL:
        case CB_SHOWDROPDOWN:
            InvalidateRect(hWnd, nullptr, FALSE);
            break;
        default:
            break;
        }
        return result;
    }

    // ---- Group box: white card, small gray section title ----
    // No gray fill and no shadow; a pale border alone separates
    // the card from the white window body (clearMax v1.46).
    inline void PaintGroupBox(HWND hWnd, HDC dc, const RECT& rc)
    {
        FillColor(dc, rc, kBackground);
        wchar_t text[256] = {};
        GetWindowTextW(hWnd, text, _countof(text));
        // Section title one step smaller than the control font.
        HFONT smallFont = nullptr;
        HFONT font = (HFONT)SendMessageW(hWnd, WM_GETFONT, 0, 0);
        if (font)
        {
            LOGFONTW lf{};
            if (GetObjectW(font, sizeof(lf), &lf))
            {
                lf.lfHeight = lf.lfHeight * 85 / 100;
                smallFont = CreateFontIndirectW(&lf);
            }
        }
        HGDIOBJ oldFont =
            SelectObject(dc, smallFont ? smallFont : font);
        SIZE textSize{};
        GetTextExtentPoint32W(dc, text, lstrlenW(text), &textSize);
        if (oldFont) SelectObject(dc, oldFont);
        // Caption band taller than the glyph box: the smaller
        // section font otherwise clips at the top.
        int capH = textSize.cy + 6;
        int borderTop = capH / 2;
        RECT box{rc.left, rc.top + borderTop, rc.right, rc.bottom};
        RoundedRect(dc, box, 2, kBackground, kBorder);
        if (text[0])
        {
            RECT cap{rc.left + 6, rc.top,
                     rc.left + 6 + textSize.cx + 8,
                     rc.top + capH};
            FillColor(dc, cap, kBackground);
            RECT textRc{rc.left + 10, rc.top, cap.right,
                        cap.bottom};
            HGDIOBJ prevFont =
                SelectObject(dc, smallFont ? smallFont : font);
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, IsWindowEnabled(hWnd) ? kTextSub
                                                   : kDisabledText);
            DrawTextW(dc, text, -1, &textRc,
                      DT_LEFT | DT_VCENTER | DT_SINGLELINE |
                          DT_END_ELLIPSIS);
            if (prevFont) SelectObject(dc, prevFont);
        }
        if (smallFont) DeleteObject(smallFont);
    }

    inline LRESULT CALLBACK GroupBoxSubclassProc(
        HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam,
        UINT_PTR, DWORD_PTR)
    {
        if (msg == WM_ERASEBKGND) return 1;
        if (msg == WM_PAINT)
        {
            PaintClient(hWnd, [&](HDC dc, const RECT& rc) {
                PaintGroupBox(hWnd, dc, rc);
            });
            return 0;
        }
        if (msg == WM_NCDESTROY)
            RemoveWindowSubclass(hWnd, GroupBoxSubclassProc, 12);
        return DefSubclassProc(hWnd, msg, wParam, lParam);
    }

    // ---- Progress bar: light gray track, blue fill ----
    inline void PaintProgress(HWND hWnd, HDC dc, const RECT& rc)
    {
        FillColor(dc, rc, kBackground);
        RoundedRect(dc, rc, 2, kLightGray, kBorder);
        PBRANGE range{};
        SendMessageW(hWnd, PBM_GETRANGE, 0, (LPARAM)&range);
        int pos = (int)SendMessageW(hWnd, PBM_GETPOS, 0, 0);
        int span = range.iHigh - range.iLow;
        if (span > 0 && pos > range.iLow)
        {
            int innerW = (rc.right - rc.left) - 2;
            int fillW = innerW * (pos - range.iLow) / span;
            if (fillW > 0)
            {
                RECT fill{rc.left + 1, rc.top + 1,
                          rc.left + 1 + fillW, rc.bottom - 1};
                COLORREF color =
                    IsWindowEnabled(hWnd) ? kPrimary : kThumb;
                RoundedRect(dc, fill, 2, color, color);
            }
        }
    }

    inline LRESULT CALLBACK ProgressSubclassProc(
        HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam,
        UINT_PTR, DWORD_PTR)
    {
        LONG_PTR style = GetWindowLongPtrW(hWnd, GWL_STYLE);
        if (style & PBS_MARQUEE)
            return DefSubclassProc(hWnd, msg, wParam, lParam);
        if (msg == WM_ERASEBKGND) return 1;
        if (msg == WM_PAINT)
        {
            PaintClient(hWnd, [&](HDC dc, const RECT& rc) {
                PaintProgress(hWnd, dc, rc);
            });
            return 0;
        }
        if (msg == WM_NCDESTROY)
        {
            RemoveWindowSubclass(hWnd, ProgressSubclassProc, 13);
            return DefSubclassProc(hWnd, msg, wParam, lParam);
        }
        LRESULT result =
            DefSubclassProc(hWnd, msg, wParam, lParam);
        switch (msg)
        {
        case PBM_SETPOS:
        case PBM_SETRANGE:
        case PBM_SETRANGE32:
        case PBM_STEPIT:
        case PBM_DELTAPOS:
        case WM_ENABLE:
            InvalidateRect(hWnd, nullptr, FALSE);
            break;
        default:
            break;
        }
        return result;
    }

    // ---- Owner-drawn push buttons (same window, same rect,
    // ---- same clicks) ----

    inline const wchar_t* PrimaryProp()
    {
        return L"EasyPlayerUiPrimary";
    }
    inline const wchar_t* HoverProp()
    {
        return L"EasyPlayerUiHover";
    }

    inline LRESULT CALLBACK ButtonSubclassProc(
        HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam,
        UINT_PTR, DWORD_PTR)
    {
        switch (msg)
        {
        case WM_MOUSEMOVE:
        {
            if (!GetPropW(hWnd, HoverProp()))
            {
                SetPropW(hWnd, HoverProp(), (HANDLE)1);
                TRACKMOUSEEVENT tme = {sizeof(tme), TME_LEAVE,
                                       hWnd, 0};
                TrackMouseEvent(&tme);
                InvalidateRect(hWnd, NULL, FALSE);
            }
            break;
        }
        case WM_MOUSELEAVE:
            RemovePropW(hWnd, HoverProp());
            InvalidateRect(hWnd, NULL, FALSE);
            break;
        case WM_LBUTTONDOWN:
        case WM_LBUTTONUP:
        {
            LRESULT r =
                DefSubclassProc(hWnd, msg, wParam, lParam);
            InvalidateRect(hWnd, NULL, FALSE);
            return r;
        }
        case WM_NCDESTROY:
            RemovePropW(hWnd, PrimaryProp());
            RemovePropW(hWnd, HoverProp());
            RemoveWindowSubclass(hWnd, ButtonSubclassProc, 1);
            break;
        }
        return DefSubclassProc(hWnd, msg, wParam, lParam);
    }

    // Convert a native push button to owner-drawn in place. The
    // control keeps its ID, position, size, tab stop and click
    // behavior; only the painting changes. Safe to call again
    // (settings tabs are built lazily, so the whole window is
    // re-styled after each tab appears).
    inline void StyleButton(HWND hButton, bool primary)
    {
        if (!hButton) return;
        LONG_PTR style = GetWindowLongPtrW(hButton, GWL_STYLE);
        if ((style & BS_TYPEMASK) != BS_OWNERDRAW)
        {
            style = (style & ~BS_TYPEMASK) | BS_OWNERDRAW;
            SetWindowLongPtrW(hButton, GWL_STYLE, style);
        }
        // Secondary stores 0, which removes the prop; the draw
        // handler reads presence as "primary".
        SetPropW(hButton, PrimaryProp(),
                 (HANDLE)(INT_PTR)(primary ? 1 : 0));
        SetWindowSubclass(hButton, ButtonSubclassProc, 1, 0);
        InvalidateRect(hButton, NULL, FALSE);
    }


    // ---- Checkbox / radio: blue check, square box ----
    // Paint-only subclass: clicks, space key, BM_SETCHECK /
    // BM_GETCHECK and auto-toggle stay with the native button
    // procedure; only WM_PAINT is replaced (double-buffered).
    inline void PaintCheckBox(HWND hWnd, HDC dc, const RECT& rc)
    {
        FillColor(dc, rc, kBackground);
        LONG_PTR style = GetWindowLongPtrW(hWnd, GWL_STYLE);
        LONG_PTR type = style & BS_TYPEMASK;
        bool radio = type == BS_RADIOBUTTON ||
                     type == BS_AUTORADIOBUTTON;
        bool enabled = IsWindowEnabled(hWnd) != FALSE;
        LRESULT state = SendMessageW(hWnd, BM_GETCHECK, 0, 0);
        bool checked = state == BST_CHECKED ||
                       state == BST_INDETERMINATE;
        UINT dpi = GetDpiForWindow(hWnd);
        int box = MulDiv(16, (int)dpi, 96);
        if (box < 12) box = 12;
        int cy = (rc.top + rc.bottom) / 2;
        RECT glyph{rc.left + 1, cy - box / 2, rc.left + 1 + box,
                   cy - box / 2 + box};
        COLORREF border = !enabled ? kBorder
                          : checked ? kPrimary
                                    : RGB(156, 163, 175);
        if (radio)
        {
            HBRUSH fill = CreateSolidBrush(
                enabled ? kBackground : kDisabledFill);
            HPEN pen = CreatePen(PS_SOLID, 1, border);
            HGDIOBJ oldBrush = SelectObject(dc, fill);
            HGDIOBJ oldPen = SelectObject(dc, pen);
            Ellipse(dc, glyph.left, glyph.top, glyph.right,
                    glyph.bottom);
            SelectObject(dc, oldBrush);
            SelectObject(dc, oldPen);
            DeleteObject(fill);
            DeleteObject(pen);
            if (checked)
            {
                int dot = box / 2;
                RECT inner{};
                inner.left = glyph.left + (box - dot) / 2;
                inner.top = glyph.top + (box - dot) / 2;
                inner.right = inner.left + dot;
                inner.bottom = inner.top + dot;
                HBRUSH dotBrush = CreateSolidBrush(
                    enabled ? kPrimary : kDisabledText);
                HPEN dotPen = CreatePen(
                    PS_SOLID, 1,
                    enabled ? kPrimary : kDisabledText);
                HGDIOBJ ob = SelectObject(dc, dotBrush);
                HGDIOBJ op = SelectObject(dc, dotPen);
                Ellipse(dc, inner.left, inner.top, inner.right,
                        inner.bottom);
                SelectObject(dc, ob);
                SelectObject(dc, op);
                DeleteObject(dotBrush);
                DeleteObject(dotPen);
            }
        }
        else
        {
            COLORREF fill = !enabled ? kDisabledFill
                            : checked ? kPrimary
                                      : kBackground;
            RoundedRect(dc, glyph, 2, fill, border);
            if (checked)
            {
                // Check mark: Windows glyph (Segoe MDL2 Assets
                // CheckMark U+E73E), not a hand-drawn polyline.
                HFONT glyphFont = CreateFontW(
                    -box, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                    DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                    CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                    DEFAULT_PITCH | FF_DONTCARE,
                    L"Segoe MDL2 Assets");
                if (glyphFont)
                {
                    HGDIOBJ oldFont = SelectObject(dc, glyphFont);
                    int oldBk = SetBkMode(dc, TRANSPARENT);
                    COLORREF oldColor = SetTextColor(
                        dc, enabled ? RGB(255, 255, 255)
                                    : kDisabledText);
                    const wchar_t* mark =
                        state == BST_INDETERMINATE ? L"\uE73C"
                                                   : L"\uE73E";
                    RECT markRc = glyph;
                    DrawTextW(dc, mark, 1, &markRc,
                              DT_CENTER | DT_VCENTER |
                                  DT_SINGLELINE | DT_NOPREFIX);
                    SetTextColor(dc, oldColor);
                    SetBkMode(dc, oldBk);
                    SelectObject(dc, oldFont);
                    DeleteObject(glyphFont);
                }
            }
        }
        wchar_t text[512] = {};
        GetWindowTextW(hWnd, text, _countof(text));
        if (text[0])
        {
            RECT textRc{glyph.right + MulDiv(8, (int)dpi, 96),
                        rc.top, rc.right, rc.bottom};
            DrawLabel(dc, hWnd, text, textRc,
                      DT_LEFT | DT_VCENTER,
                      enabled ? kText : kDisabledText);
        }
        if (GetFocus() == hWnd && enabled)
        {
            RECT focus = rc;
            InflateRect(&focus, -1, -1);
            SetTextColor(dc, kPrimary);
            DrawFocusRect(dc, &focus);
        }
    }

    inline LRESULT CALLBACK CheckBoxSubclassProc(
        HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam,
        UINT_PTR, DWORD_PTR)
    {
        if (msg == WM_ERASEBKGND) return 1;
        if (msg == WM_PAINT)
        {
            PaintClient(hWnd, [&](HDC dc, const RECT& rc) {
                PaintCheckBox(hWnd, dc, rc);
            });
            return 0;
        }
        if (msg == WM_NCDESTROY)
        {
            RemoveWindowSubclass(hWnd, CheckBoxSubclassProc, 15);
            return DefSubclassProc(hWnd, msg, wParam, lParam);
        }
        LRESULT result =
            DefSubclassProc(hWnd, msg, wParam, lParam);
        switch (msg)
        {
        case BM_SETCHECK:
        case WM_ENABLE:
        case WM_SETTEXT:
        case WM_SETFOCUS:
        case WM_KILLFOCUS:
        case WM_LBUTTONDOWN:
        case WM_LBUTTONUP:
        case WM_KEYDOWN:
        case WM_KEYUP:
            InvalidateRect(hWnd, nullptr, FALSE);
            break;
        default:
            break;
        }
        return result;
    }

    inline BOOL CALLBACK StyleDialogButtonsProc(HWND hChild,
                                                LPARAM lParam)
    {
        int primaryId = static_cast<int>(lParam);
        if (ClassIs(hChild, L"Button"))
        {
            LONG_PTR type =
                GetWindowLongPtrW(hChild, GWL_STYLE) & BS_TYPEMASK;
            if (type == BS_GROUPBOX)
            {
                // The owner-painted card is opaque now (the themed
                // group box was mostly transparent), so it must sit
                // below the controls inside it and never paint over
                // siblings.
                LONG_PTR st = GetWindowLongPtrW(hChild, GWL_STYLE);
                if (!(st & WS_CLIPSIBLINGS))
                    SetWindowLongPtrW(hChild, GWL_STYLE,
                                      st | WS_CLIPSIBLINGS);
                SetWindowPos(hChild, HWND_BOTTOM, 0, 0, 0, 0,
                             SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
                if (SubclassOnce(hChild, GroupBoxSubclassProc, 12))
                    InvalidateRect(hChild, nullptr, FALSE);
            }
            else if (type == BS_PUSHBUTTON ||
                     type == BS_DEFPUSHBUTTON ||
                     type == BS_OWNERDRAW)
            {
                StyleButton(hChild,
                            GetDlgCtrlID(hChild) == primaryId);
            }
            else if ((type == BS_CHECKBOX ||
                      type == BS_AUTOCHECKBOX ||
                      type == BS_3STATE ||
                      type == BS_AUTO3STATE ||
                      type == BS_RADIOBUTTON ||
                      type == BS_AUTORADIOBUTTON) &&
                     !(GetWindowLongPtrW(hChild, GWL_STYLE) &
                       BS_PUSHLIKE))
            {
                // Blue check, square box (paint-only subclass;
                // native toggle/state behavior is untouched).
                if (SubclassOnce(hChild, CheckBoxSubclassProc, 15))
                    InvalidateRect(hChild, nullptr, FALSE);
            }
        }
        else if (ClassIs(hChild, L"ComboBox"))
        {
            if (SubclassOnce(hChild, ComboSubclassProc, 11))
                InvalidateRect(hChild, nullptr, FALSE);
        }
        else if (ClassIs(hChild, PROGRESS_CLASSW))
        {
            if (SubclassOnce(hChild, ProgressSubclassProc, 13))
                InvalidateRect(hChild, nullptr, FALSE);
        }
        else if (ClassIs(hChild, L"ListBox"))
        {
            ApplyScrollTheme(hChild);
        }
        else if (ClassIs(hChild, L"Edit"))
        {
            LONG_PTR style = GetWindowLongPtrW(hChild, GWL_STYLE);
            if (style & (WS_VSCROLL | WS_HSCROLL))
                ApplyScrollTheme(hChild);
            // Single-line-height edits are created ES_MULTILINE
            // (no ES_WANTRETURN, so Enter still activates the
            // default button) because a true single-line edit
            // ignores the EM_SETRECT top and pins text to the
            // top of a tall box. Center the text band here.
            RECT rc;
            GetClientRect(hChild, &rc);
            int clientH = rc.bottom - rc.top;
            if ((style & ES_MULTILINE) && !(style & WS_VSCROLL) &&
                clientH > 0 && clientH <= 48)
            {
                HDC dc = GetDC(hChild);
                HFONT font =
                    (HFONT)SendMessageW(hChild, WM_GETFONT, 0, 0);
                HGDIOBJ oldFont =
                    font ? SelectObject(dc, font) : nullptr;
                TEXTMETRICW tm{};
                GetTextMetricsW(dc, &tm);
                if (oldFont) SelectObject(dc, oldFont);
                ReleaseDC(hChild, dc);
                int textH = tm.tmHeight;
                if (textH > 0 && textH < clientH)
                {
                    RECT fmt;
                    SendMessageW(hChild, EM_GETRECT, 0,
                                 (LPARAM)&fmt);
                    fmt.top = (clientH - textH) / 2;
                    fmt.bottom = fmt.top + textH;
                    SendMessageW(hChild, EM_SETRECT, 0,
                                 (LPARAM)&fmt);
                    InvalidateRect(hChild, nullptr, FALSE);
                }
            }
        }
        return TRUE;
    }

    // Apply the clearMax v1.46 theme to an auxiliary window:
    // restyle every push button (primaryId gets the blue fill)
    // and owner-paint combo/group box/progress/scrollbars. The
    // default button (Enter key) is preserved explicitly
    // because BS_DEFPUSHBUTTON is replaced by BS_OWNERDRAW.
    inline void ApplyDialogTheme(HWND hDlg, int primaryId,
                                 bool makeDefault = true)
    {
        if (!hDlg) return;
        EnumChildWindows(hDlg, StyleDialogButtonsProc,
                         static_cast<LPARAM>(primaryId));
        if (primaryId != 0 && makeDefault)
        {
            SendMessageW(hDlg, DM_SETDEFID,
                         static_cast<WPARAM>(primaryId), 0);
        }
    }

    // WM_DRAWITEM handler. Returns TRUE when the item was a
    // themed button. Painting is double-buffered: the whole
    // button is composed in a memory DC and copied once, so no
    // erased/partial frame is shown.
    inline BOOL HandleDrawItem(LPARAM lParam)
    {
        DRAWITEMSTRUCT* dis =
            reinterpret_cast<DRAWITEMSTRUCT*>(lParam);
        if (!dis || dis->CtlType != ODT_BUTTON) return FALSE;
        HWND hButton = dis->hwndItem;
        if (!hButton) return FALSE;
        LONG_PTR style = GetWindowLongPtrW(hButton, GWL_STYLE);
        if ((style & BS_TYPEMASK) != BS_OWNERDRAW) return FALSE;

        const bool primary = GetPropW(hButton, PrimaryProp()) != NULL;
        const bool hover = GetPropW(hButton, HoverProp()) != NULL;
        const bool pressed = (dis->itemState & ODS_SELECTED) != 0;
        const bool disabled =
            (dis->itemState & (ODS_DISABLED | ODS_GRAYED)) != 0;
        const bool focused = (dis->itemState & ODS_FOCUS) != 0 &&
                             (dis->itemState & ODS_NOFOCUSRECT) == 0;

        RECT rc = dis->rcItem;
        int w = rc.right - rc.left;
        int h = rc.bottom - rc.top;
        if (w <= 0 || h <= 0) return TRUE;

        HDC hdcMem = CreateCompatibleDC(dis->hDC);
        HBITMAP hBmp = CreateCompatibleBitmap(dis->hDC, w, h);
        HBITMAP hOldBmp =
            static_cast<HBITMAP>(SelectObject(hdcMem, hBmp));

        RECT rcMem = {0, 0, w, h};
        FillColor(hdcMem, rcMem, kBackground);

        COLORREF fill, border, textColor;
        if (disabled)
        {
            fill = kDisabledFill;
            border = kBorder;
            textColor = kDisabledText;
        }
        else if (primary)
        {
            fill = pressed ? kPrimaryPress
                           : (hover ? kPrimaryHover : kPrimary);
            border = fill;
            textColor = RGB(255, 255, 255);
        }
        else
        {
            fill = pressed ? kSecondaryPress
                           : (hover ? kSecondaryHover : kBackground);
            border = (hover || pressed) ? kPrimary : kBorder;
            textColor = kText;
        }

        UINT dpi = GetDpiForWindow(hButton);
        RoundedRect(hdcMem, rcMem, 2, fill, border);

        wchar_t text[256] = {};
        GetWindowTextW(hButton, text, _countof(text));
        HFONT hFont = reinterpret_cast<HFONT>(
            SendMessageW(hButton, WM_GETFONT, 0, 0));
        HGDIOBJ hOldFont =
            hFont ? SelectObject(hdcMem, hFont) : nullptr;
        SetBkMode(hdcMem, TRANSPARENT);
        SetTextColor(hdcMem, textColor);
        UINT dtFlags = DT_CENTER | DT_VCENTER | DT_SINGLELINE;
        if (dis->itemState & ODS_NOACCEL) dtFlags |= DT_HIDEPREFIX;
        DrawTextW(hdcMem, text, -1, &rcMem, dtFlags);
        if (hOldFont) SelectObject(hdcMem, hOldFont);

        if (focused && !disabled)
        {
            RECT rcFocus = rcMem;
            int inset = MulDiv(3, static_cast<int>(dpi), 96);
            if (inset < 2) inset = 2;
            InflateRect(&rcFocus, -inset, -inset);
            SetTextColor(hdcMem, kPrimary);
            DrawFocusRect(hdcMem, &rcFocus);
        }

        BitBlt(dis->hDC, rc.left, rc.top, w, h, hdcMem, 0, 0,
               SRCCOPY);
        SelectObject(hdcMem, hOldBmp);
        DeleteObject(hBmp);
        DeleteDC(hdcMem);
        return TRUE;
    }
}
}

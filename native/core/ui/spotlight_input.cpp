// Spotlight pointer, keyboard and message input.
#include "ui/spotlight.h"
#include "clock.h"

#include <windowsx.h>

#include <algorithm>
#include <cmath>

namespace atrium {

// ---- Input ----

bool Spotlight::OnTimer(WPARAM id)
{
    if (id == kQueryTimer) {
        KillTimer(surface_.Hwnd(), kQueryTimer);
        AskFiles();
        return true;
    }
    if (id == kCloseTimer) {
        Finish();
        return true;
    }
    if (id == kScrollFadeTimer) {
        KillTimer(surface_.Hwnd(), kScrollFadeTimer);
        surface_.Invalidate();
        return true;
    }
    return false;
}

void Spotlight::OnMouseMove(POINT pt)
{
    if (!tracking_) {
        TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, surface_.Hwnd(), 0};
        tracking_ = TrackMouseEvent(&tme) != FALSE;
    }
    const bool onBar = OnScrollbar(pt);
    if (onBar != scrollHover_) {
        scrollHover_ = onBar;
        if (onBar)
            NoteScrollActivity();
        surface_.Invalidate();
    }
    const int hdr = onBar ? -1 : HeaderActionAt(pt);
    if (hdr != headerActionHover_) {
        headerActionHover_ = hdr;
        surface_.Invalidate();
    }
    const int row = (onBar || hdr >= 0) ? -1 : RowAt(pt);
    const bool rev = row >= 0 && OnReveal(pt, row);
    if (row != hover_ || rev != revealHover_) {
        hover_ = row;
        revealHover_ = rev;
        surface_.Invalidate();
    }
    if (const int scope = ScopeAt(pt); scope != scopeHover_) {
        scopeHover_ = scope;
        surface_.Invalidate();
    }
    if (const int src = SourceAt(pt); src != sourceHover_) {
        sourceHover_ = src;
        surface_.Invalidate();
    }
}

void Spotlight::OnMouseDown(POINT pt)
{
    if (const int scope = ScopeAt(pt); scope >= 0) {
        SetScope(Scope(scope + 1));
        return;
    }
    if (const int src = SourceAt(pt); src >= 0) {
        SetSource(Source(src));
        return;
    }
    if (OnScrollbar(pt)) {
        float trackTop = 0, trackBottom = 0, thumbTop = 0, thumbH = 0;
        if (ScrollbarThumbRect(trackTop, trackBottom, thumbTop, thumbH)) {
            const float y = float(pt.y) / surface_.Scale();
            scrollDragging_ = true;
            scrollHover_ = true;
            scrollDragOffset_ = (y >= thumbTop && y <= thumbTop + thumbH) ? (y - thumbTop) : (thumbH * 0.5f);
            SetCapture(surface_.Hwnd());
            DragScrollTo(y);
        }
        return;
    }
    if (const int hdr = HeaderActionAt(pt); hdr >= 0) {
        ToggleSection(results_.Rows()[size_t(hdr)].section);
        return;
    }
    if (const int row = RowAt(pt); row >= 0) {
        results_.Select(row);
        OpenRow(row, (GetKeyState(VK_CONTROL) & 0x8000) != 0 || OnReveal(pt, row)); // the button at its end: where it is
    }
}

bool Spotlight::MouseMessage(UINT m, WPARAM w, LPARAM l, POINT pt, LRESULT& result)
{
    switch (m) {
    case WM_MOUSEMOVE:
        if (scrollDragging_) {
            DragScrollTo(float(pt.y) / surface_.Scale());
            return true;
        }
        if (field_.Capturing())
            return field_.HandleMessage(m, w, l, result);
        if (ScopeAt(pt) >= 0)
            field_.ClearHover();
        else
            field_.HandleMessage(m, w, l, result);
        OnMouseMove(pt);
        return true;
    case WM_MOUSELEAVE:
        tracking_ = false;
        field_.HandleMessage(m, w, l, result);
        if (scrollDragging_)
            return true;
        scopeHover_ = -1;
        revealHover_ = false;
        if (hover_ != -1 || headerActionHover_ != -1 || sourceHover_ != -1 || scrollHover_) {
            hover_ = -1;
            headerActionHover_ = -1;
            sourceHover_ = -1;
            scrollHover_ = false;
            surface_.Invalidate();
        }
        return true;
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK:
        if (m == WM_LBUTTONDOWN && !field_.Capturing() && ScopeAt(pt) >= 0) {
            SetScope(Scope(ScopeAt(pt) + 1));
            result = 0;
            return true;
        }
        if (field_.HandleMessage(m, w, l, result))
            return true;
        if (m == WM_LBUTTONDOWN) {
            OnMouseDown(pt);
            result = 0;
            return true;
        }
        return false;
    case WM_LBUTTONUP:
    case WM_CAPTURECHANGED:
        if (field_.HandleMessage(m, w, l, result))
            return true;
        if (scrollDragging_) {
            scrollDragging_ = false;
            if (m == WM_LBUTTONUP && GetCapture() == surface_.Hwnd())
                ReleaseCapture();
            NoteScrollActivity();
            surface_.Invalidate();
        }
        result = 0;
        return true;
    default: return false;
    }
}

bool Spotlight::Message(UINT m, WPARAM w, LPARAM l, LRESULT& result)
{
    const POINT pt{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
    switch (m) {
    case kOutsideClickMsg:
        OutsideMouseDown(pt);
        result = 0;
        return true;
    case kIconMsg:
        OnIconsReady();
        result = 0;
        return true;
    case kFilesMsg:
        if (Visible() && !closing_)
            OnFiles(uint32_t(w));
        result = 0;
        return true;
    case WM_TIMER:
        if (field_.HandleMessage(m, w, l, result))
            return true;
        return OnTimer(w);
    case WM_ACTIVATE:
        if (LOWORD(w) == WA_INACTIVE)
            Close();
        return false;
    case WM_MOUSEMOVE:
    case WM_MOUSELEAVE:
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK:
    case WM_LBUTTONUP:
    case WM_CAPTURECHANGED: return MouseMessage(m, w, l, pt, result);
    case WM_MOUSEWHEEL: {
        const float maxS = content_.maxScroll;
        if (maxS > 0.5f) {
            scrollTarget_ = std::clamp(scrollTarget_ - float(GET_WHEEL_DELTA_WPARAM(w)) / 120.f * spotlight::kRowH * kScrollWheelRows, 0.f, maxS);
            NoteScrollActivity();
            surface_.Invalidate();
        }
        result = 0;
        return true;
    }
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
        if (w == VK_ESCAPE) {
            if (!field_.Empty())
                field_.Clear();
            else
                Close();
            result = 0;
            return true;
        }
        if (field_.HandleMessage(m, w, l, result))
            return true;
        if (Key(w)) {
            result = 0;
            return true;
        }
        return false;
    default: return field_.HandleMessage(m, w, l, result);
    }
}

bool Spotlight::Key(WPARAM key)
{
    const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
    switch (key) {
    case VK_DOWN: Move(1); return true;
    case VK_UP: Move(-1); return true;
    case VK_NEXT: Move(8); return true;
    case VK_PRIOR: Move(-8); return true;
    case VK_RETURN: OpenRow(results_.Selected(), ctrl); return true;
    case VK_TAB: // the next scope, round to all again (Shift: back)
        SetScope((GetKeyState(VK_SHIFT) & 0x8000) ? Scope((int(results_.GetScope()) + 3) % 4) : Scope((int(results_.GetScope()) + 1) % 4));
        return true;
    case '1':
    case '2':
    case '3':
        if (!ctrl)
            return false;
        SetScope(Scope(int(key - '0')));
        return true;
    default: return false;
    }
}

void Spotlight::OutsideMouseDown(POINT screen)
{
    if (!Visible() || closing_ || scrollDragging_)
        return;
    const POINT p = surface_.ScreenToContent(screen);
    const float s = surface_.Scale(), x = float(p.x) / s, y = float(p.y) / s;
    if (x >= 0 && y >= 0 && x < w_ && y < shownH_)
        return;
    previous_ = nullptr; // the press puts the focus where it landed
    Close();
}

} // namespace atrium

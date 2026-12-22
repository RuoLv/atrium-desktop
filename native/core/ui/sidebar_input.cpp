// Sidebar pointer, wheel, splitter drag, keyboard and message handling, and hit testing.
#include "ui/sidebar.h"

#include "posted.h"
#include "shell/shell_launch.h"
#include "shell/shell_taskbar.h"

#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace atrium {

namespace {

bool InRect(const D2D1_RECT_F& r, D2D1_POINT_2F p)
{
    return r.right > r.left && r.bottom > r.top && p.x >= r.left && p.x < r.right && p.y >= r.top && p.y < r.bottom;
}

} // namespace

D2D1_POINT_2F Sidebar::ToDip(POINT pt) const
{
    const float s = std::max(1.f, surface_.Scale());
    return {static_cast<float>(pt.x) / s, static_cast<float>(pt.y) / s};
}

D2D1_RECT_F Sidebar::SearchRect() const
{
    const float left = panelLeft_ + sidebar::kPad;
    return D2D1::RectF(left, sidebar::kPad, left + sidebar::kContentWidth, sidebar::kPad + sidebar::kSearchH);
}

int Sidebar::HeaderActionAt(D2D1_POINT_2F p) const
{
    for (size_t i = 0; i < sidebar::kSectionCount; ++i)
        if (InRect(headerActionRects_[i], p))
            return static_cast<int>(i);
    return -1;
}

int Sidebar::HeaderAt(D2D1_POINT_2F p) const
{
    for (size_t i = 0; i < sidebar::kSectionCount; ++i)
        if (layout_.sections[i].visible && InRect(layout_.sections[i].header, p))
            return static_cast<int>(i);
    return -1;
}

int Sidebar::SplitterAt(D2D1_POINT_2F p) const
{
    for (size_t i = 0; i < layout_.splitters.size(); ++i)
        if (layout_.splitters[i].draggable && InRect(layout_.splitters[i].hitRect, p))
            return static_cast<int>(i);
    return -1;
}

int Sidebar::ScrollbarAt(D2D1_POINT_2F p) const
{
    for (size_t i = 0; i < sidebar::kSectionCount; ++i) {
        if (MaxScroll(i) <= 1.f)
            continue;
        const D2D1_RECT_F& body = layout_.sections[i].body;
        const float right = body.right + sidebar::kPad;
        if (p.x >= right - design::kControlScrollbarHit && p.x <= right + 2.f && p.y >= body.top && p.y <= body.bottom)
            return static_cast<int>(i);
    }
    return -1;
}

int Sidebar::SectionBodyAt(D2D1_POINT_2F p) const
{
    for (size_t i = 0; i < sidebar::kSectionCount; ++i) {
        const auto& sr = layout_.sections[i];
        if (sr.visible && !sr.collapsed && InRect(sr.body, p))
            return static_cast<int>(i);
    }
    return -1;
}

int Sidebar::EmptyActionAt(D2D1_POINT_2F p) const
{
    for (size_t i = 0; i < sidebar::kSectionCount; ++i)
        if (emptyActionRects_[i] && InRect(*emptyActionRects_[i], p))
            return static_cast<int>(i);
    return -1;
}

D2D1_RECT_F Sidebar::ItemRect(const Hit& item) const
{
    const auto sec = static_cast<size_t>(item.sec);
    const D2D1_RECT_F& body = layout_.sections[sec].body;
    const float top = body.top - scroll_[sec];
    const auto i = static_cast<size_t>(item.index);
    switch (static_cast<sidebar::Section>(item.sec)) {
    case sidebar::Section::Clipboard: return D2D1::RectF(body.left, top + clipCards_[i].y, body.right, top + clipCards_[i].y + clipCards_[i].h);
    case sidebar::Section::Recent: return D2D1::RectF(body.left, top + recentRows_[i].y, body.right, top + recentRows_[i].y + recentRows_[i].h);
    case sidebar::Section::Shelf: return sidebar::ShelfTileRect(i, body.left, top);
    }
    return {};
}

// Where the item's action buttons line up: the right end of a card's meta line or of a row; a tile's corner.
void Sidebar::ActionAnchor(const Hit& item, float& right, float& midY) const
{
    const D2D1_RECT_F r = ItemRect(item);
    switch (static_cast<sidebar::Section>(item.sec)) {
    case sidebar::Section::Clipboard:
        right = r.right - sidebar::kCardPad;
        midY = r.top + sidebar::kCardPad + clipCards_[static_cast<size_t>(item.index)].contentH + design::kSpaceS + design::kTypeFootnoteLine * 0.5f;
        break;
    case sidebar::Section::Recent:
        right = r.right - design::kSpaceS;
        midY = (r.top + r.bottom) * 0.5f;
        break;
    case sidebar::Section::Shelf:
        right = r.right - design::kSpaceXs;
        midY = r.top + design::kSpaceXs + sidebar::kShelfRemove * 0.5f;
        break;
    }
}

std::vector<Sidebar::Action> Sidebar::ActionsOf(const Hit& item) const
{
    switch (static_cast<sidebar::Section>(item.sec)) {
    case sidebar::Section::Clipboard: {
        const clipboard::Item& clip = clipSnap_.items[clipCards_[static_cast<size_t>(item.index)].itemIndex];
        if (clip.kind == clipboard::ItemKind::Files)
            return {Action::Remove, Action::Shelve, Action::Reveal};
        return {Action::Remove, Action::Shelve};
    }
    case sidebar::Section::Recent: return {Action::Remove, Action::Shelve, Action::Reveal};
    case sidebar::Section::Shelf: return {Action::Remove};
    }
    return {};
}

Sidebar::Hit Sidebar::ItemAt(D2D1_POINT_2F p) const
{
    const int sec = SectionBodyAt(p);
    if (sec < 0)
        return {};
    size_t count = 0;
    switch (static_cast<sidebar::Section>(sec)) {
    case sidebar::Section::Clipboard: count = clipCards_.size(); break;
    case sidebar::Section::Recent: count = recentRows_.size(); break;
    case sidebar::Section::Shelf: count = shelfTiles_.size(); break;
    }
    for (size_t i = 0; i < count; ++i) {
        Hit hit{sec, static_cast<int>(i)};
        if (sec == static_cast<int>(sidebar::Section::Recent) && recentRows_[i].header)
            continue;
        if (!InRect(ItemRect(hit), p))
            continue;
        float right = 0, midY = 0;
        ActionAnchor(hit, right, midY);
        const std::vector<Action> actions = ActionsOf(hit);
        const float d = sec == static_cast<int>(sidebar::Section::Shelf) ? sidebar::kShelfRemove : design::kControlIconButtonSmall;
        for (size_t slot = 0; slot < actions.size(); ++slot) {
            D2D1_RECT_F a = sidebar::ActionRect(right, midY, slot);
            a = D2D1::RectF(a.right - d, midY - d * 0.5f, a.right, midY + d * 0.5f);
            if (InRect(a, p))
                hit.action = actions[slot];
        }
        return hit;
    }
    return {};
}

void Sidebar::ClearHover()
{
    headerHover_ = headerActionHover_ = splitterHover_ = emptyActionHover_ = -1;
    hover_ = {};
    scrollHover_ = {};
    search_.ClearHover();
}

// Typing goes to the search once it is clicked: the sidebar takes the focus and stays until dismissed.
void Sidebar::FocusSearch()
{
    if (search_.Focused())
        return;
    mode_ = RevealMode::Shortcut;
    KillTimer(surface_.Hwnd(), kLeaveCheckTimer);
    if (const HWND fg = GetForegroundWindow(); fg != surface_.Hwnd()) {
        ForegroundAttach attach(fg);
        SetForegroundWindow(surface_.Hwnd());
    }
    SetFocus(surface_.Hwnd());
    search_.SetFocused(true);
}

bool Sidebar::OnTimer(WPARAM id)
{
    switch (id) {
    case kFinishCloseTimer:
        KillTimer(surface_.Hwnd(), kFinishCloseTimer);
        if (retracting_)
            FinishClose();
        return true;
    case kEdgePollTimer: PollEdgeSummon(); return true;
    case kLeaveCheckTimer: PollEdgeLeave(); return true;
    case kScrollFadeTimer:
        KillTimer(surface_.Hwnd(), kScrollFadeTimer);
        if (surface_.Visible())
            surface_.Invalidate();
        return true;
    case kPasteSendTimer:
        KillTimer(surface_.Hwnd(), kPasteSendTimer);
        SendPasteKeystroke();
        return true;
    case kConfirmTimer: CancelConfirm(); return true;
    default: return false;
    }
}

void Sidebar::OnMouseMove(POINT pt)
{
    const D2D1_POINT_2F p = ToDip(pt);
    if (splitterDragging_ >= 0) {
        config_.weights =
            sidebar::DragSplitter(splitterDragBaseCfg_, splitterDragBaseLayout_, static_cast<size_t>(splitterDragging_), p.y - splitterDragStartY_);
        UpdateLayout();
        surface_.Invalidate();
        return;
    }
    if (scrollDraggingSec_ >= 0) {
        DragScrollTo(static_cast<size_t>(scrollDraggingSec_), p.y);
        return;
    }
    if (press_.Item()) {
        if (std::abs(pt.x - pressPt_.x) > GetSystemMetrics(SM_CXDRAG) || std::abs(pt.y - pressPt_.y) > GetSystemMetrics(SM_CYDRAG))
            StartDrag();
        return;
    }
    if (!tracking_) {
        TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, surface_.Hwnd(), 0};
        tracking_ = TrackMouseEvent(&tme) != FALSE;
    }
    if (confirmSec_ >= 0 && !InRect(layout_.sections[static_cast<size_t>(confirmSec_)].header, p))
        CancelConfirm();

    bool dirty = false;
    const auto set = [&dirty](auto& field, auto value) {
        if (field != value) {
            field = value;
            dirty = true;
        }
    };
    const int sp = SplitterAt(p);
    set(splitterHover_, sp);
    const int sb = sp >= 0 ? -1 : ScrollbarAt(p);
    for (size_t i = 0; i < sidebar::kSectionCount; ++i) {
        const bool on = sb == static_cast<int>(i);
        if (on && !scrollHover_[i])
            NoteScrollActivity(i);
        set(scrollHover_[i], on);
    }
    const bool free = sp < 0 && sb < 0;
    const int act = free ? HeaderActionAt(p) : -1;
    set(headerActionHover_, act);
    set(headerHover_, free && act < 0 ? HeaderAt(p) : -1);
    set(emptyActionHover_, free ? EmptyActionAt(p) : -1);
    set(hover_, free ? ItemAt(p) : Hit{});
    if (dirty)
        surface_.Invalidate();
}

void Sidebar::OnMouseDown(POINT pt)
{
    if (!Visible())
        return;
    const D2D1_POINT_2F p = ToDip(pt);
    const int act = HeaderActionAt(p);
    if (confirmSec_ >= 0 && act != confirmSec_)
        CancelConfirm();

    if (const int sp = SplitterAt(p); sp >= 0) {
        splitterDragging_ = sp;
        splitterDragStartY_ = p.y;
        splitterDragBaseLayout_ = layout_;
        splitterDragBaseCfg_ = config_;
        SetCapture(surface_.Hwnd());
        surface_.Invalidate();
        return;
    }
    if (const int sb = ScrollbarAt(p); sb >= 0) {
        float trackTop = 0, trackBottom = 0, thumbTop = 0, thumbH = 0;
        if (ScrollbarThumbRect(static_cast<size_t>(sb), trackTop, trackBottom, thumbTop, thumbH)) {
            scrollDraggingSec_ = sb;
            scrollHover_[static_cast<size_t>(sb)] = true;
            scrollDragOffset_ = (p.y >= thumbTop && p.y <= thumbTop + thumbH) ? (p.y - thumbTop) : (thumbH * 0.5f);
            SetCapture(surface_.Hwnd());
            DragScrollTo(static_cast<size_t>(sb), p.y);
        }
        return;
    }
    if (act >= 0) {
        OnHeaderAction(static_cast<sidebar::Section>(act));
        return;
    }
    if (const int hdr = HeaderAt(p); hdr >= 0) {
        config_.collapsed[static_cast<size_t>(hdr)] = !config_.collapsed[static_cast<size_t>(hdr)];
        UpdateLayout();
        surface_.Invalidate();
        return;
    }
    if (const int empty = EmptyActionAt(p); empty >= 0) {
        LaunchRequest req;
        req.target = empty == static_cast<int>(sidebar::Section::Clipboard) ? L"ms-settings:clipboard" : L"ms-settings:personalization-start";
        req.verb = L"open";
        req.kind = LaunchTargetKind::Uri;
        req.privilege = LaunchPrivilege::ShellDefault;
        ShellLaunchAsync(std::move(req));
        Close(true);
        return;
    }
    const Hit hit = ItemAt(p);
    if (!hit.Item())
        return;
    if (hit.action != Action::None) {
        RunAction(hit);
        return;
    }
    // A press becomes a click on release, or a drag once it moves past the system's threshold.
    press_ = hit;
    pressPt_ = pt;
    SetCapture(surface_.Hwnd());
}

void Sidebar::OnMouseUp(bool released)
{
    if (press_.Item()) {
        const Hit hit = std::exchange(press_, {});
        if (GetCapture() == surface_.Hwnd())
            ReleaseCapture();
        if (released)
            Click(hit);
        return;
    }
    bool changed = false;
    if (splitterDragging_ >= 0) {
        splitterDragging_ = -1;
        changed = true;
    }
    if (scrollDraggingSec_ >= 0) {
        NoteScrollActivity(static_cast<size_t>(scrollDraggingSec_));
        scrollDraggingSec_ = -1;
        changed = true;
    }
    if (changed) {
        if (GetCapture() == surface_.Hwnd())
            ReleaseCapture();
        surface_.Invalidate();
    }
}

void Sidebar::OnMouseWheel(POINT screenPt, short delta)
{
    const int sec = SectionBodyAt(ToDip(surface_.ScreenToContent(screenPt)));
    if (sec < 0)
        return;
    const auto idx = static_cast<size_t>(sec);
    const float maxS = MaxScroll(idx);
    if (maxS <= 0.5f)
        return;
    scrollTarget_[idx] = std::clamp(scrollTarget_[idx] - static_cast<float>(delta) / 120.f * kScrollWheelStep, 0.f, maxS);
    NoteScrollActivity(idx);
    surface_.Invalidate();
}

bool Sidebar::OnSetCursor(LPARAM l)
{
    if (LOWORD(l) != HTCLIENT)
        return false;
    if (splitterDragging_ >= 0 || splitterHover_ >= 0) {
        SetCursor(LoadCursorW(nullptr, IDC_SIZENS));
        return true;
    }
    return false;
}

void Sidebar::OnOutsideMouseDown(POINT screen)
{
    if (!Visible() || Holding())
        return;
    const D2D1_POINT_2F p = ToDip(surface_.ScreenToContent(screen));
    if (p.x >= panelLeft_ && p.x < panelLeft_ + w_ && p.y >= 0.f && p.y < h_)
        return;
    Close(true);
}

bool Sidebar::MouseMessage(UINT m, WPARAM w, LPARAM l, LRESULT& result)
{
    const POINT pt{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
    if (search_.Capturing())
        return search_.HandleMessage(m, w, l, result);
    switch (m) {
    case WM_MOUSEMOVE:
        search_.HandleMessage(m, w, l, result);
        OnMouseMove(pt);
        return true;
    case WM_MOUSELEAVE:
        tracking_ = false;
        if (!Holding()) {
            ClearHover();
            surface_.Invalidate();
        }
        return true;
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK:
        if (search_.Contains(pt)) {
            FocusSearch();
            return search_.HandleMessage(m, w, l, result);
        }
        if (m == WM_LBUTTONDOWN)
            OnMouseDown(pt);
        result = 0;
        return true;
    default: // WM_LBUTTONUP, WM_CAPTURECHANGED
        OnMouseUp(m == WM_LBUTTONUP);
        result = 0;
        return true;
    }
}

bool Sidebar::Message(UINT m, WPARAM w, LPARAM l, LRESULT& result)
{
    switch (m) {
    case WM_TIMER: return search_.HandleMessage(m, w, l, result) || OnTimer(w);
    case kOutsideClickMsg: OnOutsideMouseDown(POINT{GET_X_LPARAM(l), GET_Y_LPARAM(l)}); break;
    case kClipboardReadyMsg: OnClipboardSnapshot(TakePosted<clipboard::Snapshot>(l)); break;
    case kClipboardPasteMsg:
        Close(false);
        if (w != 0 && pasteTarget_)
            SetTimer(surface_.Hwnd(), kPasteSendTimer, 50, nullptr);
        break;
    case kRecentReadyMsg: OnRecentSnapshot(TakePosted<RecentSnapshot>(l)); break;
    case kRecentChangedMsg:
        if (Visible())
            RequestRecentRefresh();
        break;
    case kRecentSizeMsg: OnSize(sidebar::Section::Recent, TakePosted<file_sizes::SizeResult>(l)); break;
    case kShelfSizeMsg: OnSize(sidebar::Section::Shelf, TakePosted<file_sizes::SizeResult>(l)); break;
    case kIconReadyMsg: OnIconsReady(); break;
    case WM_ACTIVATE:
        if (LOWORD(w) == WA_INACTIVE && mode_ == RevealMode::Shortcut && !Holding())
            Close(true);
        return false;
    case WM_SETCURSOR:
        if (!OnSetCursor(l))
            return false;
        result = TRUE;
        return true;
    case WM_MOUSEMOVE:
    case WM_MOUSELEAVE:
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK:
    case WM_LBUTTONUP:
    case WM_CAPTURECHANGED: return MouseMessage(m, w, l, result);
    case WM_MOUSEWHEEL: OnMouseWheel(POINT{GET_X_LPARAM(l), GET_Y_LPARAM(l)}, GET_WHEEL_DELTA_WPARAM(w)); break;
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
        if (w != VK_ESCAPE)
            return search_.HandleMessage(m, w, l, result);
        // Esc steps back: the confirmation, then the search, then the sidebar.
        if (confirmSec_ >= 0)
            CancelConfirm();
        else if (!search_.Empty())
            search_.Clear();
        else
            Close(true);
        break;
    default: return search_.HandleMessage(m, w, l, result);
    }
    result = 0;
    return true;
}

} // namespace atrium

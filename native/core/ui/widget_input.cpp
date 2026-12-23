#include "ui/widget_internal.h"

#include "clock.h"
#include "localization.h"
#include "log.h"
#include "shell/media_session.h"
#include "shell/shell_launch.h"
#include "shell/shell_taskbar.h"

#include <imm.h>
#include <shobjidl.h>
#include <windowsx.h>

#include <algorithm>
#include <cstring>
#include <cmath>

namespace atrium {

using namespace widget_detail;

namespace {

size_t StepBack(const std::wstring& text, size_t i)
{
    if (i >= 2 && IS_LOW_SURROGATE(text[i - 1]) && IS_HIGH_SURROGATE(text[i - 2]))
        return i - 2;
    return i ? i - 1 : 0;
}

size_t StepAhead(const std::wstring& text, size_t i)
{
    if (i + 1 < text.size() && IS_HIGH_SURROGATE(text[i]) && IS_LOW_SURROGATE(text[i + 1]))
        return i + 2;
    return std::min(i + 1, text.size());
}

std::wstring ShelfHoverKey(const std::vector<WidgetHit>& hits, const std::optional<D2D1_POINT_2F>& pt)
{
    if (!pt)
        return {};
    for (const WidgetHit& h : hits) {
        if ((h.id == L"shelf-add" || h.id.starts_with(L"shelf:") || h.id.starts_with(L"filter:")) && pt->x >= h.rect.left && pt->x < h.rect.right &&
            pt->y >= h.rect.top && pt->y < h.rect.bottom) {
            const bool insideCell = pt->x >= h.rect.left + 2 && pt->x < h.rect.right - 2 && pt->y >= h.rect.top + 2 && pt->y < h.rect.bottom - 2;
            return h.id + (insideCell ? L"|1" : L"|0");
        }
    }
    return {};
}

void LaunchWeatherAsync()
{
    auto req = std::make_unique<LaunchRequest>();
    req->target = L"msnweather:";
    req->verb = L"open";
    req->kind = LaunchTargetKind::Uri;
    req->privilege = LaunchPrivilege::ShellDefault;
    auto cb = [](PTP_CALLBACK_INSTANCE, PVOID ctx) {
        std::unique_ptr<LaunchRequest> weatherReq(static_cast<LaunchRequest*>(ctx));
        if (ShellLaunch(*weatherReq).outcome == LaunchOutcome::Failed) {
            LaunchRequest fallback;
            fallback.target = L"https://www.msn.cn/zh-cn/weather/forecast";
            fallback.verb = L"open";
            fallback.kind = LaunchTargetKind::Uri;
            fallback.privilege = LaunchPrivilege::ShellDefault;
            ShellLaunchAsync(std::move(fallback));
        }
    };
    if (TrySubmitThreadpoolCallback(cb, req.get(), nullptr)) {
        [[maybe_unused]] LaunchRequest* raw = req.release();
        return;
    }
    LaunchRequest fallback;
    fallback.target = L"https://www.msn.cn/zh-cn/weather/forecast";
    fallback.verb = L"open";
    fallback.kind = LaunchTargetKind::Uri;
    fallback.privilege = LaunchPrivilege::ShellDefault;
    ShellLaunchAsync(std::move(fallback));
}

} // namespace

int DesktopWidgets::GripAt(const Widget& w, POINT screen) const
{
    if (!w.surface || !Resizable(w.kind))
        return 0;
    RECT r = w.surface->Rect();
    int g = int(std::lround(kGrip * w.surface->Scale()));
    if (screen.y < r.bottom - g || !PtInRect(&r, screen))
        return 0;
    return screen.x < r.left + g ? -1 : screen.x >= r.right - g ? 1 : 0;
}

// Dragging the grip: the size whose corner is nearest the pointer, among those the widget has
// and that fit where it stands; it glides there at once, as the sizes of the menu do.
void DesktopWidgets::DragSize(Widget& w, POINT screen)
{
    const WidgetDisplay* display = FindActiveDisplay(w.display);
    if (!display)
        return;
    const float s = WidgetDisplayScale(*display);
    const RECT& d = w.downRect; // the edges that stay: the top, and the side away from the grip
    float width = float(w.growLeft ? d.right - screen.x : screen.x - d.left) / s;
    float height = float(screen.y - d.top) / s;
    const float half = kWidgetCell + (kWidgetGap + kWidgetCell) / 2; // between one cell and two
    WidgetSize size = height > half ? WidgetSize::Large : width > half ? WidgetSize::Medium : WidgetSize::Small;
    if (!WidgetSupports(w.kind, size)) {
        if (size == WidgetSize::Large)
            size = WidgetSupports(w.kind, WidgetSize::Medium) ? WidgetSize::Medium : WidgetSize::Small;
        else if (size == WidgetSize::Small)
            size = WidgetSupports(w.kind, WidgetSize::Medium) ? WidgetSize::Medium : WidgetSize::Large;
        else
            size = WidgetSupports(w.kind, WidgetSize::Small) ? WidgetSize::Small : WidgetSize::Large;
    }
    if (!WidgetSupports(w.kind, size))
        return;
    // The column that keeps the fixed side where it was: within half a cell, or the widget stays
    // as it is.
    int col = -1;
    LONG best = LONG(std::lround((kWidgetCell + kWidgetGap) * s / 2));
    for (int c = std::max(0, w.downCol - 2); c <= w.downCol + 2; ++c) {
        if (!Fits(*display, c, w.row, size, &w))
            continue;
        RECT r = WidgetDisplayCellRect(*display, c, w.row, size);
        LONG off = std::abs(w.growLeft ? r.right - d.right : r.left - d.left);
        if (off <= best) {
            best = off;
            col = c;
        }
    }
    if (col < 0 || (size == w.size && col == w.col))
        return;
    w.size = size;
    w.col = col;
    if (w.kind == WidgetKind::DeskFiles && size != WidgetSize::Large) {
        w.content.text.clear();
        w.content.scroll = 0;
    }
    Place(w, true);
    w.surface->Invalidate();
}

LRESULT DesktopWidgets::MouseActivate(const Widget&, LPARAM) const
{
    // Widget surfaces are monitor-sized and stay WS_EX_NOACTIVATE; editing activates editHost_.
    return MA_NOACTIVATE;
}

bool DesktopWidgets::UpdateCursor(const Widget& w, LPARAM lp, LRESULT& r) const
{
    POINT p;
    GetCursorPos(&p);
    int grip = w.resizing ? (w.growLeft ? -1 : 1) : w.down ? 0 : GripAt(w, p);
    if (LOWORD(lp) != HTCLIENT || !grip)
        return false;
    SetCursor(LoadCursorW(nullptr, grip < 0 ? IDC_SIZENESW : IDC_SIZENWSE));
    r = TRUE;
    return true;
}

bool DesktopWidgets::ShouldStayVisible(const Widget& w) const { return enabled_ && w.displayActive && !w.overflowHidden && w.surface && w.surface->Visible(); }

void DesktopWidgets::RequestRestack()
{
    if (!zMoving_ && !restackPosted_)
        restackPosted_ = PostMessageW(host_, WM_WIDGET_RESTACK, 0, 0) != FALSE;
}

bool DesktopWidgets::NeedsVisibilityRestore(const Widget& w) const
{
    if (!ShouldStayVisible(w))
        return false;
    const HWND hw = w.surface->Hwnd();
    return !IsWindowVisible(hw) || IsIconic(hw);
}

bool DesktopWidgets::OnWindowPosChanging(Widget& w, WINDOWPOS* pos)
{
    if (!pos)
        return false;
    if (ShouldStayVisible(w) && (pos->flags & SWP_HIDEWINDOW) != 0) {
        pos->flags &= ~SWP_HIDEWINDOW;
        RequestRestack();
    }
    // Only Restack may move widgets in the z-order.
    if (!zMoving_) {
        if (!(pos->flags & SWP_NOZORDER))
            RequestRestack();
        pos->flags |= SWP_NOZORDER;
    }
    return false;
}

bool DesktopWidgets::OnMouseWheel(Widget& w, WPARAM wp) const
{
    if (w.kind == WidgetKind::DeskFiles || w.kind == WidgetKind::DeskApps) {
        // Row by row, so the box never stops on part of one.
        const float row = ShelfRowHeight(w.kind, w.size, w.content.hideNames);
        const float to = w.content.scroll - std::round(float(GET_WHEEL_DELTA_WPARAM(wp)) / WHEEL_DELTA) * row;
        w.content.scroll = std::clamp(std::round(to / row) * row, 0.f, ShelfScrollMax(w.kind, w.size, w.content, world_));
        w.surface->Invalidate();
        return true;
    }
    if (w.kind != WidgetKind::Reminders)
        return false;
    w.content.scroll =
        std::clamp(w.content.scroll - float(GET_WHEEL_DELTA_WPARAM(wp)) / WHEEL_DELTA * kReminderRow * 3, 0.f, ReminderScrollMax(w.content, w.size));
    w.surface->Invalidate();
    return true;
}

bool DesktopWidgets::OnMouseLeave(Widget& w) const
{
    w.tracking = false;
    w.content.pointer.reset();
    if (w.hover && !w.down) {
        w.hover = false;
        w.surface->Invalidate();
    }
    return true;
}

bool DesktopWidgets::OnLButtonDown(Widget& w)
{
    EndAnyEdit(&w);
    w.down = true;
    w.dragging = false;
    w.shelfDragPath.clear();
    w.shelfDragging = false;
    GetCursorPos(&w.downAt);
    w.downRect = w.surface->Rect();
    int grip = GripAt(w, w.downAt);
    w.growLeft = grip < 0;
    w.resizing = grip != 0;
    w.downSize = w.size;
    w.downCol = w.col;
    if (w.resizing) {
        EndEdit(w);
        w.surface->ReserveResize(D2D1::SizeF(WidgetWidth(WidgetSupports(w.kind, WidgetSize::Medium) ? WidgetSize::Medium : WidgetSize::Small),
                                             WidgetHeight(WidgetSupports(w.kind, WidgetSize::Large) ? WidgetSize::Large : WidgetSize::Small)));
    } else if (w.kind == WidgetKind::DeskFiles || w.kind == WidgetKind::DeskApps) {
        const POINT c = w.surface->ScreenToContent(w.downAt);
        const float s = w.surface->Scale(), x = float(c.x) / s, y = float(c.y) / s;
        for (const WidgetHit& h : w.hits)
            if (h.id.starts_with(L"shelf:") && x >= h.rect.left && x < h.rect.right && y >= h.rect.top && y < h.rect.bottom) {
                w.shelfDragPath = h.id.substr(6);
                break;
            }
    } else if (w.kind == WidgetKind::Reminders && w.content.editing) {
        const POINT c = w.surface->ScreenToContent(w.downAt);
        const D2D1_POINT_2F p = D2D1::Point2F(float(c.x) / w.surface->Scale(), float(c.y) / w.surface->Scale());
        const bool onRowControl = std::ranges::any_of(w.hits, [&](const WidgetHit& h) {
            return h.id != L"caret" && (h.id.starts_with(L"item:") || h.id.starts_with(L"toggle:") || h.id == L"add") && p.x >= h.rect.left &&
                   p.x < h.rect.right && p.y >= h.rect.top && p.y < h.rect.bottom;
        });
        if (!onRowControl)
            EndEdit(w);
    }
    w.selecting = !w.resizing && w.kind == WidgetKind::Notes && w.content.editing;
    if (w.selecting) // in the note being typed: the press places the caret (Shift: extends the selection)
        PlaceCaret(w, (GetKeyState(VK_SHIFT) & 0x8000) != 0);
    SetCapture(w.surface->Hwnd());
    return true;
}

bool DesktopWidgets::OnMouseMove(Widget& w)
{
    if (!w.tracking) {
        TRACKMOUSEEVENT t{sizeof(t), TME_LEAVE, w.surface->Hwnd(), 0};
        w.tracking = TrackMouseEvent(&t) != FALSE;
    }
    if (!w.hover) {
        w.hover = true;
        w.surface->Invalidate();
    }
    if (w.kind == WidgetKind::DeskFiles || w.kind == WidgetKind::DeskApps) {
        POINT at;
        GetCursorPos(&at);
        const POINT c = w.surface->ScreenToContent(at);
        const D2D1_POINT_2F next = D2D1::Point2F(float(c.x) / w.surface->Scale(), float(c.y) / w.surface->Scale());
        const std::wstring prevHit = ShelfHoverKey(w.hits, w.content.pointer);
        const std::wstring nextHit = ShelfHoverKey(w.hits, next);
        w.content.pointer = next;
        if (w.shelfDragging || nextHit != prevHit)
            w.surface->Invalidate();
    }
    if (!w.down)
        return true;
    if (w.selecting) {
        PlaceCaret(w, true);
        return true;
    }
    POINT p;
    GetCursorPos(&p);
    if (w.resizing) {
        DragSize(w, p);
        return true;
    }
    const float s = w.surface->Scale();
    int dx = p.x - w.downAt.x, dy = p.y - w.downAt.y;
    if (!w.shelfDragPath.empty()) {
        if (!w.shelfDragging && std::abs(dx) + std::abs(dy) > int(6 * s))
            w.shelfDragging = true;
        if (w.shelfDragging) {
            const POINT c = w.surface->ScreenToContent(p);
            w.content.dragPath = w.shelfDragPath;
            w.content.dragAt = D2D1::Point2F(float(c.x) / s, float(c.y) / s);
            UpdateShelfTarget(w, ClockMs());
            SetTimer(host_, kShelfDragTimer, 30, nullptr);
            w.surface->Invalidate();
        }
        return true;
    }
    if (!w.dragging && std::abs(dx) + std::abs(dy) > int(6 * s)) {
        w.dragging = true;
        w.glideMs = 0;
        EndEdit(w);
        Restack(); // dragging stays on the desktop, below open application windows
    }
    if (w.dragging)
        w.surface->Move(RECT{w.downRect.left + dx, w.downRect.top + dy, w.downRect.right + dx, w.downRect.bottom + dy});
    return true;
}

void DesktopWidgets::FinishResize(Widget& w)
{
    if (w.glideMs <= 0)
        w.surface->ReserveResize(D2D1::SizeF());
    if (w.size != w.downSize) {
        w.savedCol = w.col;
        w.savedRow = w.row;
        w.overflowHidden = false;
        if (w.kind == WidgetKind::Photos)
            LoadPhoto(w, false); // the same photo, cropped for the new size
        Save();
        Log(L"widgets: %s resized to %s at %d,%d", NameOf(w.kind), SizeName(w.size), w.col, w.row);
    }
}

void DesktopWidgets::FinishDrag(Widget& w)
{
    // Snaps to the nearest free place on the release display (or returns if none) and glides there.
    const RECT cur = w.surface->Rect();
    POINT releasePt{};
    GetCursorPos(&releasePt);
    std::vector<WidgetDisplay> active;
    for (const WidgetDisplay& d : displays_)
        if (IsDisplayActive(d.id))
            active.push_back(d);
    std::vector<WidgetPlacement> occupied;
    occupied.reserve(widgets_.size());
    for (const auto& other : widgets_)
        if (other.get() != &w && other->displayActive && !other->overflowHidden)
            occupied.push_back({other->display, other->size, other->col, other->row});
    const WidgetDropTarget drop = ResolveWidgetDropTarget(active, w.display, w.col, w.row, w.size, cur, releasePt, occupied);
    const bool displayChanged = drop.display != w.display;
    w.display = drop.display;
    w.col = drop.col;
    w.row = drop.row;
    w.savedCol = w.col;
    w.savedRow = w.row;
    w.overflowHidden = false;
    Place(w, true);
    if (displayChanged && w.kind == WidgetKind::Photos)
        LoadPhoto(w, false);
    Save();
    Restack();
    Log(L"widgets: %s moved to %d,%d", NameOf(w.kind), w.col, w.row);
}

// The gap a dragged icon would fill: the cell under the pointer, taken once the pointer rests there
// (kShelfRestMs) as Launchpad does, so passing over icons does not shuffle them. Resting on the
// grid's top or bottom rim turns a page (ShelfDragTick).
void DesktopWidgets::UpdateShelfTarget(Widget& w, double now)
{
    if (!w.content.dragAt || !world_.shelf)
        return;
    const auto shown = ShelfVisibleItems(w.kind, w.content, *world_.shelf);
    if (w.content.dragTarget < 0) { // lifted: the gap is where it was
        w.shelfPending = -1;
        w.shelfEdge = 0;
        for (size_t i = 0; i < shown.size(); ++i)
            if (ShelfPathEqual((*world_.shelf)[shown[i]].path, w.shelfDragPath))
                w.content.dragTarget = int(i);
    }
    const D2D1_POINT_2F pt = *w.content.dragAt;
    const int slot = ShelfSlotAt(w.kind, w.size, w.content, shown.size(), pt);
    if (slot < 0 || slot == w.content.dragTarget) {
        w.shelfPending = -1;
    } else if (slot != w.shelfPending) {
        w.shelfPending = slot;
        w.shelfPendingMs = now;
    }
    if (const int edge = ShelfDragEdge(w.kind, w.size, w.content, pt); edge != w.shelfEdge) {
        w.shelfEdge = edge;
        w.shelfEdgeMs = now;
    }
}

void DesktopWidgets::ShelfDragTick()
{
    const double now = ClockMs();
    bool any = false;
    for (auto& wd : widgets_) {
        Widget& w = *wd;
        if (!w.shelfDragging || !w.content.dragAt)
            continue;
        any = true;
        bool changed = false;
        if (w.shelfEdge != 0 && now - w.shelfEdgeMs >= kShelfEdgeMs) {
            w.shelfEdgeMs = now;
            const float row = ShelfRowHeight(w.kind, w.size, w.content.hideNames);
            const float page = ShelfPageHeight(w.kind, w.size, w.content.hideNames);
            const float to =
                std::clamp(std::round((w.content.scroll + float(w.shelfEdge) * page) / row) * row, 0.f, ShelfScrollMax(w.kind, w.size, w.content, world_));
            if (to != w.content.scroll) {
                w.content.scroll = to;
                UpdateShelfTarget(w, now);
                changed = true;
            }
        }
        if (w.shelfPending >= 0 && now - w.shelfPendingMs >= kShelfRestMs) {
            w.content.dragTarget = std::exchange(w.shelfPending, -1);
            changed = true;
        }
        if (changed)
            w.surface->Invalidate();
    }
    if (!any)
        KillTimer(host_, kShelfDragTimer);
}

void DesktopWidgets::FinishShelfDrag(Widget& w)
{
    const std::wstring dragPath = std::move(w.shelfDragPath);
    // Let go over a cell: there, even before the neighbours made room.
    const int targetIdx = w.shelfPending >= 0 ? w.shelfPending : w.content.dragTarget;
    w.content.dropPath = dragPath;
    w.content.dropFrom = w.content.dragAt;
    w.shelfPending = -1;
    w.shelfEdge = 0;
    w.shelfDragPath.clear();
    w.content.dragPath.clear();
    w.content.dragAt.reset();
    w.content.dragTarget = -1;
    if (world_.shelf && targetIdx >= 0 && !dragPath.empty()) {
        const auto shown = ShelfVisibleItems(w.kind, w.content, *world_.shelf);
        std::vector<std::wstring> visiblePaths;
        visiblePaths.reserve(shown.size());
        size_t fromIdx = SIZE_MAX;
        for (size_t i = 0; i < shown.size(); ++i) {
            const std::wstring& path = (*world_.shelf)[shown[i]].path;
            if (ShelfPathEqual(path, dragPath))
                fromIdx = i;
            visiblePaths.push_back(path);
        }
        if (fromIdx != SIZE_MAX && size_t(targetIdx) != fromIdx) {
            ShelfReorder(w.content.order, visiblePaths, fromIdx, size_t(targetIdx), kMaxShelfPins * 2);
            Save();
        }
    }
    if (w.surface)
        w.surface->Invalidate();
}

bool DesktopWidgets::OnLButtonUpOrCapture(Widget& w, UINT m, LPARAM lp)
{
    if (!w.down)
        return m == WM_LBUTTONUP;
    w.down = false;
    bool dragged = w.dragging, resized = w.resizing, selected = w.selecting, shelfDragged = w.shelfDragging;
    w.dragging = w.resizing = w.selecting = w.shelfDragging = false;
    if (m == WM_LBUTTONUP && GetCapture() == w.surface->Hwnd())
        ReleaseCapture();
    POINT at;
    GetCursorPos(&at);
    if (RECT now = w.surface->Rect(); w.hover && !PtInRect(&now, at)) {
        w.hover = false; // let go outside it (its WM_MOUSELEAVE came while it was held)
        w.surface->Invalidate();
    }
    if (shelfDragged) {
        if (m == WM_LBUTTONUP)
            FinishShelfDrag(w);
        else {
            w.content.dropPath = w.shelfDragPath; // cancelled: it glides back
            w.content.dropFrom = w.content.dragAt;
            w.shelfDragPath.clear();
            w.shelfPending = -1;
            w.shelfEdge = 0;
            w.content.dragPath.clear();
            w.content.dragAt.reset();
            w.content.dragTarget = -1;
            w.surface->Invalidate();
        }
        return true;
    }
    w.shelfDragPath.clear();
    if (resized)
        FinishResize(w);
    else if (dragged)
        FinishDrag(w);
    else if (m == WM_LBUTTONUP && !selected) {
        if (Editable(w.kind))
            Click(w, POINT{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)});
        else
            Activate(w);
    }
    return true;
}

bool DesktopWidgets::Message(Widget& w, UINT m, WPARAM wp, LPARAM lp, LRESULT& r)
{
    switch (m) {
    case WM_MOUSEACTIVATE: r = MouseActivate(w, lp); return true;
    case WM_SYSCOMMAND:
        if (ShouldStayVisible(w) && (wp & 0xFFF0) == SC_MINIMIZE) {
            RequestRestack();
            r = 0;
            return true;
        }
        return false;
    case WM_WINDOWPOSCHANGING: return OnWindowPosChanging(w, reinterpret_cast<WINDOWPOS*>(lp));
    // Win+D may minimize or hide without SWP_HIDEWINDOW. Restore after the shell finishes changing the window.
    case WM_SHOWWINDOW:
    case WM_SIZE:
        if ((m == WM_SHOWWINDOW ? !wp : wp == SIZE_MINIMIZED) && ShouldStayVisible(w))
            RequestRestack();
        return false;
    case WM_WINDOWPOSCHANGED:
        if (!zMoving_ && NeedsVisibilityRestore(w))
            RequestRestack();
        return false;
    case WM_MOUSEWHEEL: return OnMouseWheel(w, wp);
    case WM_SETCURSOR: return UpdateCursor(w, lp, r);
    case WM_MOUSELEAVE: return OnMouseLeave(w);
    case WM_LBUTTONDOWN: return OnLButtonDown(w);
    case WM_MOUSEMOVE: return OnMouseMove(w);
    case WM_LBUTTONUP:
    case WM_CAPTURECHANGED: return OnLButtonUpOrCapture(w, m, lp);
    case WM_RBUTTONUP: Menu(w); return true;
    case WM_LBUTTONDBLCLK:
    case WM_RBUTTONDOWN: return true;
    case WM_CHAR:
    case WM_KEYDOWN: return w.content.editing && Key(w, m, wp);
    case WM_KILLFOCUS: EndEdit(w); return false;
    case WM_IME_STARTCOMPOSITION: PlaceImeWindow(w); return false; // the input method's own window
    default: return false;
    }
}

bool DesktopWidgets::ActivateHit(Widget& w)
{
    POINT p;
    GetCursorPos(&p);
    const POINT c = w.surface->ScreenToContent(p);
    const float s = w.surface->Scale(), x = float(c.x) / s, y = float(c.y) / s;
    std::wstring id;
    for (const WidgetHit& h : w.hits)
        if (x >= h.rect.left && x < h.rect.right && y >= h.rect.top && y < h.rect.bottom) {
            id = h.id;
            break;
        }
    if (id.empty())
        return false;
    if (id.starts_with(L"music:")) {
        if (!media_)
            return true;
        AllowSetForegroundWindow(ASFW_ANY);
        const std::wstring what = id.substr(6);
        if (what == L"lyrics") {
            world_.mediaLyricsOn = !world_.mediaLyricsOn;
            InvalidateKind(WidgetKind::Music);
        }
        media_->Command(what == L"play"   ? MediaCommand::PlayPause :
                        what == L"prev"   ? MediaCommand::Previous :
                        what == L"next"   ? MediaCommand::Next :
                        what == L"like"   ? MediaCommand::Like :
                        what == L"lyrics" ? MediaCommand::Lyrics :
                                            MediaCommand::ActivateApp);
        return true;
    }
    if (id.starts_with(L"filter:")) {
        w.content.text = id.substr(7);
        w.content.scroll = 0;
        SaveSoon();
        w.surface->Invalidate();
        return true;
    }
    if (id == L"shelf-add") {
        AddToShelf(w);
        return true;
    }
    if (id.starts_with(L"shelf:")) {
        w.surface->Ripple(x, y);
        LaunchRequest req;
        req.target = id.substr(6);
        req.verb = L"open";
        req.kind = LaunchTargetKind::Document;
        req.privilege = LaunchPrivilege::ShellDefault;
        ShellLaunchAsync(std::move(req));
        return true;
    }
    return false;
}

void DesktopWidgets::Activate(Widget& w)
{
    if (ActivateHit(w))
        return;
    POINT p;
    GetCursorPos(&p);
    POINT c = w.surface->ScreenToContent(p);
    float s = w.surface->Scale();
    w.surface->Ripple(float(c.x) / s, float(c.y) / s);
    std::wstring open;
    LaunchTargetKind kind = LaunchTargetKind::Uri;
    switch (w.kind) {
    case WidgetKind::Clock:
    case WidgetKind::Digital: open = L"ms-clock:"; break;
    case WidgetKind::Calendar:
        if (onCalendar)
            onCalendar();
        break;
    case WidgetKind::System:
        open = L"taskmgr.exe";
        kind = LaunchTargetKind::Executable;
        break;
    case WidgetKind::Battery: open = world_.status.battery ? L"ms-settings:batterysaver" : L"ms-settings:powersleep"; break;
    case WidgetKind::Bluetooth: open = L"ms-settings:bluetooth"; break; // Bluetooth & devices: each device with its battery
    case WidgetKind::Music:
        if (media_)
            media_->ActivateApp();
        break;
    case WidgetKind::DeskFiles:
    case WidgetKind::DeskApps:
        open = L"shell:Desktop";
        kind = LaunchTargetKind::Folder;
        break;
    case WidgetKind::Network: open = L"ms-settings:network-status"; break; // 网络和 Internet: the adapters, their speeds and their usage
    case WidgetKind::Photos:
        if (w.content.photo.empty()) {
            PickFolder(w);
        } else {
            open = w.content.photo;
            kind = LaunchTargetKind::Folder;
        }
        break;
    case WidgetKind::WeatherCalendar:
        // Its calendar is the right part, or the lower one.
        if (float(w.size == WidgetSize::Large ? c.y : c.x) / s < kWidgetCell)
            LaunchWeatherAsync();
        else if (onCalendar)
            onCalendar();
        break;
    case WidgetKind::Weather:
        // Windows' weather app, else its web page (off the UI thread).
        LaunchWeatherAsync();
        break;
    default: break;
    }
    if (!open.empty()) {
        LaunchRequest req;
        req.target = open;
        req.verb = L"open";
        req.kind = kind;
        req.privilege = LaunchPrivilege::ShellDefault;
        ShellLaunchAsync(std::move(req));
    }
    Log(L"widgets: %s opened", NameOf(w.kind));
}

void DesktopWidgets::Click(Widget& w, POINT content)
{
    float s = w.surface->Scale();
    if (w.kind == WidgetKind::Notes) {
        StartEdit(w, -1);
        w.content.place = D2D1::Point2F(float(content.x) / s, float(content.y) / s);
        w.content.placeExtends = false;
        return;
    }
    D2D1_POINT_2F p = D2D1::Point2F(float(content.x) / s, float(content.y) / s);
    std::wstring id;
    for (const WidgetHit& h : w.hits)
        if (h.id != L"caret" && p.x >= h.rect.left && p.x < h.rect.right && p.y >= h.rect.top && p.y < h.rect.bottom) {
            id = h.id;
            break;
        }
    WidgetContent& c = w.content;
    if (id.starts_with(L"toggle:")) {
        size_t i = size_t(_wtoi(id.c_str() + 7));
        if (c.editing && c.item == int(i))
            EndEdit(w);
        if (i < c.items.size() && !c.items[i].text.empty()) {
            c.items[i].done = !c.items[i].done;
            SaveSoon();
        }
        w.surface->Invalidate();
    } else if (id.starts_with(L"item:")) {
        StartEdit(w, _wtoi(id.c_str() + 5));
    } else if (id == L"add") {
        EndEdit(w);
        c.items.push_back({});
        StartEdit(w, int(c.items.size()) - 1);
    } else {
        EndEdit(w);
    }
}

LRESULT CALLBACK DesktopWidgets::EditHostProc(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
    auto* self = reinterpret_cast<DesktopWidgets*>(GetWindowLongPtrW(h, GWLP_USERDATA));
    if (!self)
        return DefWindowProcW(h, m, wp, lp);
    switch (m) {
    case WM_NCHITTEST: return HTTRANSPARENT;
    case WM_KEYDOWN:
    case WM_CHAR:
        if (self->editingWidget_ && self->Has(self->editingWidget_) && self->editingWidget_->content.editing && self->Key(*self->editingWidget_, m, wp))
            return 0;
        break;
    case WM_IME_STARTCOMPOSITION:
        if (self->editingWidget_ && self->Has(self->editingWidget_) && self->editingWidget_->content.editing)
            self->PlaceImeWindow(*self->editingWidget_);
        break;
    case WM_KILLFOCUS:
        if (self->editingWidget_ && self->Has(self->editingWidget_))
            self->EndEdit(*self->editingWidget_, false);
        break;
    case WM_CLOSE:
        if (self->editingWidget_ && self->Has(self->editingWidget_))
            self->EndEdit(*self->editingWidget_, false);
        return 0;
    default: break;
    }
    return DefWindowProcW(h, m, wp, lp);
}

bool DesktopWidgets::EnsureEditHost()
{
    if (editHost_ && IsWindow(editHost_))
        return true;
    constexpr wchar_t kEditHostClass[] = L"AtriumWidgetEditHost";
    static bool registered = false;
    if (!registered) {
        WNDCLASSEXW wc{sizeof(wc)};
        wc.lpfnWndProc = EditHostProc;
        wc.hInstance = instance_;
        wc.lpszClassName = kEditHostClass;
        RegisterClassExW(&wc);
        registered = true;
    }
    editHost_ = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_LAYERED | WS_EX_TRANSPARENT, kEditHostClass, L"Atrium Widget Edit Host", WS_POPUP, 0, 0, 1, 1, nullptr,
                                nullptr, instance_, nullptr);
    if (!editHost_)
        return false;
    SetWindowLongPtrW(editHost_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
    SetLayeredWindowAttributes(editHost_, 0, 255, LWA_ALPHA);
    if (HRGN empty = CreateRectRgn(0, 0, 0, 0); empty && !SetWindowRgn(editHost_, empty, FALSE))
        DeleteObject(empty);
    return true;
}

void DesktopWidgets::DestroyEditHost()
{
    if (!editHost_)
        return;
    HWND hw = std::exchange(editHost_, nullptr);
    SetWindowLongPtrW(hw, GWLP_USERDATA, 0);
    DestroyWindow(hw);
}

void DesktopWidgets::SyncEditHostRect(const Widget& w) const
{
    if (!editHost_ || !w.surface)
        return;
    const RECT r = w.surface->Rect();
    SetWindowPos(editHost_, nullptr, r.left, r.top, std::max(1L, r.right - r.left), std::max(1L, r.bottom - r.top),
                 SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER);
}

void DesktopWidgets::EndAnyEdit(const Widget* except)
{
    for (auto& wp : widgets_) {
        if (wp.get() != except && wp->content.editing)
            EndEdit(*wp);
    }
    if (editingWidget_ && editingWidget_ != except && Has(editingWidget_))
        EndEdit(*editingWidget_);
    if (!except)
        editingWidget_ = nullptr;
}

void DesktopWidgets::StartEdit(Widget& w, int item)
{
    EndAnyEdit(&w);
    WidgetContent& c = w.content;
    if (c.editing && c.item != item) {
        // Another reminder: an empty one being left goes, which may move this one up.
        if (w.kind == WidgetKind::Reminders && c.item >= 0 && c.item < item && c.items[size_t(c.item)].text.empty())
            --item;
        EndEdit(w);
    }
    if (w.kind == WidgetKind::Reminders && (item < 0 || item >= int(c.items.size())))
        return;
    if (!w.surface || !EnsureEditHost())
        return;
    c.editing = true;
    c.item = item;
    c.caret = w.kind == WidgetKind::Notes ? c.text.size() : c.items[size_t(item)].text.size();
    c.anchor = kNoSelection;
    c.place.reset();
    c.caretOn = true;
    if (w.kind == WidgetKind::Reminders) {
        float view = WidgetHeight(w.size) - kReminderTop - kReminderBottom;
        float top = float(item) * kReminderRow;
        c.scroll = std::clamp(c.scroll, std::max(0.f, top + kReminderRow - view), top);
    }
    editingWidget_ = &w;
    SetTimer(host_, kCaretTimer, kCaretMs, nullptr);
    const HWND fg = GetForegroundWindow();
    if (fg && fg != editHost_ && !IsOurs(fg))
        prevForeground_ = fg;
    const RECT card = w.surface->Rect();
    SetWindowPos(editHost_, HWND_TOP, card.left, card.top, std::max(1L, card.right - card.left), std::max(1L, card.bottom - card.top),
                 SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_SHOWWINDOW);
    if (GetForegroundWindow() != editHost_) {
        ForegroundAttach attach(fg);
        if (!SetForegroundWindow(editHost_))
            SwitchToThisWindow(editHost_, TRUE);
    }
    SetFocus(editHost_);
    w.surface->Invalidate();
}

void DesktopWidgets::EndEdit(Widget& w, bool restoreForeground)
{
    WidgetContent& c = w.content;
    if (!c.editing) {
        if (editingWidget_ == &w)
            editingWidget_ = nullptr;
        return;
    }
    c.editing = false;
    if (w.kind == WidgetKind::Reminders && c.item >= 0 && c.item < int(c.items.size()) && c.items[size_t(c.item)].text.empty())
        c.items.erase(c.items.begin() + c.item); // nothing was typed
    c.item = -1;
    if (editingWidget_ == &w)
        editingWidget_ = nullptr;
    KillTimer(host_, kSaveTimer);
    Save();
    if (w.surface)
        w.surface->Invalidate();
    const bool wasFg = restoreForeground && editHost_ && GetForegroundWindow() == editHost_;
    if (editHost_ && IsWindow(editHost_))
        ShowWindow(editHost_, SW_HIDE);
    if (wasFg) {
        HWND back = prevForeground_;
        if (!back || !IsWindow(back) || !IsWindowVisible(back) || IsOurs(back))
            back = FindWindowW(L"Progman", nullptr);
        if (back && IsWindow(back))
            SetForegroundWindow(back);
    }
    prevForeground_ = nullptr;
    PostMessageW(host_, WM_WIDGET_RESTACK, 0, 0); // back under the windows
}

void DesktopWidgets::Insert(Widget& w, const std::wstring& s)
{
    WidgetContent& c = w.content;
    std::wstring& text = w.kind == WidgetKind::Notes ? c.text : c.items[size_t(c.item)].text;
    const size_t limit = w.kind == WidgetKind::Notes ? kMaxNoteText : kMaxReminderText;
    std::wstring add = s;
    if (w.kind == WidgetKind::Reminders) // one line
        std::ranges::replace_if(add, [](wchar_t ch) { return ch == L'\r' || ch == L'\n'; }, L' ');
    else
        std::erase(add, L'\r');
    EraseSelection(w); // typed or pasted text takes the selection's place
    add = ClampText(std::move(add), text.size() < limit ? limit - text.size() : 0);
    c.caret = std::min(c.caret, text.size());
    text.insert(c.caret, add);
    c.caret += add.size();
}

bool DesktopWidgets::HandleKeyDown(Widget& w, std::wstring& text, WPARAM wp, bool& changed)
{
    WidgetContent& c = w.content;
    size_t& at = c.caret;
    if (w.kind == WidgetKind::Notes && (wp == VK_LEFT || wp == VK_RIGHT || wp == VK_HOME || wp == VK_END)) {
        const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        if (shift && c.anchor == kNoSelection)
            c.anchor = at; // Shift: the caret moves, the selection's start stays
        else if (!shift && c.anchor != kNoSelection && c.anchor != at && (wp == VK_LEFT || wp == VK_RIGHT)) {
            at = wp == VK_LEFT ? std::min(c.anchor, at) : std::max(c.anchor, at); // the selection collapses to that end
            c.anchor = kNoSelection;
            return true;
        } else if (!shift)
            c.anchor = kNoSelection;
    }
    if (wp == VK_DELETE && EraseSelection(w)) {
        changed = true;
        return true;
    }
    switch (wp) {
    case VK_LEFT: at = StepBack(text, at); return true;
    case VK_RIGHT: at = StepAhead(text, at); return true;
    case VK_HOME: {
        size_t nl = at ? text.rfind(L'\n', at - 1) : std::wstring::npos;
        at = nl == std::wstring::npos ? 0 : nl + 1;
        return true;
    }
    case VK_END: {
        size_t nl = text.find(L'\n', at);
        at = nl == std::wstring::npos ? text.size() : nl;
        return true;
    }
    case VK_DELETE:
        if (at < text.size()) {
            text.erase(at, StepAhead(text, at) - at);
            changed = true;
        }
        return true;
    default: return false; // WM_CHAR follows for the rest
    }
}

void DesktopWidgets::PlaceCaret(Widget& w, bool extend)
{
    POINT p;
    GetCursorPos(&p);
    const POINT c = w.surface->ScreenToContent(p);
    const float s = w.surface->Scale();
    w.content.place = D2D1::Point2F(float(c.x) / s, float(c.y) / s);
    w.content.placeExtends = extend;
    w.content.caretOn = true;
    w.surface->Invalidate();
}

bool DesktopWidgets::EraseSelection(Widget& w)
{
    WidgetContent& c = w.content;
    const size_t anchor = std::exchange(c.anchor, kNoSelection);
    if (w.kind != WidgetKind::Notes || anchor == kNoSelection || anchor == c.caret)
        return false;
    const size_t from = std::min({anchor, c.caret, c.text.size()}), to = std::min(std::max(anchor, c.caret), c.text.size());
    c.text.erase(from, to - from);
    c.caret = from;
    return to > from;
}

bool DesktopWidgets::CopySelection(Widget& w) const
{
    const WidgetContent& c = w.content;
    if (w.kind != WidgetKind::Notes || c.anchor == kNoSelection || c.anchor == c.caret)
        return false;
    const size_t from = std::min({c.anchor, c.caret, c.text.size()}), to = std::min(std::max(c.anchor, c.caret), c.text.size());
    std::wstring copy = c.text.substr(from, to - from);
    // The clipboard's text keeps Windows' line breaks.
    for (size_t i = copy.find(L'\n'); i != std::wstring::npos; i = copy.find(L'\n', i + 2))
        copy.insert(i, 1, L'\r');
    if (!OpenClipboard(w.surface->Hwnd()))
        return false;
    bool ok = false;
    EmptyClipboard();
    if (HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, (copy.size() + 1) * sizeof(wchar_t))) {
        if (auto* dst = static_cast<wchar_t*>(GlobalLock(mem))) {
            std::memcpy(dst, copy.c_str(), (copy.size() + 1) * sizeof(wchar_t));
            GlobalUnlock(mem);
            ok = SetClipboardData(CF_UNICODETEXT, mem) != nullptr;
        }
        if (!ok)
            GlobalFree(mem);
    }
    CloseClipboard();
    return ok;
}

bool DesktopWidgets::PasteClipboard(Widget& w)
{
    bool changed = false;
    if (!OpenClipboard(w.surface->Hwnd()))
        return false;
    if (HANDLE data = GetClipboardData(CF_UNICODETEXT)) {
        if (const auto* p = static_cast<const wchar_t*>(GlobalLock(data))) {
            Insert(w, p);
            GlobalUnlock(data);
            changed = true;
        }
    }
    CloseClipboard();
    return changed;
}

bool DesktopWidgets::HandleEnter(Widget& w, std::wstring& text, bool& changed)
{
    if (w.kind == WidgetKind::Notes) {
        Insert(w, L"\n");
        changed = true;
        return true;
    }
    if (text.empty()) {
        EndEdit(w);
        return false;
    }
    // The next reminder, right below.
    WidgetContent& c = w.content;
    int next = c.item + 1;
    c.items.insert(c.items.begin() + next, Reminder{});
    c.editing = false; // the one typed stays as it is
    SaveSoon();
    StartEdit(w, next);
    return false;
}

bool DesktopWidgets::HandleKeyChar(Widget& w, std::wstring& text, wchar_t ch, bool& changed)
{
    size_t& at = w.content.caret;
    if (ch == 27) { // Esc
        EndEdit(w);
        return false;
    }
    if (ch == L'\r')
        return HandleEnter(w, text, changed);
    if (w.kind == WidgetKind::Notes && ch == 1) { // Ctrl+A
        w.content.anchor = 0;
        at = text.size();
        return true;
    }
    if (ch == 3 || ch == 24) { // Ctrl+C, Ctrl+X
        if (CopySelection(w) && ch == 24)
            changed = EraseSelection(w);
        return true;
    }
    if (ch == 8 && EraseSelection(w)) { // Backspace over a selection
        changed = true;
        return true;
    }
    if (ch == 8) { // Backspace
        if (at) {
            size_t from = StepBack(text, at);
            text.erase(from, at - from);
            at = from;
            changed = true;
        }
        return true;
    }
    if (ch == 22) { // Ctrl+V
        changed = PasteClipboard(w);
        return true;
    }
    if (ch >= 0x20 || ch == L'\t') {
        Insert(w, std::wstring(1, ch));
        changed = true;
        return true;
    }
    return false; // other control keys
}

bool DesktopWidgets::Key(Widget& w, UINT m, WPARAM wp)
{
    WidgetContent& c = w.content;
    if (w.kind == WidgetKind::Reminders && (c.item < 0 || c.item >= int(c.items.size())))
        return false;
    std::wstring& text = w.kind == WidgetKind::Notes ? c.text : c.items[size_t(c.item)].text;
    c.caret = std::min(c.caret, text.size());
    bool changed = false;
    if (m == WM_KEYDOWN) {
        if (!HandleKeyDown(w, text, wp, changed))
            return false;
    } else if (!HandleKeyChar(w, text, wchar_t(wp), changed)) {
        return true;
    }
    if (changed)
        SaveSoon();
    c.caretOn = true;
    SetTimer(host_, kCaretTimer, kCaretMs, nullptr); // the caret stays lit while typing
    w.surface->Invalidate();
    return true;
}

// The input method's composition and candidates next to the caret.
void DesktopWidgets::PlaceImeWindow(Widget& w)
{
    auto caret = std::ranges::find_if(w.hits, [](const WidgetHit& h) { return h.id == L"caret"; });
    if (caret == w.hits.end() || !w.surface || !editHost_ || editingWidget_ != &w)
        return;
    SyncEditHostRect(w);
    const float s = w.surface->Scale();
    POINT p = w.surface->ContentToScreen(POINT{LONG(std::lround(caret->rect.left * s)), LONG(std::lround(caret->rect.top * s))});
    ScreenToClient(editHost_, &p);
    HIMC imc = ImmGetContext(editHost_);
    if (!imc)
        return;
    COMPOSITIONFORM cf{CFS_POINT, p, {}};
    ImmSetCompositionWindow(imc, &cf);
    CANDIDATEFORM cand{0, CFS_CANDIDATEPOS, POINT{p.x, p.y + LONG(std::lround((caret->rect.bottom - caret->rect.top) * s)) + 4}, {}};
    ImmSetCandidateWindow(imc, &cand);
    ImmReleaseContext(editHost_, imc);
}

// A world clock's cities: which one to change, then the city in its place (both in menus at `at`).
void DesktopWidgets::PickCity(Widget& w, POINT at)
{
    if (!menu)
        return;
    const std::vector<std::wstring> cities = WidgetCities(w.kind, w.content.cities);
    std::vector<MenuEntry> slots{{Tr(L"Change which city"), 0, false, false, true}};
    for (size_t i = 0; i < cities.size(); ++i)
        slots.push_back({Tr(cities[i].c_str()), int(i) + 1});
    Widget* target = &w;
    menu->Open(std::move(slots), at, MenuPlace::Below, [this, target, at, cities](int slot) {
        if (slot <= 0 || !Has(target))
            return;
        std::vector<MenuEntry> list{{TrFormat(L"Change “%s” to", Tr(cities[size_t(slot - 1)].c_str())), 0, false, false, true}};
        const auto& all = WorldCities();
        for (size_t i = 0; i < all.size(); ++i)
            list.push_back({Tr(all[i].name), int(i) + 1, cities[size_t(slot - 1)] == all[i].name});
        menu->Open(std::move(list), at, MenuPlace::Below, [this, target, slot, cities](int pick) {
            if (pick <= 0 || !Has(target))
                return;
            Widget& wd = *target;
            std::vector<std::wstring> chosen = cities;
            chosen[size_t(slot - 1)] = WorldCities()[size_t(pick - 1)].name;
            wd.content.cities = std::move(chosen);
            Save();
            wd.surface->Invalidate();
            Log(L"widgets: a world clock shows %s", wd.content.cities[size_t(slot - 1)].c_str());
        });
    });
}

// What a kind adds to the menu: the photos' folder, the cities, the organizers', the reminders'.
void DesktopWidgets::KindMenu(Widget& w, std::vector<MenuEntry>& entries, std::wstring& unpin) const
{
    constexpr int kFolder = 5, kNextPhoto = 6, kClearDone = 7, kCities = 9; // Menu's
    if (w.kind == WidgetKind::Photos) {
        entries.push_back({Tr(L"Choose a photo folder…"), kFolder});
        entries.push_back({Tr(L"Next photo"), kNextPhoto});
        entries.push_back({});
    }
    if (HasWorldClocks(w.kind, w.size)) {
        entries.push_back({Tr(L"Choose city…"), kCities});
        entries.push_back({});
    }
    ShelfMenu(w, entries, unpin);
    if (w.kind == WidgetKind::Reminders) {
        bool anyDone = std::ranges::any_of(w.content.items, [](const Reminder& r) { return r.done; });
        entries.push_back({Tr(L"Clear completed"), kClearDone, false, !anyDone});
        entries.push_back({});
    }
}

void DesktopWidgets::Menu(Widget& w)
{
    if (!menu)
        return;
    constexpr int kSmall = 1, kMedium = 2, kLarge = 3, kRemove = 4, kFolder = 5, kNextPhoto = 6, kClearDone = 7, kAdd = 8, kCities = 9;
    constexpr int kCut = 10, kCopy = 11, kPaste = 12, kSelectAll = 13, kEdit = 14;
    std::vector<MenuEntry> entries;
    // The note being typed: its text's commands first. The menu takes the focus (and ends the typing),
    // so the caret and selection are kept for the command.
    const bool typing = w.kind == WidgetKind::Notes && w.content.editing;
    const size_t caret = w.content.caret, anchor = w.content.anchor;
    EndAnyEdit();
    if (typing) {
        const bool selected = anchor != kNoSelection && anchor != caret;
        entries.push_back({Tr(L"Cut"), kCut, false, !selected});
        entries.push_back({Tr(L"Copy"), kCopy, false, !selected});
        entries.push_back({Tr(L"Paste"), kPaste, false, !IsClipboardFormatAvailable(CF_UNICODETEXT)});
        entries.push_back({Tr(L"Select all"), kSelectAll, false, w.content.text.empty()});
        entries.push_back({});
    }
    auto size = [&](int id, WidgetSize s, const wchar_t* label) { entries.push_back({label, id, w.size == s, !WidgetSupports(w.kind, s)}); };
    size(kSmall, WidgetSize::Small, Tr(L"Small"));
    size(kMedium, WidgetSize::Medium, Tr(L"Medium"));
    size(kLarge, WidgetSize::Large, Tr(L"Large"));
    entries.push_back({});
    std::wstring unpin; // the added item under the pointer, for “remove from the box”
    KindMenu(w, entries, unpin);
    entries.push_back({Tr(L"Edit Widget…"), kEdit});
    entries.push_back({Tr(L"Remove widget"), kRemove});
    entries.push_back({Tr(L"Add Widgets…"), kAdd});
    POINT p;
    GetCursorPos(&p);
    Widget* target = &w;
    menu->Open(std::move(entries), p, MenuPlace::Below, [this, target, p, caret, anchor, unpin](int cmd) {
        if (!Has(target))
            return; // gone while the menu was open
        Widget& wd = *target;
        if (cmd >= kCut && cmd <= kSelectAll) {
            StartEdit(wd, -1);
            WidgetContent& c = wd.content;
            c.caret = std::min(caret, c.text.size());
            c.anchor = anchor == kNoSelection ? kNoSelection : std::min(anchor, c.text.size());
            if (cmd == kSelectAll) {
                c.anchor = 0;
                c.caret = c.text.size();
            } else if (cmd == kPaste) {
                if (PasteClipboard(wd))
                    SaveSoon();
            } else if (CopySelection(wd) && cmd == kCut && EraseSelection(wd)) {
                SaveSoon();
            }
            wd.surface->Invalidate();
            return;
        }
        if (ShelfCommand(wd, cmd, unpin))
            return;
        switch (cmd) {
        case kSmall:
        case kMedium:
        case kLarge: Resize(wd, cmd == kSmall ? WidgetSize::Small : cmd == kMedium ? WidgetSize::Medium : WidgetSize::Large); break;
        case kFolder: PickFolder(wd); break;
        case kAdd:
        case kEdit:
            if (onWidgetSettings)
                onWidgetSettings(wd.content.id, cmd == kAdd);
            break;
        case kCities: PickCity(wd, p); break;
        case kNextPhoto: LoadPhoto(wd, true); break;
        case kClearDone:
            EndEdit(wd);
            std::erase_if(wd.content.items, [](const Reminder& r) { return r.done; });
            Save();
            wd.surface->Invalidate();
            break;
        case kRemove: Remove(wd); break; // wd is gone
        default: break;
        }
    });
}

// ---- the organizers' own items ----

namespace {

constexpr int kShelfAdd = 40, kShelfNames = 41, kShelfUnpin = 42;
constexpr std::wstring_view kAppsFolder = L"shell:AppsFolder\\";

// A catalog app as a pin (its shortcut, or its place in AppsFolder), and back to the catalog's id.
std::wstring PinPath(const CatalogApp& app) { return app.id.size() > 2 && app.id[1] == L':' ? app.id : std::wstring(kAppsFolder) + app.id; }
std::wstring PinAppId(const std::wstring& path) { return path.starts_with(kAppsFolder) ? path.substr(kAppsFolder.size()) : path; }

} // namespace

void DesktopWidgets::ShelfMenu(Widget& w, std::vector<MenuEntry>& entries, std::wstring& unpin) const
{
    if (w.kind != WidgetKind::DeskApps && w.kind != WidgetKind::DeskFiles)
        return;
    entries.push_back({Tr(w.kind == WidgetKind::DeskApps ? L"Add apps\u2026" : L"Add files\u2026"), kShelfAdd});
    // The small apps' box has no room for names: they show under the pointer only.
    const bool compact = w.kind == WidgetKind::DeskApps && w.size == WidgetSize::Small; // not `small`: rpcndr.h defines it
    entries.push_back({Tr(L"Show names"), kShelfNames, !compact && !w.content.hideNames, compact});
    POINT at;
    GetCursorPos(&at);
    const POINT c = w.surface->ScreenToContent(at);
    const float s = w.surface->Scale(), x = float(c.x) / s, y = float(c.y) / s;
    for (const WidgetHit& h : w.hits)
        if (h.id.starts_with(L"shelf:") && x >= h.rect.left && x < h.rect.right && y >= h.rect.top && y < h.rect.bottom) {
            unpin = h.id.substr(6);
            entries.push_back({Tr(L"Remove from this box"), kShelfUnpin});
            break;
        }
    entries.push_back({});
}

bool DesktopWidgets::ShelfCommand(Widget& w, int cmd, const std::wstring& unpin)
{
    switch (cmd) {
    case kShelfAdd: AddToShelf(w); return true;
    case kShelfNames:
        w.content.hideNames = !w.content.hideNames;
        w.content.scroll = 0;
        break;
    case kShelfUnpin: {
        const bool isDesktop =
            world_.shelf && std::ranges::any_of(*world_.shelf, [&](const ShelfItem& it) { return !it.pinned && ShelfPathEqual(it.path, unpin); });
        ShelfRemoveItem(w.content, unpin, isDesktop, kMaxShelfPins);
        break;
    }
    default: return false;
    }
    Save();
    UpdateSources();
    w.surface->Invalidate();
    return true;
}

void DesktopWidgets::AddToShelf(Widget& w)
{
    if (w.kind == WidgetKind::DeskFiles) {
        PickShelfFiles(w);
        return;
    }
    if (w.kind != WidgetKind::DeskApps || !onPickApps)
        return;
    // Launchpad picks, as for the menu bar's apps: those already in the box ticked, the box becomes what is ticked.
    std::vector<std::wstring> chosen;
    chosen.reserve(w.content.pins.size());
    for (const ShelfPin& pin : w.content.pins)
        chosen.push_back(PinAppId(pin.path));
    Widget* target = &w;
    onPickApps(chosen, [this, target](const std::vector<CatalogApp>& picked) {
        if (!Has(target))
            return;
        target->content.pins.clear();
        for (const CatalogApp& app : picked) {
            const std::wstring p = PinPath(app);
            std::erase_if(target->content.hidden, [&](const std::wstring& h) { return ShelfPathEqual(h, p); });
            if (target->content.pins.size() < kMaxShelfPins)
                target->content.pins.push_back({p, app.name});
        }
        Save();
        UpdateSources();
        target->surface->Invalidate();
        Log(L"widgets: %zu apps in a box", target->content.pins.size());
    });
}

void DesktopWidgets::PickShelfFiles(Widget& w)
{
    winrt::com_ptr<IFileOpenDialog> dialog;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(dialog.put()))))
        return;
    FILEOPENDIALOGOPTIONS o = 0;
    dialog->GetOptions(&o);
    dialog->SetOptions(o | FOS_ALLOWMULTISELECT | FOS_FORCEFILESYSTEM);
    dialog->SetTitle(Tr(L"Add files to the box"));
    Widget* wp = &w;
    winrt::com_ptr<IShellItemArray> items;
    if (FAILED(dialog->Show(host_)) || FAILED(dialog->GetResults(items.put())) || !Has(wp)) // the dialog ran its own message loop
        return;
    DWORD n = 0;
    items->GetCount(&n);
    std::vector<std::wstring> pickedPaths;
    pickedPaths.reserve(n);
    for (DWORD i = 0; i < n; ++i) {
        winrt::com_ptr<IShellItem> item;
        PWSTR path = nullptr;
        if (FAILED(items->GetItemAt(i, item.put())) || FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)))
            continue;
        pickedPaths.emplace_back(path);
        CoTaskMemFree(path);
    }
    if (ShelfAddPaths(WidgetKind::DeskFiles, wp->content, pickedPaths, kMaxShelfPins)) {
        wp->content.scroll = 0;
        Save();
        UpdateSources();
        wp->surface->Invalidate();
    }
}

} // namespace atrium

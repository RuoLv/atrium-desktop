#include "bar.h"
#include "bar_edge.h"
#include "bar_stacking.h"
#include "shell/displays.h"
#include "ui/menu_bar.h"

#include <gtest/gtest.h>

using namespace atrium;

namespace {
const RECT kScreen{-1920, 0, 0, 1080}; // a display left of the primary one

bool Same(const RECT& a, const RECT& b) { return EqualRect(&a, &b) != FALSE; }

// A 400 x 64 bar centred along the edge, its outer side on the edge.
RECT Strip(const EdgeFrame& f) { return f.ToArea(RECT{LONG(f.Along() / 2) - 200, LONG(f.Across()) - 64, LONG(f.Along() / 2) + 200, LONG(f.Across())}); }

RECT GlassBand(BarEdge edge, const RECT& win, int winW, int insetTop, int barH)
{
    return EdgeFrame{edge, win}.ToArea(RECT{0, insetTop, winW, insetTop + barH});
}

RECT ShortenEdge(RECT r, BarEdge edge, int by)
{
    switch (edge) {
    case BarEdge::Bottom: r.bottom -= by; break;
    case BarEdge::Top: r.top += by; break;
    case BarEdge::Left: r.left += by; break;
    case BarEdge::Right: r.right -= by; break;
    }
    return r;
}

LONG OuterEdge(const RECT& r, BarEdge edge)
{
    switch (edge) {
    case BarEdge::Bottom: return r.bottom;
    case BarEdge::Top: return r.top;
    case BarEdge::Left: return r.left;
    case BarEdge::Right: return r.right;
    }
    return 0;
}

TEST(BarEdgeTest, Placement)
{
    EXPECT_TRUE(Same(Strip({BarEdge::Bottom, kScreen}), {-1160, 1016, -760, 1080})) << "bottom: the strip sits on the bottom edge";
    EXPECT_TRUE(Same(Strip({BarEdge::Top, kScreen}), {-1160, 0, -760, 64})) << "top: the strip sits on the top edge";
    EXPECT_TRUE(Same(Strip({BarEdge::Left, kScreen}), {-1920, 340, -1856, 740})) << "left: the strip runs down the left edge";
    EXPECT_TRUE(Same(Strip({BarEdge::Right, kScreen}), {-64, 340, 0, 740})) << "right: the strip runs down the right edge";
}

TEST(BarEdgeTest, RoundTrip)
{
    for (BarEdge edge : {BarEdge::Bottom, BarEdge::Top, BarEdge::Left, BarEdge::Right}) {
        const EdgeFrame f{edge, kScreen};
        const POINT p{-700, 333};
        const POINT back = f.ToArea(f.FromArea(p));
        EXPECT_EQ(back.x, p.x) << "a point comes back to where it was";
        EXPECT_EQ(back.y, p.y) << "a point comes back to where it was";
        const RECT r{-1500, 100, -1400, 180};
        EXPECT_TRUE(Same(f.ToArea(f.FromArea(r)), r)) << "a rect comes back to where it was";
    }
}

TEST(BarEdgeTest, Axes)
{
    // u grows left to right on horizontal edges and top to bottom on vertical ones; v grows toward the edge.
    const EdgeFrame left{BarEdge::Left, kScreen}, top{BarEdge::Top, kScreen};
    EXPECT_EQ(left.Along(), 1080) << "a side edge runs along the screen's height";
    EXPECT_EQ(left.Across(), 1920) << "a side edge runs along the screen's height";
    EXPECT_EQ(left.FromArea(POINT{-1920, 10}).x, 10) << "left: the edge is the far end of v";
    EXPECT_EQ(left.FromArea(POINT{-1920, 10}).y, 1920) << "left: the edge is the far end of v";
    EXPECT_EQ(top.FromArea(POINT{-1910, 0}).y, 1080) << "top: the edge is the far end of v";
    EXPECT_EQ(ParseBarEdge(L"right"), BarEdge::Right) << "setting names map to edges";
    EXPECT_EQ(ParseBarEdge(L""), BarEdge::Bottom) << "setting names map to edges";
}

TEST(BarEdgeTest, EdgeOf)
{
    // The primary display, whatever its size: each strip is told by its shape and side.
    MONITORINFO mi{sizeof(mi)};
    GetMonitorInfoW(MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY), &mi);
    for (BarEdge edge : {BarEdge::Bottom, BarEdge::Top, BarEdge::Left, BarEdge::Right})
        EXPECT_EQ(EdgeOf(Strip({edge, mi.rcMonitor})), edge) << "a strip's edge is read back from its rect";
}

TEST(BarEdgeTest, BarWindowPlacementHiddenTaskbarSecondaryDisplay)
{
    const int winW = 600, barH = 60, insetTop = 18, inset = 14, winH = barH + insetTop + inset;

    // #141: secondary display at positive or negative coordinates, hidden taskbar, stale work-area deduction.
    for (const RECT& mon : {RECT{1920, 0, 3840, 1080}, RECT{-1920, -200, 0, 880}}) {
        for (int shortBy : {48, 60, 72, barH}) {
            RECT work = ShortenEdge(mon, BarEdge::Bottom, shortBy);
            work.left += 80; // other axis keeps using work area
            const RECT win = PlaceBarWindow({BarEdge::Bottom, mon, work, winW, winH, barH, 0, insetTop, true, 0});
            const RECT glass = GlassBand(BarEdge::Bottom, win, winW, insetTop, barH);
            EXPECT_EQ(glass.bottom, mon.bottom) << "#141: hidden taskbar anchors glass to monitor bottom";
            EXPECT_EQ(win.left + win.right, work.left + work.right) << "other axis stays centred in work area";
        }
    }
}

TEST(BarEdgeTest, BarWindowPlacementCoexistingWithTaskbar)
{
    const int winW = 600, barH = 60, insetTop = 18, inset = 14, winH = barH + insetTop + inset;

    // Coexisting with a visible system taskbar: work area + own reserve, clamped to monitor.
    const RECT primary{0, 0, 1920, 1080};
    {
        const RECT work{0, 0, 1920, 1080 - 48 - barH};
        const RECT win = PlaceBarWindow({BarEdge::Bottom, primary, work, winW, winH, barH, 0, insetTop, false, barH});
        const RECT glass = GlassBand(BarEdge::Bottom, win, winW, insetTop, barH);
        EXPECT_EQ(glass.bottom, 1080 - 48) << "coexisting: glass sits above the 48 px system taskbar";
    }
    for (BarEdge edge : {BarEdge::Bottom, BarEdge::Top, BarEdge::Left, BarEdge::Right}) {
        const RECT win = PlaceBarWindow({edge, primary, primary, winW, winH, barH, 0, insetTop, false, barH});
        const RECT glass = GlassBand(edge, win, winW, insetTop, barH);
        EXPECT_EQ(OuterEdge(glass, edge), OuterEdge(primary, edge)) << "coexisting: own reserve is clamped inside monitor";
    }
}

TEST(BarEdgeTest, BarWindowPlacementMargins)
{
    const int winW = 600, barH = 60, insetTop = 18, inset = 14;

    for (int margin : {0, 10, 14, 45}) {
        const int winH = BarWindowHeight(barH, insetTop, inset, margin);
        for (BarEdge edge : {BarEdge::Bottom, BarEdge::Top, BarEdge::Left, BarEdge::Right}) {
            const RECT work = ShortenEdge(kScreen, edge, 48);
            const RECT win = PlaceBarWindow({edge, kScreen, work, winW, winH, barH, margin, insetTop, true, 0});
            const RECT glass = GlassBand(edge, win, winW, insetTop, barH);
            const LONG sign = (edge == BarEdge::Top || edge == BarEdge::Left) ? 1 : -1;
            EXPECT_EQ(OuterEdge(glass, edge), OuterEdge(kScreen, edge) + sign * margin) << "four edges: glass sits margin px from monitor edge";
            EXPECT_EQ(OuterEdge(win, edge), OuterEdge(kScreen, edge) - sign * std::max(0, inset - margin))
                << "#416: the slide must reach the screen edge while preserving shadow space";
            const RECT besideTaskbar = PlaceBarWindow({edge, kScreen, work, winW, winH, barH, margin, insetTop, false, 0});
            EXPECT_EQ(OuterEdge(besideTaskbar, edge), OuterEdge(work, edge) - sign * std::max(0, inset - margin));
        }
    }
}

TEST(BarEdgeTest, TopmostCoverPolicyIgnoresMenusAndOverlays)
{
    EXPECT_TRUE(ShouldIgnoreTopmostCover(L"#32768", 0, 0, false, false)) << "native menu class is ignored";
    EXPECT_TRUE(ShouldIgnoreTopmostCover(L"tooltips_class32", 0, 0, false, false)) << "tooltip class is ignored";
    EXPECT_TRUE(ShouldIgnoreTopmostCover(L"CustomOverlay", 0, WS_EX_TRANSPARENT | WS_EX_LAYERED, false, false)) << "click-through overlay is ignored";

    // Foreign menu-shaped popups (including single-bit border/dlgframe, since WS_CAPTION is two bits).
    EXPECT_TRUE(ShouldIgnoreTopmostCover(L"Qt5QWindowPopupDropShadowSaveBits", WS_POPUP | WS_BORDER, WS_EX_TOOLWINDOW, false, false))
        << "toolwindow popup with 1px border is ignored";
    EXPECT_TRUE(ShouldIgnoreTopmostCover(L"WpsSyncPopup", WS_POPUP | WS_DLGFRAME, WS_EX_NOACTIVATE, false, false))
        << "noactivate popup with dlgframe is ignored";
    EXPECT_TRUE(ShouldIgnoreTopmostCover(L"Chrome_WidgetWin_1", WS_POPUP, 0, true, false)) << "foreground popup menu is ignored";
    EXPECT_TRUE(ShouldIgnoreTopmostCover(L"CustomTrayMenu", WS_POPUP, 0, false, true)) << "popup whose owner is foreground is ignored";

    // #359: tray menus that are not WS_POPUP (styles as read off WeChat 4.x and QQ NT).
    EXPECT_TRUE(ShouldIgnoreTopmostCover(L"Qt51514QWindowPopupSaveBits", WS_CLIPSIBLINGS | WS_CLIPCHILDREN, WS_EX_TOOLWINDOW | WS_EX_LAYERED, false, false))
        << "bare overlapped tool window (Qt) is ignored";
    EXPECT_TRUE(ShouldIgnoreTopmostCover(L"Chrome_WidgetWin_1", WS_CLIPSIBLINGS | WS_CAPTION | WS_MINIMIZEBOX, WS_EX_WINDOWEDGE, true, false))
        << "foreground caption-bit window without a system menu (Electron) is ignored";
}

TEST(BarEdgeTest, ExplorerSubmenuOnlyDisplacesTheBarWhileOverlapping)
{
    // A parent menu can fit above the bar while its New submenu extends into it.
    WNDCLASSW cls{};
    cls.hInstance = GetModuleHandleW(nullptr);
    cls.lpfnWndProc = DefWindowProcW;
    cls.lpszClassName = L"CabinetWClass";
    ASSERT_NE(RegisterClassW(&cls), 0);
    cls.lpszClassName = L"Microsoft.UI.Content.PopupWindowSiteBridge";
    ASSERT_NE(RegisterClassW(&cls), 0);
    HWND folder = CreateWindowExW(WS_EX_TOOLWINDOW, L"CabinetWClass", L"", WS_POPUP, -8000, 0, 640, 480, nullptr, nullptr, cls.hInstance, nullptr);
    const auto popup = [&](int x, int y) {
        return CreateWindowExW(WS_EX_NOACTIVATE, cls.lpszClassName, L"", WS_POPUP | WS_VISIBLE, x, y, 180, 200, folder, nullptr, cls.hInstance, nullptr);
    };
    HWND menu = popup(-8000, 200);
    HWND submenu = popup(-7820, 260);
    const RECT bar{-8000, 430, -7360, 480};
    ExplorerFlyouts flyouts;
    EXPECT_FALSE(flyouts.Show(menu, nullptr));
    EXPECT_TRUE(flyouts.Show(menu, folder));
    EXPECT_FALSE(flyouts.Overlaps(bar));
    EXPECT_TRUE(flyouts.Show(submenu, folder));
    EXPECT_TRUE(flyouts.Overlaps(bar));
    EXPECT_FALSE(flyouts.Overlaps({0, 430, 640, 480}));
    EXPECT_FALSE(flyouts.Show(submenu, folder));
    SetWindowPos(submenu, nullptr, -7820, 100, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    EXPECT_TRUE(flyouts.Move(submenu));
    EXPECT_FALSE(flyouts.Overlaps(bar));
    SetWindowPos(submenu, nullptr, -7820, 260, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    EXPECT_TRUE(flyouts.Move(submenu));
    EXPECT_TRUE(flyouts.Overlaps(bar));
    ShowWindow(submenu, SW_HIDE);
    EXPECT_TRUE(flyouts.Hide(submenu));
    EXPECT_FALSE(flyouts.Overlaps(bar));
    EXPECT_TRUE(flyouts.Overlaps({-8000, 300, -7360, 400}));
    EXPECT_TRUE(flyouts.SetForeground(nullptr));
    EXPECT_FALSE(flyouts.Overlaps({-8000, 300, -7360, 400}));
    DestroyWindow(submenu);
    DestroyWindow(menu);
    DestroyWindow(folder);
    UnregisterClassW(cls.lpszClassName, cls.hInstance);
    UnregisterClassW(L"CabinetWClass", cls.hInstance);
}

TEST(BarEdgeTest, TopmostCoverPolicyPreservesNonMenuWindows)
{
    // Non-menu windows must not be ignored.
    EXPECT_FALSE(ShouldIgnoreTopmostCover(L"CustomPopup", WS_POPUP, 0, false, false)) << "background popup without tool/noactivate is not ignored";
    EXPECT_FALSE(ShouldIgnoreTopmostCover(L"CustomDialog", WS_POPUP | WS_CAPTION | WS_SYSMENU, WS_EX_TOOLWINDOW, true, true))
        << "popup with a title bar is not ignored";
    EXPECT_FALSE(ShouldIgnoreTopmostCover(L"FixedApp", WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, 0, true, false)) << "fixed-size app window is not ignored";
    EXPECT_FALSE(ShouldIgnoreTopmostCover(L"BareWindow", WS_CLIPSIBLINGS, 0, false, false)) << "background bare window that may activate is not ignored";
    EXPECT_FALSE(ShouldIgnoreTopmostCover(L"CustomApp", WS_POPUP, WS_EX_APPWINDOW | WS_EX_TOOLWINDOW, true, true)) << "WS_EX_APPWINDOW is not ignored";
    EXPECT_FALSE(ShouldIgnoreTopmostCover(L"OverlappedApp", WS_OVERLAPPEDWINDOW, WS_EX_TOOLWINDOW, true, true)) << "non-popup window is not ignored";
}

TEST(BarEdgeTest, BarReserve)
{
    EXPECT_EQ(BarReservePx(60, 0), 60) << "zero margin reserves only bar height";
    EXPECT_EQ(BarReservePx(60, 10), 80) << "non-zero margin keeps symmetric inner and outer gaps";

    const int winW = 600, barH = 60, margin = 10, insetTop = 18, inset = 14, winH = barH + insetTop + inset;
    const int reserve = BarReservePx(barH, margin);
    for (BarEdge edge : {BarEdge::Bottom, BarEdge::Top, BarEdge::Left, BarEdge::Right}) {
        const RECT work = ShortenEdge(kScreen, edge, reserve);
        const RECT win = PlaceBarWindow({edge, kScreen, work, winW, winH, barH, margin, insetTop, true, 0});
        const RECT glass = GlassBand(edge, win, winW, insetTop, barH);
        const LONG sign = (edge == BarEdge::Top || edge == BarEdge::Left) ? 1 : -1;
        const LONG outerGap = sign * (OuterEdge(glass, edge) - OuterEdge(kScreen, edge));
        const LONG workEdge = OuterEdge(work, edge);
        const BarEdge innerSide = edge == BarEdge::Bottom ? BarEdge::Top :
                                  edge == BarEdge::Top    ? BarEdge::Bottom :
                                  edge == BarEdge::Left   ? BarEdge::Right :
                                                            BarEdge::Left;
        const LONG innerGap = sign * (workEdge - OuterEdge(glass, innerSide));
        EXPECT_EQ(outerGap, margin) << "reserved work area leaves equal margin on outer edge of the bar";
        EXPECT_EQ(innerGap, margin) << "reserved work area leaves equal margin on inner edge of the bar";
    }
}

TEST(BarEdgeTest, DodgeOverlap)
{
    const RECT barZone{660, 1010, 1260, 1080};
    EXPECT_TRUE(WindowOverlapsBar(RECT{700, 500, 1100, 1050}, barZone)) << "window overlapping the bar triggers dodge";
    EXPECT_TRUE(WindowOverlapsBar(RECT{-200, 900, 700, 1060}, barZone)) << "window straddling from another monitor onto the bar triggers dodge";
    EXPECT_FALSE(WindowOverlapsBar(RECT{600, 200, 1400, 1010}, barZone)) << "window ending right at the bar inner edge does not trigger dodge";
    EXPECT_FALSE(WindowOverlapsBar(RECT{100, 500, 660, 1070}, barZone)) << "window ending right at the bar left edge does not trigger dodge";
    EXPECT_FALSE(WindowOverlapsBar(RECT{1260, 500, 1800, 1070}, barZone)) << "window starting right at the bar right edge does not trigger dodge";
    EXPECT_FALSE(WindowOverlapsBar(RECT{100, 100, 600, 800}, barZone)) << "window elsewhere on screen does not trigger dodge";
}

TEST(BarEdgeTest, AutoHideMonitorEdgeStrip)
{
    // #189: full-length summon strip and reveal zone on both negative and positive extended monitors.
    const RECT negMon{-1920, 0, 0, 1080};
    const RECT posMon{1920, -200, 3840, 880};
    EXPECT_TRUE(Same(MonitorEdgeStrip(BarEdge::Bottom, negMon, 2), {-1920, 1078, 0, 1080})) << "#189: bottom strip on negative monitor";
    EXPECT_TRUE(Same(MonitorEdgeStrip(BarEdge::Top, posMon, 2), {1920, -200, 3840, -198})) << "#189: top strip on positive extended monitor";
    EXPECT_TRUE(Same(MonitorEdgeStrip(BarEdge::Left, negMon, 2), {-1920, 0, -1918, 1080})) << "#189: left strip on negative monitor";
    EXPECT_TRUE(Same(MonitorEdgeStrip(BarEdge::Right, posMon, 2), {3838, -200, 3840, 880})) << "#189: right strip on positive extended monitor";
    const RECT zeroStrip = MonitorEdgeStrip(BarEdge::Bottom, negMon, 0);
    const RECT emptyMonStrip = MonitorEdgeStrip(BarEdge::Bottom, RECT{0, 0, 0, 0}, 2);
    EXPECT_TRUE(IsRectEmpty(&zeroStrip)) << "#189: zero thickness produces empty strip";
    EXPECT_TRUE(IsRectEmpty(&emptyMonStrip)) << "#189: empty monitor produces empty strip";
}

TEST(BarEdgeTest, AutoHideSummonZone)
{
    const RECT negMon{-1920, 0, 0, 1080};
    const RECT posMon{1920, -200, 3840, 880};
    for (const RECT& mon : {negMon, posMon}) {
        const LONG midX = (mon.left + mon.right) / 2;
        const LONG midY = (mon.top + mon.bottom) / 2;
        EXPECT_TRUE(InEdgeSummonZone(BarEdge::Bottom, POINT{mon.left + 10, mon.bottom - 1}, mon)) << "#189: bottom summon zone spans full monitor width";
        EXPECT_FALSE(InEdgeSummonZone(BarEdge::Bottom, POINT{midX, mon.bottom - 3}, mon)) << "#189: bottom summon zone stops after strip thickness";
        EXPECT_FALSE(InEdgeSummonZone(BarEdge::Bottom, POINT{midX, mon.bottom}, mon)) << "#189: bottom summon zone excludes past monitor edge";
        EXPECT_TRUE(InEdgeSummonZone(BarEdge::Top, POINT{mon.right - 10, mon.top}, mon)) << "#189: top summon zone";
        EXPECT_TRUE(InEdgeSummonZone(BarEdge::Left, POINT{mon.left + 1, midY}, mon)) << "#189: left summon zone";
        EXPECT_TRUE(InEdgeSummonZone(BarEdge::Right, POINT{mon.right - 2, midY}, mon)) << "#189: right summon zone";
    }
}

TEST(BarEdgeTest, AutoHideRevealZone)
{
    // Reveal zone covers both the full-length summon strip and the bar + outer screen margin.
    const RECT negMon{-1920, 0, 0, 1080};
    const RECT win{-1260, 990, -660, 1070}; // 600x80 window above negMon bottom with 10 px outer margin
    const D2D1_RECT_F bar{20.f, 10.f, 580.f, 70.f};
    EXPECT_TRUE(InEdgeRevealZone(BarEdge::Bottom, POINT{-1800, 1079}, win, negMon, bar)) << "#189: reveal zone accepts far corner inside monitor summon strip";
    EXPECT_TRUE(InEdgeRevealZone(BarEdge::Bottom, POINT{-960, 1074}, win, negMon, bar))
        << "#189: reveal zone accepts outer margin between glass and monitor edge";
    EXPECT_TRUE(InEdgeRevealZone(BarEdge::Bottom, POINT{-960, 1020}, win, negMon, bar)) << "#189: reveal zone accepts glass interior";
    EXPECT_FALSE(InEdgeRevealZone(BarEdge::Bottom, POINT{-960, 989}, win, negMon, bar)) << "#189: reveal zone rejects above bar window top";
    EXPECT_FALSE(InEdgeRevealZone(BarEdge::Bottom, POINT{-1250, 1020}, win, negMon, bar)) << "#189: reveal zone rejects outside bar span";
    EXPECT_FALSE(InEdgeRevealZone(BarEdge::Bottom, POINT{-1500, 1030}, win, negMon, bar)) << "#189: reveal zone rejects beside bar outside summon strip";
}

TEST(BarEdgeTest, TaskbarEdgeAndWorkHold)
{
    // #191: taskbar edge detection and work-area hold.
    const RECT mon{0, 0, 1920, 1080};
    const RECT tbBottom{0, 1032, 1920, 1080};
    const RECT tbTop{0, 0, 1920, 48};
    const RECT tbLeft{0, 0, 64, 1080};
    const RECT tbRight{1856, 0, 1920, 1080};

    EXPECT_EQ(TaskbarEdgeOnMonitor(tbBottom, mon), BarEdge::Bottom) << "#191: detects bottom taskbar";
    EXPECT_EQ(TaskbarEdgeOnMonitor(tbTop, mon), BarEdge::Top) << "#191: detects top taskbar";
    EXPECT_EQ(TaskbarEdgeOnMonitor(tbLeft, mon), BarEdge::Left) << "#191: detects left taskbar";
    EXPECT_EQ(TaskbarEdgeOnMonitor(tbRight, mon), BarEdge::Right) << "#191: detects right taskbar";
    EXPECT_FALSE(TaskbarEdgeOnMonitor(RECT{0, 1078, 1920, 1080}, mon).has_value()) << "#191: auto-hidden thin taskbar returns nullopt";
    EXPECT_FALSE(TaskbarEdgeOnMonitor(mon, mon).has_value()) << "#191: full-monitor rect is not a docked taskbar";

    const RECT workBottom{0, 0, 1920, 1032};
    const RECT workLeft{64, 0, 1920, 1080};
    EXPECT_TRUE(WorkHoldsTaskbarEdge(tbBottom, mon, workBottom)) << "#191: work bottom aligns with taskbar top";
    EXPECT_FALSE(WorkHoldsTaskbarEdge(tbBottom, mon, mon)) << "#191: expanded work area no longer holds taskbar edge";
    EXPECT_TRUE(WorkHoldsTaskbarEdge(tbLeft, mon, workLeft)) << "#191: work left aligns with taskbar right";
}

TEST(BarEdgeTest, TaskbarWorkAreaSyncAndSnapshots)
{
    // #191: expansion/shrink and snapshot sync.
    const RECT mon{0, 0, 1920, 1080};
    const RECT tbBottom{0, 1032, 1920, 1080};
    const RECT workBottom{0, 0, 1920, 1032};
    const RECT workLeft{64, 0, 1920, 1080};

    EXPECT_TRUE(WorkAreaEdgeExpanded(workBottom, mon, mon, BarEdge::Bottom)) << "#191: bottom work area expanded to monitor edge";
    EXPECT_TRUE(WorkAreaEdgeExpanded(RECT{0, 0, 1920, 1000}, RECT{0, 0, 1920, 1032}, mon, BarEdge::Bottom))
        << "#191: bottom work area expanded toward monitor edge";
    EXPECT_FALSE(WorkAreaEdgeExpanded(workBottom, workBottom, mon, BarEdge::Bottom)) << "#191: unchanged restricted bottom work area not expanded";
    EXPECT_TRUE(WorkAreaEdgeExpanded(workLeft, mon, mon, BarEdge::Left)) << "#191: left work area expanded to monitor edge";

    const auto snap = MakeTaskbarSnapshot(reinterpret_cast<HMONITOR>(1), tbBottom, mon, workBottom, true);
    if (!snap.has_value()) {
        FAIL() << "#191: MakeTaskbarSnapshot captures docked bottom taskbar";
        return;
    }
    EXPECT_EQ(snap->edge, BarEdge::Bottom) << "#191: MakeTaskbarSnapshot captures docked bottom taskbar";
    EXPECT_FALSE(MakeTaskbarSnapshot(reinterpret_cast<HMONITOR>(1), tbBottom, mon, mon, true).has_value())
        << "#191: MakeTaskbarSnapshot rejects already-expanded work area when docked edge required";
    EXPECT_FALSE(WorkAreaSnapshotSynced(*snap, workBottom, true)) << "#191: release not synced while work still holds taskbar";
    EXPECT_TRUE(WorkAreaSnapshotSynced(*snap, mon, true)) << "#191: release synced once work expands";
    const auto restoreSnap = MakeTaskbarSnapshot(reinterpret_cast<HMONITOR>(1), tbBottom, mon, mon, false);
    if (!restoreSnap.has_value()) {
        FAIL() << "#191: restore snapshot created";
        return;
    }
    EXPECT_TRUE(WorkAreaSnapshotSynced(*restoreSnap, workBottom, false)) << "#191: restore synced once work shrinks back";
}

TEST(BarEdgeTest, MeetingToolbarOverlap)
{
    const RECT barZone{660, 1010, 1260, 1080};
    EXPECT_TRUE(IsMeetingShareToolbarBounds(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, RECT{760, 1020, 1180, 1068}, barZone, 1.0f))
        << "#210: topmost horizontal meeting share toolbar overlapping bar triggers cover";
    EXPECT_FALSE(IsMeetingShareToolbarBounds(WS_EX_TOOLWINDOW, RECT{760, 1020, 1180, 1068}, barZone, 1.0f))
        << "#210: non-topmost window is not a meeting share toolbar";
    EXPECT_FALSE(IsMeetingShareToolbarBounds(WS_EX_TOPMOST | WS_EX_TRANSPARENT | WS_EX_LAYERED, RECT{760, 1020, 1180, 1068}, barZone, 1.0f))
        << "#210: click-through overlay is ignored";
    EXPECT_FALSE(IsMeetingShareToolbarBounds(WS_EX_TOPMOST, RECT{760, 600, 1180, 1068}, barZone, 1.0f))
        << "#210: tall window is not a floating meeting toolbar";
    EXPECT_FALSE(IsMeetingShareToolbarBounds(WS_EX_TOPMOST, RECT{760, 0, 1180, 48}, barZone, 1.0f))
        << "#210: non-overlapping top toolbar does not trigger bottom bar hide";

    EXPECT_TRUE(IsMeetingShareExeStem(L"feishu") && IsMeetingShareExeStem(L"Feishu") && IsMeetingShareExeStem(L"lark") && IsMeetingShareExeStem(L"wemeetapp") &&
                IsMeetingShareExeStem(L"zoom") && IsMeetingShareExeStem(L"ms-teams"))
        << "#210: known meeting share executables matched";
    EXPECT_FALSE(IsMeetingShareExeStem(L"chrome") || IsMeetingShareExeStem(L"explorer") || IsMeetingShareExeStem(L"weixin"))
        << "#210: unrelated apps are not treated as meeting share toolbars";
}

TEST(BarEdgeTest, ChooseAutoBarRoomWidthHysteresis)
{
    // Initial grow adds one step of headroom, clamped by cap = max(barW, maxW).
    EXPECT_EQ(ChooseAutoBarRoomWidth(0, 600, 1800, 320), 920);
    EXPECT_EQ(ChooseAutoBarRoomWidth(0, 1600, 1800, 320), 1800);

    // Steady within [barW, barW + 2 * step] (inclusive at both boundaries).
    EXPECT_EQ(ChooseAutoBarRoomWidth(920, 920, 1800, 320), 920);
    EXPECT_EQ(ChooseAutoBarRoomWidth(920, 500, 1800, 320), 920);
    EXPECT_EQ(ChooseAutoBarRoomWidth(920, 280, 1800, 320), 920);

    // Expands cleanly when barW exceeds currentRoomW, clamped to maxW.
    EXPECT_EQ(ChooseAutoBarRoomWidth(920, 921, 1800, 320), 1241);
    EXPECT_EQ(ChooseAutoBarRoomWidth(920, 1600, 1800, 320), 1800);

    // Shrinks cleanly once excess room exceeds 2 * step.
    EXPECT_EQ(ChooseAutoBarRoomWidth(920, 279, 1800, 320), 599);

    // Tiny screens (barW > maxW -> cap = barW), screen shrink, and non-positive step guard.
    EXPECT_EQ(ChooseAutoBarRoomWidth(0, 700, 500, 320), 700);
    EXPECT_EQ(ChooseAutoBarRoomWidth(1500, 800, 1000, 320), 1000);
    EXPECT_EQ(ChooseAutoBarRoomWidth(0, 400, 1000, 0), 401);
}

TEST(BarEdgeTest, MouseEdgeSummonLayers012)
{
    // Layer 0: hidden cursor, confined cursor, or held mouse button/capture blocks edge summon.
    EdgeSummonInput desktop{};
    EXPECT_EQ(EvaluateMouseEdgeSummon(desktop), EdgeSummonVerdict::Immediate);

    EdgeSummonInput hiddenCursor = desktop;
    hiddenCursor.cursorShowing = false;
    EXPECT_EQ(EvaluateMouseEdgeSummon(hiddenCursor), EdgeSummonVerdict::Blocked);

    EdgeSummonInput confinedCursor = desktop;
    confinedCursor.cursorConfined = true;
    EXPECT_EQ(EvaluateMouseEdgeSummon(confinedCursor), EdgeSummonVerdict::Blocked);

    EdgeSummonInput buttonDown = desktop;
    buttonDown.buttonDownOrCaptured = true;
    EXPECT_EQ(EvaluateMouseEdgeSummon(buttonDown), EdgeSummonVerdict::Blocked);

    const RECT vscreen{0, 0, 3840, 1080};
    const RECT monitor{0, 0, 1920, 1080};
    EXPECT_FALSE(IsCursorRectConfined(vscreen, vscreen, monitor));
    EXPECT_TRUE(IsCursorRectConfined(RECT{10, 10, 1910, 1070}, vscreen, monitor));
    EXPECT_TRUE(IsCursorRectConfined(RECT{0, 0, 0, 0}, vscreen, monitor));

    // Layer 1: allowlisted browsers + ChatGPT get Dwell over fullscreen; games/unrecognized fullscreen blocked.
    EXPECT_TRUE(IsEdgeSummonAllowlistedExe(L"C:\\Program Files\\Google\\Chrome\\Application\\chrome.exe"));
    EXPECT_TRUE(IsEdgeSummonAllowlistedExe(L"msedge.exe"));
    EXPECT_TRUE(IsEdgeSummonAllowlistedExe(L"C:\\Users\\demo\\AppData\\Local\\Programs\\ChatGPT\\ChatGPT.exe"));
    EXPECT_FALSE(IsEdgeSummonAllowlistedExe(L"C:\\Games\\Cyberpunk2077.exe"));
    EXPECT_FALSE(IsEdgeSummonAllowlistedExe(L"retroarch.exe"));

    EdgeSummonInput browserFs{};
    browserFs.hasFullscreenWindow = true;
    browserFs.fullscreenAllowlisted = true;
    EXPECT_EQ(EvaluateMouseEdgeSummon(browserFs), EdgeSummonVerdict::Dwell);

    EdgeSummonInput gameFs = browserFs;
    gameFs.fullscreenIsGame = true;
    EXPECT_EQ(EvaluateMouseEdgeSummon(gameFs), EdgeSummonVerdict::Blocked);

    EdgeSummonInput otherFs{};
    otherFs.hasFullscreenWindow = true;
    otherFs.fullscreenAllowlisted = false;
    EXPECT_EQ(EvaluateMouseEdgeSummon(otherFs), EdgeSummonVerdict::Blocked);

    EdgeSummonInput unfocusedMultiMonCover = desktop;
    unfocusedMultiMonCover.topmostNonAllowlistedCover = true;
    EXPECT_EQ(EvaluateMouseEdgeSummon(unfocusedMultiMonCover), EdgeSummonVerdict::Blocked);

    EdgeSummonInput exclusive = browserFs;
    exclusive.exclusiveD3d = true;
    EXPECT_EQ(EvaluateMouseEdgeSummon(exclusive), EdgeSummonVerdict::Blocked);

    // Layer 2: 200 ms fullscreen dwell; normal desktop is immediate; interruption resets dwell.
    EdgeDwellState dwell;
    EXPECT_TRUE(EdgeDwellSatisfied(EdgeSummonVerdict::Immediate, dwell, 1000));
    EXPECT_FALSE(dwell.active);

    EXPECT_FALSE(EdgeDwellSatisfied(EdgeSummonVerdict::Dwell, dwell, 2000));
    EXPECT_TRUE(dwell.active);
    EXPECT_FALSE(EdgeDwellSatisfied(EdgeSummonVerdict::Dwell, dwell, 2199));
    EXPECT_TRUE(EdgeDwellSatisfied(EdgeSummonVerdict::Dwell, dwell, 2200));

    EXPECT_FALSE(EdgeDwellSatisfied(EdgeSummonVerdict::Blocked, dwell, 2250));
    EXPECT_FALSE(dwell.active);
    EXPECT_FALSE(EdgeDwellSatisfied(EdgeSummonVerdict::Dwell, dwell, 2300));
    EXPECT_FALSE(EdgeDwellSatisfied(EdgeSummonVerdict::Dwell, dwell, 2450));
    EXPECT_TRUE(EdgeDwellSatisfied(EdgeSummonVerdict::Dwell, dwell, 2500));

    // #342: 6 px remote-control edge strip preserved.
    EXPECT_EQ(EdgeSummonThicknessPx(false, 1.0f), 2);
    EXPECT_EQ(EdgeSummonThicknessPx(true, 1.0f), 6);
    EXPECT_EQ(EdgeSummonThicknessPx(true, 2.0f), 12);
}

TEST(BarEdgeTest, PlanTaskbarReorderNeverPinsUnpinned)
{
    const TaskReorderPlan unpinned = PlanTaskbarReorder(false, 2, 0, 1);
    EXPECT_FALSE(unpinned.pinModify) << "#375: dragging unpinned running app never triggers implicit pin";
    EXPECT_EQ(unpinned.toIndex, 1);

    const TaskReorderPlan pinned = PlanTaskbarReorder(true, 3, 5, 0);
    EXPECT_TRUE(pinned.pinModify);
    EXPECT_EQ(pinned.toIndex, 3);

    const TaskReorderPlan pinnedNeg = PlanTaskbarReorder(true, 3, -2, 0);
    EXPECT_TRUE(pinnedNeg.pinModify);
    EXPECT_EQ(pinnedNeg.toIndex, 0);
}

TEST(BarEdgeTest, ConfirmAppBarRemovalCases)
{
    const HWND trayA = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x1001));
    const HWND trayB = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x2002));

    // Delivered and non-zero SHAppBarMessage return confirms removal, even if shell HWND is absent or unchanged.
    EXPECT_TRUE(ConfirmAppBarRemoval(true, 1, trayA, 100, trayA, 100));
    EXPECT_TRUE(ConfirmAppBarRemoval(true, 1, nullptr, 0, trayA, 100));

    // Transient Explorer absence (!currentTray) must keep retry pending.
    EXPECT_FALSE(ConfirmAppBarRemoval(false, 0, nullptr, 0, trayA, 100)) << "#384: transient missing Shell_TrayWnd must not clear appBarRemovePending_";
    EXPECT_FALSE(ConfirmAppBarRemoval(true, 0, nullptr, 0, trayA, 100));

    // Delivered with out == 0 on same shell keeps retry pending.
    EXPECT_FALSE(ConfirmAppBarRemoval(true, 0, trayA, 100, trayA, 100)) << "#384: ABM_REMOVE returning 0 on the same shell must keep retry pending";
    EXPECT_FALSE(ConfirmAppBarRemoval(false, 1, trayA, 100, trayA, 100));
    EXPECT_FALSE(ConfirmAppBarRemoval(false, 0, trayB, 0, trayA, 100)) << "#384: replacement shell without a live PID does not confirm removal";

    // Confirmed live replacement shell (new HWND or new PID) clears retry.
    EXPECT_TRUE(ConfirmAppBarRemoval(false, 0, trayB, 100, trayA, 100)) << "#384: live replacement shell HWND confirms old registration is gone";
    EXPECT_TRUE(ConfirmAppBarRemoval(true, 0, trayA, 200, trayA, 100)) << "#384: live replacement shell PID confirms old registration is gone";
    EXPECT_TRUE(ConfirmAppBarRemoval(false, 0, trayB, 200, nullptr, 100));
}

TEST(BarEdgeTest, RemoteDesktopFullscreenPolicy)
{
    EXPECT_TRUE(IsRemoteDesktopConnectionBarClass(L"BBarWindowClass"));
    EXPECT_TRUE(IsRemoteDesktopConnectionBarClass(L"bbarwindowclass"));
    EXPECT_FALSE(IsRemoteDesktopConnectionBarClass(L"TscShellContainerClass"));

    EXPECT_TRUE(IsRemoteDesktopClass(L"TscShellContainerClass"));
    EXPECT_TRUE(IsRemoteDesktopClass(L"BBarWindowClass"));
    EXPECT_FALSE(IsRemoteDesktopClass(L"CabinetWClass"));

    EXPECT_TRUE(IsRemoteDesktopExe(L"C:\\Windows\\System32\\mstsc.exe"));
    EXPECT_TRUE(IsRemoteDesktopExe(L"msrdc.exe"));
    EXPECT_TRUE(IsRemoteDesktopExe(L"MSRDCW"));
    EXPECT_FALSE(IsRemoteDesktopExe(L"chrome.exe"));
    EXPECT_FALSE(IsRemoteDesktopExe(L"msedge.exe"));
    EXPECT_FALSE(IsRemoteDesktopExe(L"vlc.exe"));

    // Non-allowlisted fullscreen Remote Desktop must block mouse edge summon.
    EdgeSummonInput rdpFs{};
    rdpFs.hasFullscreenWindow = true;
    rdpFs.fullscreenIsGame = false;
    rdpFs.fullscreenAllowlisted = IsEdgeSummonAllowlistedExe(L"C:\\Windows\\System32\\mstsc.exe");
    EXPECT_EQ(EvaluateMouseEdgeSummon(rdpFs), EdgeSummonVerdict::Blocked);

    EdgeSummonInput browserFs{};
    browserFs.hasFullscreenWindow = true;
    browserFs.fullscreenAllowlisted = IsEdgeSummonAllowlistedExe(L"C:\\Program Files\\Google\\Chrome\\Application\\chrome.exe");
    EXPECT_EQ(EvaluateMouseEdgeSummon(browserFs), EdgeSummonVerdict::Dwell);

    // /multimon spanning RDP container fills both covered monitors, while a maximized captioned
    // windowed mstsc inside workRect must not be misclassified as fullscreen.
    const RECT monLeft{0, 0, 1920, 1080};
    const RECT monRight{1920, 0, 3840, 1080};
    const RECT workLeft{0, 28, 1920, 1080};
    const RECT workRight{1920, 0, 3840, 1080};
    const RECT spanningRdp{0, 0, 3840, 1080};
    EXPECT_TRUE(IsFullscreenWindowBounds(spanningRdp, spanningRdp, monLeft, workLeft, WS_POPUP | WS_VISIBLE, false));
    EXPECT_TRUE(IsFullscreenWindowBounds(spanningRdp, spanningRdp, monRight, workRight, WS_POPUP | WS_VISIBLE, false));

    const RECT maxCaptionedRdp{0, 28, 1920, 1080};
    EXPECT_FALSE(IsFullscreenWindowBounds(maxCaptionedRdp, maxCaptionedRdp, monLeft, workLeft, WS_OVERLAPPEDWINDOW, true));
}

TEST(BarEdgeTest, VisualItemEquality)
{
    TaskItem a;
    a.key = L"chrome.exe";
    a.name = L"Tab 1";
    a.active = true;
    a.badge = 2;
    a.iconVersion = 3;
    a.windows = {reinterpret_cast<HWND>(static_cast<uintptr_t>(0x100))};

    TaskItem titleOnlyChange = a;
    titleOnlyChange.name = L"Tab 2";
    EXPECT_TRUE(AreBarItemListsVisuallyEqual({a}, {titleOnlyChange})) << "title-only changes do not require relayout";

    TaskItem badgeChange = a;
    badgeChange.badge = 3;
    EXPECT_FALSE(AreBarItemListsVisuallyEqual({a}, {badgeChange}));

    TaskItem iconChange = a;
    iconChange.iconVersion = 4;
    EXPECT_FALSE(AreBarItemListsVisuallyEqual({a}, {iconChange}));

    TaskItem closedWindows = a;
    closedWindows.windows.clear();
    EXPECT_FALSE(AreBarItemListsVisuallyEqual({a}, {closedWindows}));

    TaskItem pinnedRunning = a;
    pinnedRunning.windows.clear();
    pinnedRunning.running = true;
    TaskItem pinnedStopped = pinnedRunning;
    pinnedStopped.running = false;
    EXPECT_FALSE(AreBarItemListsVisuallyEqual({pinnedRunning}, {pinnedStopped})) << "a running dot change requires relayout";
}

TEST(BarEdgeTest, ClampZoomedDodgeBoundsHandlesOverhangAndMultiMonitorBleed)
{
    const RECT mon{0, 0, 1920, 1080};
    constexpr LONG kPad = 10; // 100% DPI: SM_CXSIZEFRAME(4) + SM_CXPADDEDBORDER(4) + 2

    // Margin=0 bottom taskbar (barReserve=true): WM_NCCALCSIZE=0 maximized window retains 8px border.
    const RECT workM0{0, 0, 1920, 1020};
    const RECT barZoneM0{549, 1020, 1370, 1080};
    const RECT ncCalc0M0{-8, -8, 1928, 1028};
    const RECT trimmedM0 = ClampZoomedDodgeBounds(ncCalc0M0, workM0, mon, true, kPad, kPad);
    EXPECT_TRUE(Same(trimmedM0, workM0));
    EXPECT_FALSE(WindowOverlapsBar(trimmedM0, barZoneM0));

    // Margin=4 bottom taskbar: 8px border would also breach the 4px gap without clamping.
    const RECT workM4{0, 0, 1920, 1012};
    const RECT barZoneM4{549, 1016, 1370, 1080};
    const RECT trimmedM4 = ClampZoomedDodgeBounds(RECT{-8, -8, 1928, 1020}, workM4, mon, true, kPad, kPad);
    EXPECT_TRUE(Same(trimmedM4, workM4));
    EXPECT_FALSE(WindowOverlapsBar(trimmedM4, barZoneM4));

    // 24px top MenuBar (always 0 margin) + unreserved bottom bar: MenuBar stays visible, bottom bar dodges.
    const RECT workMenuOnly{0, 24, 1920, 1080};
    const RECT menuBarRect{0, 0, 1920, 24};
    const RECT bottomZone{549, 1008, 1370, 1080};
    const RECT trimmedMenu = ClampZoomedDodgeBounds(RECT{-8, 16, 1928, 1088}, workMenuOnly, mon, true, kPad, kPad);
    EXPECT_TRUE(Same(trimmedMenu, workMenuOnly));
    EXPECT_FALSE(WindowOverlapsBar(trimmedMenu, menuBarRect));
    EXPECT_TRUE(WindowOverlapsBar(trimmedMenu, bottomZone));

    // Full-monitor WS_POPUP maximized window (e.g. Adobe OWL / F11) ignores rcWork:
    // trims only the -7..+7px off-monitor overhang so it still dodges on its own display
    // while never bleeding onto neighboring displays.
    const RECT workReserved{0, 24, 1920, 996};
    const RECT leftMonRightBar{-60, 200, 0, 880};
    const RECT rightMonMenuBar{1920, 0, 3840, 24};
    const RECT trimmedPopup = ClampZoomedDodgeBounds(RECT{-7, -7, 1927, 1087}, workReserved, mon, true, kPad, kPad);
    EXPECT_TRUE(Same(trimmedPopup, mon));
    EXPECT_TRUE(WindowOverlapsBar(trimmedPopup, bottomZone));
    EXPECT_TRUE(WindowOverlapsBar(trimmedPopup, menuBarRect));
    EXPECT_FALSE(WindowOverlapsBar(trimmedPopup, leftMonRightBar));
    EXPECT_FALSE(WindowOverlapsBar(trimmedPopup, rightMonMenuBar));

    // Narrower maximized window (e.g. console) trims outer borders without widening right edge.
    EXPECT_TRUE(Same(ClampZoomedDodgeBounds(RECT{-8, -8, 808, 1028}, workM0, mon, true, kPad, kPad), RECT{0, 0, 808, 1020}));

    // Custom maximized window genuinely extending into the bottom bar stays untouched.
    const RECT deepOverlap{0, 0, 1920, 1050};
    EXPECT_TRUE(Same(ClampZoomedDodgeBounds(deepOverlap, workReserved, mon, true, kPad, kPad), deepOverlap));

    // Spanning multi-monitor window and non-zoomed dragged windows remain untouched (1px dodge preserved).
    const RECT spanning{0, 0, 3840, 1080};
    EXPECT_TRUE(Same(ClampZoomedDodgeBounds(spanning, workReserved, mon, true, kPad, kPad), spanning));
    const RECT dragged{500, 100, 1400, 1021};
    EXPECT_TRUE(Same(ClampZoomedDodgeBounds(dragged, workM0, mon, false, kPad, kPad), dragged));
    EXPECT_TRUE(WindowOverlapsBar(dragged, barZoneM0));

    // Degenerate/negative inputs never crash or corrupt.
    EXPECT_TRUE(Same(ClampZoomedDodgeBounds(ncCalc0M0, workM0, mon, true, -1, kPad), ncCalc0M0));
    EXPECT_TRUE(Same(ClampZoomedDodgeBounds(RECT{100, 100, 50, 50}, workM0, mon, true, kPad, kPad), RECT{100, 100, 50, 50}));
}
} // namespace

#include "ui/popup_theme.h"

#include <gtest/gtest.h>

#include <cmath>
#include <limits>

using namespace atrium;

namespace {

bool ValidInside(const RECT& r, const RECT& wa)
{
    return r.left < r.right && r.top < r.bottom && r.left >= wa.left && r.right <= wa.right && r.top >= wa.top && r.bottom <= wa.bottom;
}

TEST(PopupRectTest, MenuBarAnchorCenteredAndRightEdgeClampsFlushRight)
{
    const RECT wa{0, 32, 1920, 1080};
    const RECT bar{0, 0, 1920, 32};
    const int gap = int(std::lround(kPopupGapDip));

    // Entry further left on the menu bar (e.g. tray chevron): centres cleanly below it.
    const RECT trayAnchor{1384, 0, 1416, 32};
    const RECT tray = PopupRectIn(bar, D2D1::SizeF(220, 180), PopupAlign::Right, wa, BarEdge::Top, 1.f, trayAnchor);
    EXPECT_EQ(tray.left, 1400 - 110);
    EXPECT_EQ(tray.right, 1400 + 110);
    EXPECT_EQ(tray.top, bar.bottom + gap);
    EXPECT_EQ(tray.bottom, bar.bottom + gap + 180);

    // Entry near the right edge of the menu bar (e.g. clock / control centre): cannot centre without
    // leaving the screen, so it clamps flush to the right margin.
    const RECT clockAnchor{1810, 0, 1908, 32};
    const RECT cal = PopupRectIn(bar, D2D1::SizeF(328, 400), PopupAlign::Right, wa, BarEdge::Top, 1.f, clockAnchor);
    EXPECT_EQ(cal.right, wa.right - gap);
    EXPECT_EQ(cal.left, wa.right - gap - 328);
    EXPECT_EQ(cal.top, bar.bottom + gap);

    const RECT controlAnchor{1774, 0, 1806, 32};
    const RECT cc = PopupRectIn(bar, D2D1::SizeF(328, 400), PopupAlign::Right, wa, BarEdge::Top, 1.f, controlAnchor);
    EXPECT_EQ(cc.right, wa.right - gap);
    EXPECT_EQ(cc.left, wa.right - gap - 328);

    // Entry near the left edge clamps cleanly to the left margin.
    const RECT leftAnchor{8, 0, 40, 32};
    const RECT leftPop = PopupRectIn(bar, D2D1::SizeF(328, 200), PopupAlign::Right, wa, BarEdge::Top, 1.f, leftAnchor);
    EXPECT_EQ(leftPop.left, wa.left + gap);
    EXPECT_EQ(leftPop.right, wa.left + gap + 328);
}

TEST(PopupRectTest, BottomTaskbarAndFloatingDockAnchorCentered)
{
    const int gap = int(std::lround(kPopupGapDip));

    // Full-width bottom taskbar: tray chevron centres above the chevron; far-right clock clamps flush right.
    const RECT fullWa{0, 0, 1920, 1020};
    const RECT fullBar{0, 1020, 1920, 1080};
    const RECT tray = PopupRectIn(fullBar, D2D1::SizeF(220, 180), PopupAlign::Right, fullWa, BarEdge::Bottom, 1.f, RECT{1620, 1028, 1660, 1072});
    EXPECT_EQ(tray.left, 1640 - 110);
    EXPECT_EQ(tray.right, 1640 + 110);
    EXPECT_EQ(tray.bottom, fullBar.top - gap);
    EXPECT_EQ(tray.top, fullBar.top - gap - 180);

    const RECT clock = PopupRectIn(fullBar, D2D1::SizeF(328, 400), PopupAlign::Right, fullWa, BarEdge::Bottom, 1.f, RECT{1800, 1028, 1880, 1072});
    EXPECT_EQ(clock.right, fullWa.right - gap);
    EXPECT_EQ(clock.left, fullWa.right - gap - 328);

    // Floating dock: entries centre directly above their buttons within the monitor work area.
    const RECT dockWa{0, 0, 1920, 1080};
    const RECT dockBar{500, 1004, 1420, 1060};
    const RECT dockTray = PopupRectIn(dockBar, D2D1::SizeF(220, 180), PopupAlign::Right, dockWa, BarEdge::Bottom, 1.f, RECT{1080, 1008, 1120, 1056});
    EXPECT_EQ(dockTray.left, 1100 - 110);
    EXPECT_EQ(dockTray.right, 1100 + 110);
    EXPECT_EQ(dockTray.bottom, dockBar.top - gap);

    const RECT dockClock = PopupRectIn(dockBar, D2D1::SizeF(328, 400), PopupAlign::Right, dockWa, BarEdge::Bottom, 1.f, RECT{1270, 1008, 1350, 1056});
    EXPECT_EQ(dockClock.left, 1310 - 164);
    EXPECT_EQ(dockClock.right, 1310 + 164);
}

TEST(PopupRectTest, VerticalSideEdgesCentreAndClamp)
{
    const int gap = int(std::lround(kPopupGapDip));

    const RECT leftWa{56, 0, 1920, 1080};
    const RECT leftBar{0, 200, 56, 880};
    const RECT mid = PopupRectIn(leftBar, D2D1::SizeF(260, 200), PopupAlign::Right, leftWa, BarEdge::Left, 1.f, RECT{4, 480, 52, 520});
    EXPECT_EQ(mid.left, leftBar.right + gap);
    EXPECT_EQ(mid.right, leftBar.right + gap + 260);
    EXPECT_EQ(mid.top, 500 - 100);
    EXPECT_EQ(mid.bottom, 500 + 100);

    const RECT low = PopupRectIn(leftBar, D2D1::SizeF(260, 200), PopupAlign::Right, leftWa, BarEdge::Left, 1.f, RECT{4, 1030, 52, 1070});
    EXPECT_EQ(low.bottom, leftWa.bottom - gap);
    EXPECT_EQ(low.top, leftWa.bottom - gap - 200);

    const RECT rightWa{0, 0, 1864, 1080};
    const RECT rightBar{1864, 200, 1920, 880};
    const RECT rPop = PopupRectIn(rightBar, D2D1::SizeF(260, 200), PopupAlign::Right, rightWa, BarEdge::Right, 1.f, RECT{1868, 480, 1916, 520});
    EXPECT_EQ(rPop.right, rightBar.left - gap);
    EXPECT_EQ(rPop.left, rightBar.left - gap - 260);
    EXPECT_EQ(rPop.top, 500 - 100);
    EXPECT_EQ(rPop.bottom, 500 + 100);
}

TEST(PopupRectTest, EmptyOrInvalidAnchorFallsBackToPopupAlign)
{
    const RECT wa{0, 0, 1920, 1080};
    const RECT bar{400, 1004, 1520, 1060};

    for (RECT badAnchor : {RECT{}, RECT{1200, 1004, 1200, 1060}, RECT{1400, 1004, 1300, 1060}}) {
        const RECT right = PopupRectIn(bar, D2D1::SizeF(320, 300), PopupAlign::Right, wa, BarEdge::Bottom, 1.f, badAnchor);
        EXPECT_EQ(right.right, bar.right);
        EXPECT_EQ(right.left, bar.right - 320);

        const RECT left = PopupRectIn(bar, D2D1::SizeF(320, 300), PopupAlign::Left, wa, BarEdge::Bottom, 1.f, badAnchor);
        EXPECT_EQ(left.left, bar.left);
        EXPECT_EQ(left.right, bar.left + 320);

        const RECT center = PopupRectIn(bar, D2D1::SizeF(320, 300), PopupAlign::Center, wa, BarEdge::Bottom, 1.f, badAnchor);
        EXPECT_EQ(center.left, (wa.left + wa.right) / 2 - 160);
        EXPECT_EQ(center.right, (wa.left + wa.right) / 2 + 160);
    }
}

TEST(PopupRectTest, SecondaryNegativeMonitorAndHighDpi)
{
    const RECT wa{-2560, 48, 0, 1600};
    const RECT bar{-2560, 0, 0, 48};
    const float scale = 1.5f;
    const int gap = int(std::lround(kPopupGapDip * scale));
    const int w = int(std::lround(328.f * scale));

    // Centred entry on a left-of-primary display at 150% DPI.
    const RECT mid = PopupRectIn(bar, D2D1::SizeF(328, 240), PopupAlign::Right, wa, BarEdge::Top, scale, RECT{-900, 0, -852, 48});
    EXPECT_EQ(mid.left, -876 - w / 2);
    EXPECT_EQ(mid.right, mid.left + w);
    EXPECT_EQ(mid.top, bar.bottom + gap);

    // Right-edge entry stays on the secondary monitor (never bleeds into x >= 0).
    const RECT right = PopupRectIn(bar, D2D1::SizeF(328, 240), PopupAlign::Right, wa, BarEdge::Top, scale, RECT{-120, 0, -18, 48});
    EXPECT_EQ(right.right, wa.right - gap);
    EXPECT_EQ(right.left, wa.right - gap - w);
    EXPECT_TRUE(ValidInside(right, wa));
}

TEST(PopupRectTest, DegenerateInputsNeverCrashOrInvertRect)
{
    // Narrow screen smaller than popup width/height.
    const RECT narrow{0, 0, 200, 150};
    const RECT narrowBar{0, 0, 200, 32};
    const RECT r1 = PopupRectIn(narrowBar, D2D1::SizeF(328, 500), PopupAlign::Right, narrow, BarEdge::Top, 1.f, RECT{160, 0, 196, 32});
    EXPECT_TRUE(ValidInside(r1, narrow));

    // Tiny work area smaller than 2 * gap.
    const RECT tiny{0, 0, 10, 10};
    const RECT r2 = PopupRectIn(RECT{0, 0, 10, 4}, D2D1::SizeF(328, 400), PopupAlign::Right, tiny, BarEdge::Top, 1.f, RECT{6, 0, 10, 4});
    EXPECT_TRUE(ValidInside(r2, tiny));

    // Bar completely past the opposite side of the work area on every edge.
    const RECT wa{0, 0, 800, 600};
    EXPECT_TRUE(
        ValidInside(PopupRectIn(RECT{0, 595, 800, 620}, D2D1::SizeF(300, 200), PopupAlign::Right, wa, BarEdge::Top, 1.f, RECT{400, 595, 440, 620}), wa));
    EXPECT_TRUE(ValidInside(PopupRectIn(RECT{0, -20, 800, 5}, D2D1::SizeF(300, 200), PopupAlign::Right, wa, BarEdge::Bottom, 1.f, RECT{400, -20, 440, 5}), wa));
    EXPECT_TRUE(
        ValidInside(PopupRectIn(RECT{795, 0, 820, 600}, D2D1::SizeF(300, 200), PopupAlign::Right, wa, BarEdge::Left, 1.f, RECT{795, 280, 820, 320}), wa));
    EXPECT_TRUE(ValidInside(PopupRectIn(RECT{-20, 0, 5, 600}, D2D1::SizeF(300, 200), PopupAlign::Right, wa, BarEdge::Right, 1.f, RECT{-20, 280, 5, 320}), wa));

    // Empty work area, NaN, Inf, zero/negative dimensions and scales.
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const float inf = std::numeric_limits<float>::infinity();
    for (auto [sz, sc] : {std::pair{D2D1::SizeF(0, 0), 1.f}, std::pair{D2D1::SizeF(-10, -20), 0.f}, std::pair{D2D1::SizeF(nan, inf), nan},
                          std::pair{D2D1::SizeF(1e9f, 1e9f), 2.f}}) {
        const RECT r = PopupRectIn(RECT{}, sz, PopupAlign::Right, RECT{}, BarEdge::Bottom, sc, RECT{});
        EXPECT_LT(r.left, r.right);
        EXPECT_LT(r.top, r.bottom);
    }
}

} // namespace

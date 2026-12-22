#include "shell/taskbar_visibility.h"
#include "shell/tray_model.h"
#include "shell/tray_pointer.h"
#include "ui/tray_panel.h"

#include <gtest/gtest.h>

#include <array>
#include <functional>
#include <latch>
#include <thread>

using namespace atrium;
using namespace atrium::tray;

namespace atrium {

struct TrayPanelTestAccess {
    static void ConfigureOneIcon(TrayPanel& panel, const TrayIcon& icon)
    {
        panel.icons_ = {icon};
        panel.columns_ = 1;
        panel.hits_ = {{D2D1::RectF(10, 10, 50, 50), L"icon:0"}};
        panel.surface_.Move(RECT{100, 100, 400, 300}, true);
    }

    static HWND Hwnd(const TrayPanel& panel) { return panel.surface_.Hwnd(); }
    static void Show(TrayPanel& panel)
    {
        const RECT rect = panel.surface_.Rect();
        panel.surface_.Show(rect, false, POINT{rect.left, rect.top}, false);
    }

    static void Send(TrayPanel& panel, UINT message, WPARAM w, POINT pt)
    {
        LRESULT result = 0;
        EXPECT_TRUE(panel.Message(message, w, MAKELPARAM(pt.x, pt.y), result));
    }
};

} // namespace atrium

namespace {

// No calls to SendInput/SetCursorPos or real shell windows: the production
// interaction algorithm runs against a deterministic desktop and input queue.
struct Desktop {
    POINT cursor{30, 40}, target{1820, 1040}, clicked{};
    RECT screen{0, 0, 1920, 1080};
    bool interacting = false, targetAvailable = true, exactHit = true, sendWorks = true;
    int moves = 0, sends = 0;
    std::function<void(DWORD)> wait;
    std::function<void()> hit;
    std::function<void()> targetRead;
    bool Cursor(POINT& p)
    {
        p = cursor;
        return true;
    }
    bool Move(POINT p)
    {
        ++moves;
        cursor = p;
        return true;
    }
    void Wait(DWORD ms)
    {
        if (wait)
            wait(ms);
    }
    bool Interacting() { return interacting; }
    bool Target(POINT& p)
    {
        if (targetRead)
            targetRead();
        p = target;
        return targetAvailable;
    }
    bool TargetAt(POINT)
    {
        if (hit)
            hit();
        return exactHit;
    }
    bool Send(POINT p)
    {
        ++sends;
        std::array<INPUT, 3> input{};
        EXPECT_TRUE(RightClickInputs(p, screen, input)) << "a real click must have valid virtual desktop coordinates";
        // A pending physical move arrives just before the batch. The batch
        // must reposition first, then press/release, without interleaving.
        cursor = {200, 250};
        EXPECT_EQ(input[0].mi.dwFlags & (MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK),
                  DWORD(MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK))
            << "batch positions on virtual desktop";
        cursor.x = LONG(int64_t(input[0].mi.dx) * (screen.right - screen.left) / 65536) + screen.left;
        cursor.y = LONG(int64_t(input[0].mi.dy) * (screen.bottom - screen.top) / 65536) + screen.top;
        EXPECT_EQ(input[1].mi.dwFlags, DWORD(MOUSEEVENTF_RIGHTDOWN)) << "batch has balanced right button events after positioning";
        EXPECT_EQ(input[2].mi.dwFlags, DWORD(MOUSEEVENTF_RIGHTUP)) << "batch has balanced right button events after positioning";
        clicked = cursor;
        return sendWorks;
    }
};

TEST(TrayInteractionTest, StationaryAndVirtualDesktopClicks)
{
    Desktop d;
    EXPECT_EQ(RightClick(d), PointerClick::Sent) << "stationary primary icon is clicked even if motion precedes the input batch";
    EXPECT_EQ(d.sends, 1) << "stationary primary icon is clicked even if motion precedes the input batch";
    EXPECT_TRUE(SamePoint(d.clicked, d.target)) << "stationary primary icon is clicked even if motion precedes the input batch";
    EXPECT_TRUE(SamePoint(d.cursor, {30, 40})) << "stationary pointer restored after menu settling";

    d = {};
    d.target = {1790, 870};
    EXPECT_EQ(RightClick(d), PointerClick::Sent) << "a verified overflow button above the primary taskbar is eligible";
    EXPECT_TRUE(SamePoint(d.clicked, d.target)) << "a verified overflow button above the primary taskbar is eligible";

    d = {};
    d.screen = {-2560, -1440, 1920, 1080};
    d.target = {-2200, -1000};
    EXPECT_EQ(RightClick(d), PointerClick::Sent) << "negative monitor origins are positioned on the full virtual desktop";
    EXPECT_TRUE(SamePoint(d.clicked, d.target)) << "negative monitor origins are positioned on the full virtual desktop";
}

TEST(TrayInteractionTest, MotionAndInteractionCancellation)
{
    Desktop d;
    d.wait = [&](DWORD ms) {
        if (ms == 60)
            d.cursor = {200, 250};
    };
    EXPECT_EQ(RightClick(d), PointerClick::Cancelled) << "user motion during delay cancels input without pulling cursor back";
    EXPECT_EQ(d.sends, 0) << "user motion during delay cancels input without pulling cursor back";
    EXPECT_TRUE(SamePoint(d.cursor, {200, 250})) << "user motion during delay cancels input without pulling cursor back";
    EXPECT_EQ(d.moves, 1) << "user motion during delay cancels input without pulling cursor back";

    d = {};
    d.hit = [&] { d.cursor = {210, 260}; };
    EXPECT_EQ(RightClick(d), PointerClick::Cancelled) << "user motion during a slow UIA hit test also cancels";
    EXPECT_EQ(d.sends, 0) << "user motion during a slow UIA hit test also cancels";
    EXPECT_TRUE(SamePoint(d.cursor, {210, 260})) << "user motion during a slow UIA hit test also cancels";

    d = {};
    d.exactHit = false;
    d.hit = [&] { d.cursor = {210, 260}; };
    EXPECT_EQ(RightClick(d), PointerClick::Cancelled) << "motion during a failed hit test still cancels all fallback routes";
    EXPECT_EQ(d.sends, 0) << "motion during a failed hit test still cancels all fallback routes";

    d = {};
    d.targetRead = [&] { d.cursor = {230, 280}; };
    EXPECT_EQ(RightClick(d), PointerClick::Cancelled) << "motion during initial UIA bounds lookup is not overwritten";
    EXPECT_EQ(d.moves, 0) << "motion during initial UIA bounds lookup is not overwritten";
    EXPECT_EQ(d.sends, 0) << "motion during initial UIA bounds lookup is not overwritten";

    d = {};
    d.targetAvailable = false;
    d.targetRead = [&] { d.cursor = {230, 280}; };
    EXPECT_EQ(RightClick(d), PointerClick::Cancelled) << "motion during failed bounds lookup cancels fallback as well";
    EXPECT_EQ(d.sends, 0) << "motion during failed bounds lookup cancels fallback as well";

    d = {};
    d.wait = [&](DWORD ms) {
        if (ms == 180)
            d.cursor = {220, 270};
    };
    EXPECT_EQ(RightClick(d), PointerClick::Sent) << "motion after click is not overwritten by cursor restoration";
    EXPECT_TRUE(SamePoint(d.cursor, {220, 270})) << "motion after click is not overwritten by cursor restoration";
    EXPECT_EQ(d.moves, 1) << "motion after click is not overwritten by cursor restoration";

    d = {};
    d.interacting = true;
    EXPECT_EQ(RightClick(d), PointerClick::Cancelled) << "held mouse buttons or modifiers prevent a synthetic click";
    EXPECT_EQ(d.moves, 0) << "held mouse buttons or modifiers prevent a synthetic click";
    EXPECT_EQ(d.sends, 0) << "held mouse buttons or modifiers prevent a synthetic click";

    d = {};
    d.wait = [&](DWORD ms) {
        if (ms == 60)
            d.interacting = true;
    };
    EXPECT_EQ(RightClick(d), PointerClick::Cancelled) << "a button pressed during delay cancels without dragging cursor";
    EXPECT_EQ(d.sends, 0) << "a button pressed during delay cancels without dragging cursor";
    EXPECT_EQ(d.moves, 1) << "a button pressed during delay cancels without dragging cursor";
}

TEST(TrayInteractionTest, UnavailableAndStaleTargetFailures)
{
    Desktop d;
    d.exactHit = false;
    EXPECT_EQ(RightClick(d), PointerClick::Unavailable) << "a taskbar sibling or covering window is not the selected button";
    EXPECT_EQ(d.sends, 0) << "a taskbar sibling or covering window is not the selected button";
    EXPECT_TRUE(SamePoint(d.cursor, {30, 40})) << "a taskbar sibling or covering window is not the selected button";

    d = {};
    d.wait = [&](DWORD ms) {
        if (ms == 60)
            ++d.target.x;
    };
    EXPECT_EQ(RightClick(d), PointerClick::Unavailable) << "taskbar animation or icon reordering invalidates stale coordinates";
    EXPECT_EQ(d.sends, 0) << "taskbar animation or icon reordering invalidates stale coordinates";

    d = {};
    d.targetAvailable = false;
    EXPECT_EQ(RightClick(d), PointerClick::Unavailable) << "unavailable or offscreen target never moves or clicks pointer";
    EXPECT_EQ(d.moves, 0) << "unavailable or offscreen target never moves or clicks pointer";
    EXPECT_EQ(d.sends, 0) << "unavailable or offscreen target never moves or clicks pointer";

    d = {};
    d.sendWorks = false;
    EXPECT_EQ(RightClick(d), PointerClick::Unavailable) << "blocked input restores stationary pointer and reports failure";
    EXPECT_TRUE(SamePoint(d.cursor, {30, 40})) << "blocked input restores stationary pointer and reports failure";
}

TEST(TrayInteractionTest, RightClickInputsValidationAndRoundTrip)
{
    std::array<INPUT, 3> input{};
    EXPECT_FALSE(RightClickInputs({1920, 20}, {0, 0, 1920, 1080}, input)) << "outside virtual desktop rejected";
    EXPECT_FALSE(RightClickInputs({0, 0}, {0, 0, 0, 100}, input)) << "empty desktop rejected before division";
    EXPECT_TRUE(RightClickInputs({-1, -1}, {-1, -1, 0, 0}, input)) << "single pixel desktop uses its centre";
    EXPECT_EQ(input[0].mi.dx, 32768) << "single pixel desktop uses its centre";
    EXPECT_EQ(input[0].mi.dy, 32768) << "single pixel desktop uses its centre";
    for (POINT p : {POINT{-2560, -1440}, POINT{1919, 1079}, POINT{0, 0}}) {
        const RECT screen{-2560, -1440, 1920, 1080};
        EXPECT_TRUE(RightClickInputs(p, screen, input)) << "virtual desktop corners accepted";
        EXPECT_EQ(LONG(int64_t(input[0].mi.dx) * 4480 / 65536) - 2560, p.x) << "absolute coordinates round-trip to intended pixel";
        EXPECT_EQ(LONG(int64_t(input[0].mi.dy) * 2520 / 65536) - 1440, p.y) << "absolute coordinates round-trip to intended pixel";
    }
}

TEST(TrayInteractionTest, TrayIconDragDropsLiveIconAtScreenPoint)
{
    TrayModel model(nullptr, WM_APP);
    TrayPanel panel(GetModuleHandleW(nullptr), model);
    TrayIcon icon;
    icon.exe = L"C:\\Apps\\Chat.exe";
    icon.tip = L"Chat";
    TrayPanelTestAccess::ConfigureOneIcon(panel, icon);

    std::wstring droppedExe;
    POINT droppedAt{};
    int drops = 0, dragMoves = 0, cancels = 0;
    panel.onMenuBarDrag = [&](const TrayIcon&, POINT) { ++dragMoves; };
    panel.onMenuBarDragCancel = [&] { ++cancels; };
    panel.onMenuBarDrop = [&](const TrayIcon& dropped, POINT at) {
        ++drops;
        droppedExe = dropped.exe;
        droppedAt = at;
        return true;
    };

    TrayPanelTestAccess::Send(panel, WM_LBUTTONDOWN, MK_LBUTTON, {20, 20});
    EXPECT_EQ(GetCapture(), TrayPanelTestAccess::Hwnd(panel));
    TrayPanelTestAccess::Send(panel, WM_MOUSEMOVE, MK_LBUTTON, {20 + GetSystemMetrics(SM_CXDRAG) + 1, 20});
    TrayPanelTestAccess::Send(panel, WM_MOUSEMOVE, MK_LBUTTON, {180, 5});
    TrayPanelTestAccess::Send(panel, WM_LBUTTONUP, 0, {180, 5});

    EXPECT_EQ(drops, 1) << "crossing the system drag threshold offers the live icon to the menu bar";
    EXPECT_EQ(dragMoves, 2) << "drag start and the final pointer position both drive the visible drag preview";
    EXPECT_EQ(cancels, 0) << "a completed drop is not also cancelled";
    EXPECT_EQ(droppedExe, icon.exe);
    EXPECT_EQ(droppedAt.x, 280);
    EXPECT_EQ(droppedAt.y, 105);
    EXPECT_EQ(GetCapture(), nullptr);
}

TEST(TrayInteractionTest, TrayIconDragReportsMotionAndCancellation)
{
    TrayModel model(nullptr, WM_APP);
    TrayPanel panel(GetModuleHandleW(nullptr), model);
    TrayIcon icon;
    icon.exe = L"C:\\Apps\\Chat.exe";
    TrayPanelTestAccess::ConfigureOneIcon(panel, icon);

    std::vector<POINT> previewAt;
    int cancels = 0;
    panel.onMenuBarDrag = [&](const TrayIcon&, POINT at) { previewAt.push_back(at); };
    panel.onMenuBarDragCancel = [&] { ++cancels; };

    TrayPanelTestAccess::Send(panel, WM_LBUTTONDOWN, MK_LBUTTON, {20, 20});
    const int dragX = 20 + GetSystemMetrics(SM_CXDRAG) + 1;
    TrayPanelTestAccess::Send(panel, WM_MOUSEMOVE, MK_LBUTTON, {dragX, 20});
    TrayPanelTestAccess::Send(panel, WM_MOUSEMOVE, MK_LBUTTON, {180, 5});
    ASSERT_EQ(previewAt.size(), 2u);
    EXPECT_EQ(previewAt[0].x, 100 + dragX);
    EXPECT_EQ(previewAt[0].y, 120);
    EXPECT_EQ(previewAt[1].x, 280);
    EXPECT_EQ(previewAt[1].y, 105);

    TrayPanelTestAccess::Send(panel, WM_MOUSEMOVE, 0, {180, 5});
    EXPECT_EQ(cancels, 1) << "losing the held button clears the ghost and every menu bar's insertion preview";
    EXPECT_EQ(GetCapture(), nullptr);
}

TEST(TrayInteractionTest, SecondButtonCancelsActiveIconDrag)
{
    TrayModel model(nullptr, WM_APP);
    TrayPanel panel(GetModuleHandleW(nullptr), model);
    TrayIcon icon;
    icon.exe = L"C:\\Apps\\Chat.exe";
    TrayPanelTestAccess::ConfigureOneIcon(panel, icon);
    int cancels = 0, drops = 0;
    panel.onMenuBarDragCancel = [&] { ++cancels; };
    panel.onMenuBarDrop = [&](const TrayIcon&, POINT) {
        ++drops;
        return true;
    };

    TrayPanelTestAccess::Send(panel, WM_LBUTTONDOWN, MK_LBUTTON, {20, 20});
    TrayPanelTestAccess::Send(panel, WM_MOUSEMOVE, MK_LBUTTON, {20 + GetSystemMetrics(SM_CXDRAG) + 1, 20});
    TrayPanelTestAccess::Send(panel, WM_RBUTTONDOWN, MK_LBUTTON | MK_RBUTTON, {80, 20});
    EXPECT_EQ(cancels, 1);
    EXPECT_EQ(GetCapture(), nullptr);
    TrayPanelTestAccess::Send(panel, WM_RBUTTONUP, 0, {80, 20});
    EXPECT_EQ(drops, 0);
}

TEST(TrayInteractionTest, SourceIconExitCancelsActiveDragWithoutReorderingPanel)
{
    TrayModel model(nullptr, WM_APP);
    TrayPanel panel(GetModuleHandleW(nullptr), model);
    TrayIcon icon;
    icon.exe = L"C:\\Apps\\Chat.exe";
    icon.hostKey = L"test-icon";
    TrayPanelTestAccess::ConfigureOneIcon(panel, icon);
    TrayPanelTestAccess::Show(panel);
    int cancels = 0, drops = 0;
    panel.onMenuBarDragCancel = [&] { ++cancels; };
    panel.onMenuBarDrop = [&](const TrayIcon&, POINT) {
        ++drops;
        return true;
    };

    TrayPanelTestAccess::Send(panel, WM_LBUTTONDOWN, MK_LBUTTON, {20, 20});
    TrayPanelTestAccess::Send(panel, WM_MOUSEMOVE, MK_LBUTTON, {20 + GetSystemMetrics(SM_CXDRAG) + 1, 20});
    panel.Refresh();

    EXPECT_EQ(cancels, 1);
    EXPECT_EQ(GetCapture(), nullptr);
    TrayPanelTestAccess::Send(panel, WM_LBUTTONUP, 0, {180, 5});
    EXPECT_EQ(drops, 0);
}

TEST(TrayInteractionTest, TrayIconSmallMotionDoesNotDrop)
{
    TrayModel model(nullptr, WM_APP);
    TrayPanel panel(GetModuleHandleW(nullptr), model);
    TrayIcon icon;
    icon.tip = L"Unidentified test icon";
    TrayPanelTestAccess::ConfigureOneIcon(panel, icon);

    int drops = 0;
    panel.onMenuBarDrop = [&](const TrayIcon&, POINT) {
        ++drops;
        return true;
    };
    TrayPanelTestAccess::Send(panel, WM_LBUTTONDOWN, MK_LBUTTON, {20, 20});
    TrayPanelTestAccess::Send(panel, WM_MOUSEMOVE, MK_LBUTTON, {22, 22});
    TrayPanelTestAccess::Send(panel, WM_LBUTTONUP, 0, {22, 22});

    EXPECT_EQ(drops, 0) << "an ordinary click inside the drag threshold never pins an app";
    EXPECT_EQ(GetCapture(), nullptr);
}

TEST(TrayInteractionTest, TaskbarVisibilityAndExitRestore)
{
    TaskbarVisibility visibility;
    EXPECT_FALSE(visibility.ShouldHide()) << "system taskbar stays visible when user has not hidden it";
    visibility.hidden = true;
    EXPECT_TRUE(visibility.ShouldHide()) << "user hide setting applies without active click";
    ++visibility.reveals;
    EXPECT_FALSE(visibility.ShouldHide()) << "timer/settings/hook must not hide during a click";
    ++visibility.reveals;
    --visibility.reveals;
    EXPECT_FALSE(visibility.ShouldHide()) << "nested reveal cannot hide an outer click";
    --visibility.reveals;
    EXPECT_TRUE(visibility.ShouldHide()) << "last reveal returns to user hide setting";

    std::latch revealed(1), finish(1);
    std::thread worker([&] {
        ++visibility.reveals;
        revealed.count_down();
        finish.wait();
        --visibility.reveals;
    });
    revealed.wait();
    for (int i = 0; i < 2000; ++i)
        EXPECT_FALSE(visibility.ShouldHide()) << "periodic UI checks remain suppressed while worker holds reveal";
    visibility.stopping = true;
    finish.count_down();
    worker.join();
    EXPECT_FALSE(visibility.ShouldHide()) << "exit restoration wins when the final click completes";
    visibility.hidden = false;
    EXPECT_FALSE(visibility.ShouldHide()) << "turning user hide setting off is preserved";
}

} // namespace

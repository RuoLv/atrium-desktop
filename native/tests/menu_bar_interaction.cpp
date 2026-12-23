#include "ui/menu_bar.h"

#include "shell/tray_model.h"

#include <gtest/gtest.h>

#include <cmath>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace atrium {

struct MenuBarTestAccess {
    static void ConfigureHiddenLayout(MenuBar& bar, const std::vector<std::wstring>& items, const std::wstring& ime = L"")
    {
        bar.on_ = true;
        bar.scale_ = 1.0f;
        bar.rect_ = RECT{-4000, -4000, -2720, -3976};
        bar.shownItems_ = items;
        bar.ime_ = ime;
        bar.clock_ = L"12:00";
        bar.surface_.Move(bar.rect_, true);
        bar.Layout();
    }

    static HWND Hwnd(const MenuBar& bar) { return bar.surface_.Hwnd(); }
    static int Pressed(const MenuBar& bar) { return bar.pressed_; }
    static void CallApplyBackdrop(MenuBar& bar) { bar.ApplyBackdrop(); }
    static size_t AppSlotCount(const MenuBar& bar) { return bar.appSlots_.size(); }
    static size_t AppIconCount(const MenuBar& bar) { return bar.appIcons_.size(); }

    static void ConfigureApps(MenuBar& bar, const std::vector<PinnedApp>& apps, bool runningOnly = true)
    {
        bar.appIdentity = [](const PinnedApp& app) { return std::pair{app.path, std::wstring{}}; };
        bar.trayIconsFor = [](const std::wstring& exe, const std::wstring&) {
            auto icon = std::make_shared<TrayIcon>();
            icon->exe = exe;
            icon->tip = exe;
            icon->recordId = L"test:" + exe;
            return std::vector<std::shared_ptr<const TrayIcon>>{std::move(icon)};
        };
        bar.Apply(false, MenuBarStyle::Light, {}, apps, false, MenuBarVisibility{}, runningOnly);
        ConfigureHiddenLayout(bar, {});
        bar.shown_ = true;
        bar.Layout();
    }

    // Apps with no live tray icons (not running), for the always-shown shortcut mode.
    static void ConfigureAppsWithoutTray(MenuBar& bar, const std::vector<PinnedApp>& apps, bool runningOnly)
    {
        bar.appIdentity = [](const PinnedApp& app) { return std::pair{app.path, std::wstring{}}; };
        bar.trayIconsFor = [](const std::wstring&, const std::wstring&) { return std::vector<std::shared_ptr<const TrayIcon>>{}; };
        bar.Apply(false, MenuBarStyle::Light, {}, apps, false, MenuBarVisibility{}, runningOnly);
        ConfigureHiddenLayout(bar, {});
        bar.shown_ = true;
        bar.Layout();
    }

    static void ApplyRunningOnly(MenuBar& bar, const std::vector<std::wstring>& items, const std::vector<PinnedApp>& apps, bool runningOnly)
    {
        bar.Apply(false, MenuBarStyle::Light, items, apps, false, MenuBarVisibility{}, runningOnly);
        ConfigureHiddenLayout(bar, items);
    }

    static bool HasItem(const MenuBar& bar, const std::wstring& key)
    {
        return std::ranges::any_of(bar.items_, [&](const MenuBar::Item& item) { return item.key == key; });
    }

    static std::vector<std::wstring> AppOrder(const MenuBar& bar)
    {
        std::vector<std::wstring> names;
        names.reserve(bar.apps_.size());
        for (const PinnedApp& app : bar.apps_)
            names.push_back(app.name);
        return names;
    }

    static POINT ItemCenterScreen(const MenuBar& bar, const std::wstring& key)
    {
        for (const MenuBar::Item& it : bar.items_) {
            if (it.key == key) {
                const float cxDip = (it.left + it.right) * 0.5f;
                const float cyDip = 12.0f;
                return POINT{bar.rect_.left + static_cast<LONG>(std::lround(cxDip * bar.scale_)),
                             bar.rect_.top + static_cast<LONG>(std::lround(cyDip * bar.scale_))};
            }
        }
        return POINT{bar.rect_.left - 10, bar.rect_.top - 10};
    }

    static LPARAM ScreenToClientLParam(const MenuBar& bar, POINT screenPt)
    {
        const LONG x = screenPt.x - bar.rect_.left;
        const LONG y = screenPt.y - bar.rect_.top;
        return MAKELPARAM(x, y);
    }

    static void SetImeAndRelayout(MenuBar& bar, const std::wstring& ime)
    {
        bar.ime_ = ime;
        bar.Layout();
    }

    static void SetShownItemsAndRelayout(MenuBar& bar, const std::vector<std::wstring>& items)
    {
        bar.shownItems_ = items;
        bar.Layout();
    }

    static void CheckStatusSpacing(MenuBar& bar, float scale)
    {
        bar.rect_ = {0, 0, 1440, LONG(24 * scale)};
        bar.scale_ = scale;
        bar.shownItems_ = {L"ime", L"bluetooth", L"control"};
        bar.ime_ = L"a";
        bar.btPresent_ = true;
        // Equal canvases with different transparent insets and different aspect ratios.
        for (int width : {12, 6}) {
            std::vector<uint8_t> pixels(24 * 24 * 4);
            for (int y = 8; y < 16; ++y) {
                for (int x = 4; x < 4 + width; ++x) {
                    const int offset = (y * 24 + x) * 4;
                    pixels[offset + 2] = pixels[offset + 3] = 255;
                }
            }
            bar.apps_.emplace_back();
            bar.appIcons_.emplace_back(24, 24, std::move(pixels));
        }
        bar.SyncAppSlots();
        bar.Layout();
        ASSERT_EQ(bar.items_.size(), 5u);
        ASSERT_EQ(bar.slotBitmapCache_.size(), 2u);
        // App marks: the circle keyline's height; a mark wider than the 16 box takes the 24 one.
        for (const auto& cache : bar.slotBitmapCache_) {
            EXPECT_FLOAT_EQ(cache.height, 14.f);
            EXPECT_FALSE(cache.mask.Empty());
        }
        EXPECT_FLOAT_EQ(bar.slotBitmapCache_[0].width, 21.f);
        EXPECT_FLOAT_EQ(bar.slotBitmapCache_[1].width, 10.5f);
        // Each entry is its ink and 8 either side: control 14, Bluetooth (its path 10 of the grid at the small
        // size's scale, plus the stroke), the widest input method letter, then the two marks.
        const float contents[] = {14, 10 * (14 - 1.5f) / 18 + 1.5f, 0, 10.5f, 21};
        for (size_t i = 0; i < bar.items_.size(); ++i) {
            const auto& item = bar.items_[i];
            if (i == 2)
                EXPECT_TRUE(item.right - item.left > 16 + 10 && item.right - item.left < 16 + 12) << "the input method: about 11 of ink";
            else
                EXPECT_NEAR(item.right - item.left - contents[i], 16, 0.001f);
            if (i > 0)
                EXPECT_FLOAT_EQ(item.right, bar.items_[i - 1].left);
        }
        const auto initial = bar.items_;
        for (const auto* glyph : {L"\u4E2D", L"A", L"a", L"\u3042", L"\uAC00"}) {
            SetImeAndRelayout(bar, glyph);
            ASSERT_EQ(bar.items_.size(), initial.size());
            for (size_t i = 0; i < initial.size(); ++i) {
                EXPECT_EQ(bar.items_[i].key, initial[i].key);
                EXPECT_FLOAT_EQ(bar.items_[i].left, initial[i].left);
                EXPECT_FLOAT_EQ(bar.items_[i].right, initial[i].right);
            }
        }

        bar.shownItems_.emplace_back(L"clock");
        bar.clock_ = L"12:01";
        bar.Layout();
        const float start = bar.items_.back().left;
        bar.clock_ = L"12:08";
        bar.Layout();
        EXPECT_FLOAT_EQ(bar.items_.back().left, start);

        bar.shownItems_ = {L"clock", L"battery", L"weather"};
        bar.status_.battery = true;
        bar.status_.batteryPercent = 100;
        bar.weather_.ok = true;
        bar.weather_.temp = 11;
        bar.Layout();
        EXPECT_FLOAT_EQ(bar.items_.front().right, 1440 / scale - 8) << "the clock ends kEdge from the screen's edge";
        for (const auto& item : bar.items_)
            if (!item.key.starts_with(L"#app:"))
                EXPECT_GT(item.text, 0) << "the clock, the charge and the temperature measure their text";
    }

    static bool HasWeatherSource(const MenuBar& bar) { return bar.weatherSource_ != nullptr; }
    static bool HasRadioThread(const MenuBar& bar) { return bar.radioThread_.joinable(); }
    static void CallUpdateSources(MenuBar& bar) { bar.UpdateSources(); }
};

namespace {

struct CaptureStealerWindow {
    HWND hwnd = nullptr;
    ATOM atom = 0;
    HINSTANCE instance = GetModuleHandleW(nullptr);

    CaptureStealerWindow()
    {
        WNDCLASSEXW wc{sizeof(wc)};
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = instance;
        wc.lpszClassName = L"AtriumCaptureStealerTest";
        atom = RegisterClassExW(&wc);
        hwnd = CreateWindowExW(WS_EX_TOOLWINDOW, wc.lpszClassName, L"", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, instance, nullptr);
    }

    ~CaptureStealerWindow()
    {
        if (hwnd)
            DestroyWindow(hwnd);
        if (atom)
            UnregisterClassW(reinterpret_cast<LPCWSTR>(static_cast<ULONG_PTR>(atom)), instance);
    }

    CaptureStealerWindow(const CaptureStealerWindow&) = delete;
    CaptureStealerWindow& operator=(const CaptureStealerWindow&) = delete;
};

} // namespace

TEST(MenuBarInteractionTest, StatusSpacingFollowsVisibleBoundsAcrossScales)
{
    for (float scale : {1.f, 2.25f, 3.f}) {
        MenuBar bar(GetModuleHandleW(nullptr), {}, false);
        MenuBarTestAccess::CheckStatusSpacing(bar, scale);
    }
}

TEST(MenuBarInteractionTest, TemplateRemovesTileKeepsInteriorAndSource)
{
    // White ring on a green tile. Its middle must still show the glass.
    std::vector<uint8_t> pixels(16 * 16 * 4, 255);
    for (int y = 0; y < 16; ++y)
        for (int x = 0; x < 16; ++x)
            if (x < 3 || y < 4 || x >= 13 || y >= 12 || (x >= 6 && x < 10 && y >= 6 && y < 10))
                pixels[(y * 16 + x) * 4] = pixels[(y * 16 + x) * 4 + 2] = 0;
    const IconImage source(16, 16, pixels);
    const IconImage mask = MenuBarMask(source);
    EXPECT_EQ(source.Bytes(), pixels);
    ASSERT_EQ(mask.width, 10);
    ASSERT_EQ(mask.height, 8);
    EXPECT_EQ(mask.Bytes()[3], 255);
    EXPECT_EQ(mask.Bytes()[(4 * 10 + 5) * 4 + 3], 0);
}

TEST(MenuBarInteractionTest, TemplatePreservesSilhouettesAndTrimsPadding)
{
    EXPECT_TRUE(MenuBarMask({}).Empty());
    EXPECT_TRUE(MenuBarMask(IconImage(16, 16, std::vector<uint8_t>(16 * 16 * 4))).Empty());
    const IconImage white(8, 8, std::vector<uint8_t>(8 * 8 * 4, 255));
    const auto solid = MenuBarMask(white);
    ASSERT_FALSE(solid.Empty());
    EXPECT_EQ(solid.Bytes()[3], 255);
    std::vector<uint8_t> p(16 * 16 * 4);
    for (int i = 4; i < 12; ++i)
        p[(i * 16 + i) * 4 + 3] = 255;
    const auto diagonal = MenuBarMask(IconImage(16, 16, std::move(p)));
    ASSERT_EQ(diagonal.width, 8);
    ASSERT_EQ(diagonal.height, 8);
    EXPECT_EQ(diagonal.Bytes()[3], 255);
    EXPECT_EQ(diagonal.Bytes()[7], 0);
}

TEST(MenuBarInteractionTest, DisabledAppBarCannotInterceptClicksAfterShellReshow)
{
    MenuBar bar(GetModuleHandleW(nullptr), L"disconnected-test-display", false);
    MenuBarTestAccess::ConfigureHiddenLayout(bar, {L"clock"});
    MenuBarTestAccess::CallApplyBackdrop(bar);
    const HWND hwnd = MenuBarTestAccess::Hwnd(bar);
    ASSERT_NE(hwnd, nullptr);
    bar.Apply(false, MenuBarStyle::Light, {L"clock"}, {}, false);
    ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    EXPECT_FALSE(IsWindowVisible(hwnd));
    SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    EXPECT_FALSE(IsWindowVisible(hwnd));
    const HRGN region = CreateRectRgn(0, 0, 0, 0);
    ASSERT_NE(region, nullptr);
    EXPECT_EQ(GetWindowRgn(hwnd, region), NULLREGION);
    ShowWindow(hwnd, SW_HIDE);
    bar.Apply(true, MenuBarStyle::Light, {L"clock"}, {}, false);
    EXPECT_NE(GetWindowRgn(hwnd, region), NULLREGION);
    DeleteObject(region);
}

TEST(MenuBarInteractionTest, LeftClickSurvivesReleaseCaptureSynchronously)
{
    MenuBar bar(GetModuleHandleW(nullptr));
    ASSERT_NE(MenuBarTestAccess::Hwnd(bar), nullptr);
    MenuBarTestAccess::ConfigureHiddenLayout(bar, {L"settings", L"clock"});

    int clockClicks = 0;
    bar.onClock = [&](RECT, RECT) { ++clockClicks; };

    const POINT clockPt = MenuBarTestAccess::ItemCenterScreen(bar, L"#clock");
    const LPARAM lp = MenuBarTestAccess::ScreenToClientLParam(bar, clockPt);
    SendMessageW(MenuBarTestAccess::Hwnd(bar), WM_LBUTTONDOWN, MK_LBUTTON, lp);
    EXPECT_EQ(GetCapture(), MenuBarTestAccess::Hwnd(bar));
    EXPECT_GE(MenuBarTestAccess::Pressed(bar), 0);

    SendMessageW(MenuBarTestAccess::Hwnd(bar), WM_LBUTTONUP, 0, lp);
    EXPECT_EQ(clockClicks, 1);
    EXPECT_EQ(GetCapture(), nullptr);
    EXPECT_EQ(MenuBarTestAccess::Pressed(bar), -1);
}

TEST(MenuBarInteractionTest, ExternalCaptureLossCancelsPendingClick)
{
    MenuBar bar(GetModuleHandleW(nullptr));
    ASSERT_NE(MenuBarTestAccess::Hwnd(bar), nullptr);
    MenuBarTestAccess::ConfigureHiddenLayout(bar, {L"settings", L"clock"});

    int clockClicks = 0;
    bar.onClock = [&](RECT, RECT) { ++clockClicks; };

    const POINT clockPt = MenuBarTestAccess::ItemCenterScreen(bar, L"#clock");
    const LPARAM lp = MenuBarTestAccess::ScreenToClientLParam(bar, clockPt);
    SendMessageW(MenuBarTestAccess::Hwnd(bar), WM_LBUTTONDOWN, MK_LBUTTON, lp);
    ASSERT_EQ(GetCapture(), MenuBarTestAccess::Hwnd(bar));

    CaptureStealerWindow stealer;
    ASSERT_NE(stealer.hwnd, nullptr);
    SetCapture(stealer.hwnd);
    EXPECT_EQ(MenuBarTestAccess::Pressed(bar), -1);

    ReleaseCapture();
    SendMessageW(MenuBarTestAccess::Hwnd(bar), WM_LBUTTONUP, 0, lp);
    EXPECT_EQ(clockClicks, 0);
}

TEST(MenuBarInteractionTest, RelayoutDuringCaptureRevalidatesShiftedAndRemovedItems)
{
    MenuBar bar(GetModuleHandleW(nullptr));
    ASSERT_NE(MenuBarTestAccess::Hwnd(bar), nullptr);
    MenuBarTestAccess::ConfigureHiddenLayout(bar, {L"ime", L"clock"}, L"EN");

    int imeClicks = 0;
    bar.onIme = [&] { ++imeClicks; };

    const int beforePressed = MenuBarTestAccess::Pressed(bar);
    EXPECT_EQ(beforePressed, -1);
    const POINT oldImePt = MenuBarTestAccess::ItemCenterScreen(bar, L"#ime");
    SendMessageW(MenuBarTestAccess::Hwnd(bar), WM_LBUTTONDOWN, MK_LBUTTON, MenuBarTestAccess::ScreenToClientLParam(bar, oldImePt));
    const int pressedBeforeShift = MenuBarTestAccess::Pressed(bar);
    ASSERT_GE(pressedBeforeShift, 0);

    // Insert a left-side item ("settings") and a right-side item ("control") so #ime changes both index and x-coordinate mid-press.
    MenuBarTestAccess::SetShownItemsAndRelayout(bar, {L"settings", L"control", L"ime", L"clock"});
    const int pressedAfterShift = MenuBarTestAccess::Pressed(bar);
    const POINT newImePt = MenuBarTestAccess::ItemCenterScreen(bar, L"#ime");
    EXPECT_NE(pressedAfterShift, pressedBeforeShift);
    EXPECT_NE(newImePt.x, oldImePt.x);

    SendMessageW(MenuBarTestAccess::Hwnd(bar), WM_LBUTTONUP, 0, MenuBarTestAccess::ScreenToClientLParam(bar, newImePt));
    EXPECT_EQ(imeClicks, 1);

    // Press #ime, then remove #ime during capture before releasing.
    SendMessageW(MenuBarTestAccess::Hwnd(bar), WM_LBUTTONDOWN, MK_LBUTTON, MenuBarTestAccess::ScreenToClientLParam(bar, newImePt));
    EXPECT_GE(MenuBarTestAccess::Pressed(bar), 0);
    MenuBarTestAccess::SetImeAndRelayout(bar, L"");
    EXPECT_EQ(MenuBarTestAccess::Pressed(bar), -1);
    SendMessageW(MenuBarTestAccess::Hwnd(bar), WM_LBUTTONUP, 0, MenuBarTestAccess::ScreenToClientLParam(bar, newImePt));
    EXPECT_EQ(imeClicks, 1);
}

TEST(MenuBarInteractionTest, DestructorReleasesActiveCapture)
{
    HWND hwnd = nullptr;
    {
        MenuBar bar(GetModuleHandleW(nullptr));
        hwnd = MenuBarTestAccess::Hwnd(bar);
        ASSERT_NE(hwnd, nullptr);
        MenuBarTestAccess::ConfigureHiddenLayout(bar, {L"clock"});
        const POINT clockPt = MenuBarTestAccess::ItemCenterScreen(bar, L"#clock");
        SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, MenuBarTestAccess::ScreenToClientLParam(bar, clockPt));
        ASSERT_EQ(GetCapture(), hwnd);
    }
    EXPECT_EQ(GetCapture(), nullptr);
}

TEST(MenuBarInteractionTest, DropInsertionUsesVisualMidpointsAndAppIndices)
{
    const std::vector<float> centers{100.f, 130.f, 160.f};
    EXPECT_EQ(MenuBarInsertSlot({}, 100.f), 0u) << "an empty app area has one insertion gap";
    EXPECT_EQ(MenuBarInsertSlot(centers, 80.f), 0u) << "before the first icon inserts at the front";
    EXPECT_EQ(MenuBarInsertSlot(centers, 115.f), 1u) << "past the first midpoint inserts before the second icon";
    EXPECT_EQ(MenuBarInsertSlot(centers, 180.f), 3u) << "after the last icon inserts at the end";

    const std::vector<size_t> visualApps{0, 1, 2};
    EXPECT_EQ(MenuBarAppDropIndex(visualApps, 0, 3), 0u);
    EXPECT_EQ(MenuBarAppDropIndex(visualApps, 3, 3), 3u);
    const std::vector<size_t> withoutFirst{1, 2};
    EXPECT_EQ(MenuBarAppDropIndex(withoutFirst, 0, 3, 0), 0u) << "moving the first app onto its own leading edge is a no-op";
    EXPECT_EQ(MenuBarAppDropIndex(withoutFirst, 1, 3, 0), 1u) << "the target is measured after removing the moving app";
    EXPECT_EQ(MenuBarAppDropIndex(withoutFirst, 2, 3, 0), 2u) << "moving the first app after the last puts it at the final index";
    const std::vector<size_t> withoutLast{0, 1};
    EXPECT_EQ(MenuBarAppDropIndex(withoutLast, 0, 3, 2), 0u) << "moving the last app to the front uses index zero";
}

TEST(MenuBarInteractionTest, DropInsertionSkipsOtherInstancesOfTheMovingApp)
{
    const std::vector<size_t> visualAppsAfterLiftingOneSlot{0, 1, 1, 2};
    EXPECT_EQ(MenuBarAppDropIndex(visualAppsAfterLiftingOneSlot, 0, 3, 0), 0u);
    EXPECT_EQ(MenuBarAppDropIndex(visualAppsAfterLiftingOneSlot, 1, 3, 0), 0u)
        << "a gap beside another instance of the same app does not invent a new position";
    EXPECT_EQ(MenuBarAppDropIndex(visualAppsAfterLiftingOneSlot, 3, 3, 0), 1u);
    EXPECT_EQ(MenuBarAppDropIndex(visualAppsAfterLiftingOneSlot, 4, 3, 0), 2u);
    EXPECT_EQ(MenuBarAppDropIndex({}, 0, 2, 1), 1u) << "with no visible anchor, the moving pin keeps its old index";
    const std::vector<size_t> onlySameAppInstances{1, 1};
    EXPECT_EQ(MenuBarAppDropIndex(onlySameAppInstances, 0, 2, 1), 1u);
    EXPECT_EQ(MenuBarAppDropIndex(onlySameAppInstances, 2, 2, 1), 1u);
}

TEST(MenuBarInteractionTest, ReorderMovesTheWholePinWithoutDuplicatingIt)
{
    std::vector<PinnedApp> apps(3);
    apps[0].name = L"A";
    apps[1].name = L"B";
    apps[2].name = L"C";

    ASSERT_TRUE(MoveMenuBarApp(apps, 0, 2));
    EXPECT_EQ(apps[0].name, L"B");
    EXPECT_EQ(apps[1].name, L"C");
    EXPECT_EQ(apps[2].name, L"A");
    ASSERT_TRUE(MoveMenuBarApp(apps, 2, 0));
    EXPECT_EQ(apps[0].name, L"A");
    EXPECT_EQ(apps[1].name, L"B");
    EXPECT_EQ(apps[2].name, L"C");
    EXPECT_FALSE(MoveMenuBarApp(apps, 3, 0)) << "a stale dragged index cannot mutate the settings";
    EXPECT_FALSE(MoveMenuBarApp(apps, 0, 3)) << "the final index must name an existing app slot";
}

TEST(MenuBarInteractionTest, DragOverlayFollowsScreenPointerAndCancelHidesIt)
{
    MenuBarDragOverlay overlay(GetModuleHandleW(nullptr));
    TrayIcon icon;
    icon.image = std::make_shared<IconImage>(1, 1, std::vector<uint8_t>{255, 255, 255, 255});

    overlay.Show(icon, POINT{-3000, -3000});
    EXPECT_TRUE(overlay.Visible());
    EXPECT_EQ(overlay.Center().x, -3000);
    EXPECT_EQ(overlay.Center().y, -3000);
    overlay.Move(POINT{-2980, -2990});
    EXPECT_EQ(overlay.Center().x, -2980);
    EXPECT_EQ(overlay.Center().y, -2990);
    overlay.Drop(POINT{-2970, -2980});
    overlay.Cancel();
    EXPECT_FALSE(overlay.Visible());
}

TEST(MenuBarInteractionTest, ExternalDragShowsAInsertionHoleWithoutMovingSystemEntries)
{
    MenuBar bar(GetModuleHandleW(nullptr));
    std::vector<PinnedApp> apps(3);
    apps[0].name = L"A", apps[0].path = L"C:\\Apps\\A.exe";
    apps[1].name = L"B", apps[1].path = L"C:\\Apps\\B.exe";
    apps[2].name = L"C", apps[2].path = L"C:\\Apps\\C.exe";
    MenuBarTestAccess::ConfigureApps(bar, apps);
    MenuBarTestAccess::SetShownItemsAndRelayout(bar, {L"tray", L"clock"});

    const POINT a = MenuBarTestAccess::ItemCenterScreen(bar, L"#app:0");
    const POINT c = MenuBarTestAccess::ItemCenterScreen(bar, L"#app:2");
    const RECT trayBefore = bar.EntryRect(L"#tray");
    const RECT clockBefore = bar.EntryRect(L"#clock");

    auto first = bar.TrackAppDrop(POINT{a.x - 8, a.y});
    ASSERT_TRUE(first.has_value());
    if (!first)
        return;
    EXPECT_EQ(first->appIndex, 0u);
    EXPECT_TRUE(MenuBarTestAccess::HasItem(bar, L"#app-hole"));
    EXPECT_EQ(MenuBarTestAccess::ItemCenterScreen(bar, L"#app-hole").x, a.x - 30);
    EXPECT_EQ(MenuBarTestAccess::ItemCenterScreen(bar, L"#app:0").x, a.x) << "a leading hole extends into the free space on its left";
    EXPECT_EQ(bar.EntryRect(L"#tray").left, trayBefore.left);
    EXPECT_EQ(bar.EntryRect(L"#clock").left, clockBefore.left) << "system entries never join app reordering";

    auto last = bar.TrackAppDrop(c);
    ASSERT_TRUE(last.has_value());
    if (!last)
        return;
    EXPECT_EQ(last->appIndex, 3u) << "the original icon midpoints remain stable while the hole is visible";
    auto taken = bar.TakeAppDrop(c);
    ASSERT_TRUE(taken.has_value());
    if (!taken)
        return;
    EXPECT_EQ(taken->appIndex, 3u);
    bar.Apply(true, MenuBarStyle::Light, {L"tray", L"clock"}, apps, false);
    EXPECT_FALSE(MenuBarTestAccess::HasItem(bar, L"#app-hole"));
}

TEST(MenuBarInteractionTest, KeptAppsStayAsShortcutsUnlessRunningOnly)
{
    MenuBar bar(GetModuleHandleW(nullptr));
    std::vector<PinnedApp> apps{{L"Notepad", L"C:\\Windows\\notepad.exe", L"", L""}};
    std::wstring opened;
    bar.onApp = [&](const PinnedApp& app) { opened = app.name; };
    MenuBarTestAccess::ConfigureAppsWithoutTray(bar, apps, false);

    EXPECT_EQ(MenuBarTestAccess::AppSlotCount(bar), 1u) << "a kept app without a tray icon still has its slot";
    EXPECT_TRUE(MenuBarTestAccess::HasItem(bar, L"#app:0"));

    const POINT app = MenuBarTestAccess::ItemCenterScreen(bar, L"#app:0");
    const LPARAM lp = MenuBarTestAccess::ScreenToClientLParam(bar, app);
    SendMessageW(MenuBarTestAccess::Hwnd(bar), WM_LBUTTONDOWN, MK_LBUTTON, lp);
    SendMessageW(MenuBarTestAccess::Hwnd(bar), WM_LBUTTONUP, 0, lp);
    EXPECT_EQ(opened, L"Notepad") << "clicking a kept app that is not running starts it";

    MenuBarTestAccess::ApplyRunningOnly(bar, {L"clock"}, apps, true);
    EXPECT_EQ(MenuBarTestAccess::AppSlotCount(bar), 0u);
    EXPECT_FALSE(MenuBarTestAccess::HasItem(bar, L"#app:0")) << "running-only keeps no slot for an app without a tray icon";
}

TEST(MenuBarInteractionTest, DraggingKeptAppReordersOnReleaseWithoutClicking)
{
    MenuBar bar(GetModuleHandleW(nullptr));
    std::vector<PinnedApp> apps(3);
    apps[0].name = L"A", apps[0].path = L"C:\\Apps\\A.exe";
    apps[1].name = L"B", apps[1].path = L"C:\\Apps\\B.exe";
    apps[2].name = L"C", apps[2].path = L"C:\\Apps\\C.exe";
    MenuBarTestAccess::ConfigureApps(bar, apps);

    int clicks = 0, reorders = 0;
    size_t from = 99, to = 99;
    bar.onTrayClick = [&](const TrayIcon&, RECT, bool) { ++clicks; };
    bar.onAppReorder = [&](size_t source, size_t target) {
        ++reorders;
        from = source, to = target;
        std::vector<PinnedApp> next = apps;
        MoveMenuBarApp(next, source, target);
        bar.Apply(true, MenuBarStyle::Light, {}, next, false);
        return true;
    };

    const POINT a = MenuBarTestAccess::ItemCenterScreen(bar, L"#app:0");
    const POINT c = MenuBarTestAccess::ItemCenterScreen(bar, L"#app:2");
    const LPARAM down = MenuBarTestAccess::ScreenToClientLParam(bar, a);
    SendMessageW(MenuBarTestAccess::Hwnd(bar), WM_LBUTTONDOWN, MK_LBUTTON, down);
    SendMessageW(MenuBarTestAccess::Hwnd(bar), WM_MOUSEMOVE, MK_LBUTTON, MenuBarTestAccess::ScreenToClientLParam(bar, c));
    EXPECT_TRUE(MenuBarTestAccess::HasItem(bar, L"#app-hole"));
    EXPECT_FALSE(MenuBarTestAccess::HasItem(bar, L"#app:0")) << "the lifted icon is represented by the ghost, not painted twice";
    EXPECT_EQ(reorders, 0);

    SendMessageW(MenuBarTestAccess::Hwnd(bar), WM_LBUTTONUP, 0, MenuBarTestAccess::ScreenToClientLParam(bar, c));
    EXPECT_EQ(reorders, 1);
    EXPECT_EQ(from, 0u);
    EXPECT_EQ(to, 2u);
    EXPECT_EQ(clicks, 0);
    EXPECT_EQ(MenuBarTestAccess::AppOrder(bar), (std::vector<std::wstring>{L"B", L"C", L"A"}));
    EXPECT_FALSE(MenuBarTestAccess::HasItem(bar, L"#app-hole"));
    EXPECT_EQ(GetCapture(), nullptr);
}

TEST(MenuBarInteractionTest, SmallKeptAppMotionRemainsATrayClick)
{
    MenuBar bar(GetModuleHandleW(nullptr));
    PinnedApp app;
    app.name = L"A", app.path = L"C:\\Apps\\A.exe";
    MenuBarTestAccess::ConfigureApps(bar, {app});

    int clicks = 0, reorders = 0;
    bar.onTrayClick = [&](const TrayIcon&, RECT, bool right) { clicks += right ? 0 : 1; };
    bar.onAppReorder = [&](size_t, size_t) {
        ++reorders;
        return true;
    };
    const POINT a = MenuBarTestAccess::ItemCenterScreen(bar, L"#app:0");
    SendMessageW(MenuBarTestAccess::Hwnd(bar), WM_LBUTTONDOWN, MK_LBUTTON, MenuBarTestAccess::ScreenToClientLParam(bar, a));
    const POINT nearby{a.x + 2, a.y + 2};
    SendMessageW(MenuBarTestAccess::Hwnd(bar), WM_MOUSEMOVE, MK_LBUTTON, MenuBarTestAccess::ScreenToClientLParam(bar, nearby));
    SendMessageW(MenuBarTestAccess::Hwnd(bar), WM_LBUTTONUP, 0, MenuBarTestAccess::ScreenToClientLParam(bar, nearby));

    EXPECT_EQ(clicks, 1);
    EXPECT_EQ(reorders, 0);
    EXPECT_FALSE(MenuBarTestAccess::HasItem(bar, L"#app-hole"));
}

TEST(MenuBarInteractionTest, TrayChangeDuringAppDragCancelsGhostAndCapture)
{
    MenuBar bar(GetModuleHandleW(nullptr));
    std::vector<PinnedApp> apps(3);
    apps[0].name = L"A", apps[0].path = L"C:\\Apps\\A.exe";
    apps[1].name = L"B", apps[1].path = L"C:\\Apps\\B.exe";
    apps[2].name = L"C", apps[2].path = L"C:\\Apps\\C.exe";
    MenuBarTestAccess::ConfigureApps(bar, apps);
    int reorders = 0, clicks = 0;
    bar.onAppReorder = [&](size_t, size_t) {
        ++reorders;
        return true;
    };
    bar.onTrayClick = [&](const TrayIcon&, RECT, bool) { ++clicks; };

    const POINT a = MenuBarTestAccess::ItemCenterScreen(bar, L"#app:0");
    const POINT c = MenuBarTestAccess::ItemCenterScreen(bar, L"#app:2");
    SendMessageW(MenuBarTestAccess::Hwnd(bar), WM_LBUTTONDOWN, MK_LBUTTON, MenuBarTestAccess::ScreenToClientLParam(bar, a));
    SendMessageW(MenuBarTestAccess::Hwnd(bar), WM_MOUSEMOVE, MK_LBUTTON, MenuBarTestAccess::ScreenToClientLParam(bar, c));
    ASSERT_TRUE(SharedMenuBarDragOverlay().Following());

    bar.trayIconsFor = [](const std::wstring& exe, const std::wstring&) {
        std::vector<std::shared_ptr<const TrayIcon>> icons;
        if (exe == L"C:\\Apps\\A.exe")
            return icons;
        auto icon = std::make_shared<TrayIcon>();
        icon->exe = exe;
        icon->recordId = L"test:" + exe;
        icons.push_back(std::move(icon));
        return icons;
    };
    bar.TrayChanged();
    EXPECT_FALSE(SharedMenuBarDragOverlay().Visible()) << "a vanished source icon cannot leave a stranded drag layer";
    EXPECT_EQ(GetCapture(), nullptr);
    EXPECT_FALSE(MenuBarTestAccess::HasItem(bar, L"#app-hole"));

    SendMessageW(MenuBarTestAccess::Hwnd(bar), WM_LBUTTONUP, 0, MenuBarTestAccess::ScreenToClientLParam(bar, c));
    EXPECT_EQ(reorders, 0);
    EXPECT_EQ(clicks, 0);
}

TEST(MenuBarInteractionTest, KeptAppsShowOnlyWhileTheirTrayIconsExist)
{
    MenuBar bar(GetModuleHandleW(nullptr));
    std::shared_ptr<const TrayIcon> live;
    bar.trayIconsFor = [&](const std::wstring&, const std::wstring&) {
        std::vector<std::shared_ptr<const TrayIcon>> icons;
        if (live)
            icons.push_back(live);
        return icons;
    };

    PinnedApp app;
    app.name = L"Chat";
    app.path = L"C:\\Apps\\Chat.exe";
    bar.Apply(false, MenuBarStyle::Light, {}, {app}, false, MenuBarVisibility{}, true);
    EXPECT_EQ(MenuBarTestAccess::AppIconCount(bar), 0u) << "an inactive bar should not start loading shell icons";
    EXPECT_EQ(MenuBarTestAccess::AppSlotCount(bar), 0u) << "a pin without a running tray icon has no menu bar slot";

    auto icon = std::make_shared<TrayIcon>();
    icon->exe = app.path;
    icon->tip = L"Chat";
    live = icon;
    bar.TrayChanged();
    EXPECT_EQ(MenuBarTestAccess::AppSlotCount(bar), 1u) << "the live tray icon appears without changing the pin";

    live.reset();
    bar.TrayChanged();
    EXPECT_EQ(MenuBarTestAccess::AppSlotCount(bar), 0u) << "the menu bar slot disappears when the tray icon exits";

    live = icon;
    bar.TrayChanged();
    EXPECT_EQ(MenuBarTestAccess::AppSlotCount(bar), 1u) << "the same pin is restored when its tray icon returns";
}

TEST(MenuBarInteractionTest, ExternalDropInsertsAtTheChosenPinIndex)
{
    std::vector<PinnedApp> apps(2);
    apps[0].name = L"A", apps[0].path = L"C:\\Apps\\A.exe";
    apps[1].name = L"B", apps[1].path = L"C:\\Apps\\B.exe";
    PinnedApp pin;
    pin.name = L"New", pin.path = L"C:\\Apps\\New.exe";

    const auto identityOf = [](const PinnedApp& app) { return std::pair{app.path, std::wstring{}}; };
    const std::pair identity{pin.path, std::wstring{}};
    const MenuBarAppAnchor previous = identityOf(apps[0]), next = identityOf(apps[1]);
    MenuBarInsertChange insert(pin, previous, next, identity);
    insert.Apply(apps, identityOf);
    EXPECT_EQ(insert.PersistedResult(), MenuBarAppInsertResult::Added);
    ASSERT_EQ(apps.size(), 3u);
    EXPECT_EQ(apps[0].name, L"A");
    EXPECT_EQ(apps[1].name, L"New");
    EXPECT_EQ(apps[2].name, L"B");

    MenuBarInsertChange duplicate(pin, previous, next, identity);
    duplicate.Apply(apps, identityOf);
    EXPECT_EQ(duplicate.PersistedResult(), MenuBarAppInsertResult::Existing);
    EXPECT_EQ(apps.size(), 3u) << "dropping an already kept app never duplicates it";

    std::vector<PinnedApp> full(16);
    MenuBarInsertChange fullBar(pin, std::nullopt, std::nullopt, identity);
    fullBar.Apply(full, identityOf);
    EXPECT_EQ(fullBar.PersistedResult(), MenuBarAppInsertResult::Full);
    EXPECT_EQ(full.size(), 16u);
}

TEST(MenuBarInteractionTest, ReorderChangeMapsIdentitiesWhenSavedAndCurrentDiffer)
{
    const auto identityOf = [](const PinnedApp& app) { return std::pair{app.path, std::wstring{}}; };
    std::vector<PinnedApp> saved(3), current(2);
    saved[0].path = L"A", saved[1].path = L"B", saved[2].path = L"C";
    current[0].path = L"B", current[1].path = L"C";

    MenuBarReorderChange change({L"C", L""}, std::nullopt, std::pair{L"B", std::wstring{}});
    change.Apply(saved, identityOf);
    change.Apply(current, identityOf);

    ASSERT_TRUE(change.Moved());
    ASSERT_EQ(saved.size(), 3u);
    EXPECT_EQ(saved[0].path, L"A");
    EXPECT_EQ(saved[1].path, L"C") << "the numeric current index must not move B in the saved list";
    EXPECT_EQ(saved[2].path, L"B");
    ASSERT_EQ(current.size(), 2u);
    EXPECT_EQ(current[0].path, L"C");
    EXPECT_EQ(current[1].path, L"B");
}

TEST(MenuBarInteractionTest, InsertChangeKeepsPersistentResultSeparateFromCurrentPreview)
{
    const auto identityOf = [](const PinnedApp& app) { return std::pair{app.path, std::wstring{}}; };
    PinnedApp pin;
    pin.path = L"New";

    std::vector<PinnedApp> saved(16), current;
    MenuBarInsertChange fullOnDisk(pin, std::nullopt, std::nullopt, {L"New", L""});
    fullOnDisk.Apply(saved, identityOf);
    fullOnDisk.Apply(current, identityOf);
    EXPECT_EQ(fullOnDisk.PersistedResult(), MenuBarAppInsertResult::Full);
    EXPECT_TRUE(current.empty()) << "a later current=Added result must not overwrite saved=Full";

    saved.clear();
    current.resize(16);
    MenuBarInsertChange addedOnDisk(pin, std::nullopt, std::nullopt, {L"New", L""});
    addedOnDisk.Apply(saved, identityOf);
    addedOnDisk.Apply(current, identityOf);
    EXPECT_EQ(addedOnDisk.PersistedResult(), MenuBarAppInsertResult::Added);
    ASSERT_EQ(saved.size(), 1u);
    EXPECT_EQ(saved[0].path, L"New");
    EXPECT_EQ(current.size(), 16u) << "a full unsaved preview remains unchanged without changing the persistent success result";
}

TEST(MenuBarInteractionTest, TrayPackageFamilySurvivesAumidResolutionFailure)
{
    const std::pair<std::wstring, std::wstring> resolved{L"c:\\apps\\chat.exe", L""};
    const auto fallback = MenuBarIdentityWithPackageFamily(resolved, L"contoso.chat_abc123");
    EXPECT_EQ(fallback.second, L"contoso.chat_abc123");
    const std::pair<std::wstring, std::wstring> alreadyResolved{L"c:\\apps\\chat.exe", L"resolved.family_abc"};
    EXPECT_EQ(MenuBarIdentityWithPackageFamily(alreadyResolved, L"other.family_abc").second, L"resolved.family_abc");
}

TEST(MenuBarInteractionTest, PackageFamilyDeduplicatesPinsWithDifferentExePresence)
{
    const std::pair<std::wstring, std::wstring> packageOnly{L"", L"contoso.chat_abc123"};
    const std::pair<std::wstring, std::wstring> dragged{L"c:\\program files\\windowsapps\\contoso.chat_1.0.0.0_x64__abc123\\chat.exe", L"contoso.chat_abc123"};
    const std::pair<std::wstring, std::wstring> otherPackage{L"", L"contoso.other_abc123"};

    EXPECT_TRUE(SameMenuBarAppIdentity(packageOnly, dragged)) << "the package family matches even when only one pin has an exe";
    EXPECT_TRUE(SameMenuBarAppIdentity(dragged, packageOnly)) << "duplicate detection is symmetric";
    EXPECT_FALSE(SameMenuBarAppIdentity(packageOnly, otherPackage)) << "different packages remain distinct";
}

TEST(MenuBarInteractionTest, ResolveMenuBarDisplaysMatchesDockDisplayMode)
{
    auto* m1 = reinterpret_cast<HMONITOR>(uintptr_t(1));
    auto* m2 = reinterpret_cast<HMONITOR>(uintptr_t(2));
    auto* m3 = reinterpret_cast<HMONITOR>(uintptr_t(3));
    const std::vector<DisplayInfo> displays = {
        {m2, L"sec-left", RECT{-1920, 0, 0, 1080}, RECT{-1920, 0, 0, 1040}, false},
        {m1, L"primary", RECT{0, 0, 1920, 1080}, RECT{0, 0, 1920, 1040}, true},
        {m3, L"sec-right", RECT{1920, 0, 3840, 1080}, RECT{1920, 0, 3840, 1040}, false},
    };

    EXPECT_TRUE(ResolveMenuBarDisplays(false, displays, L"all", L"").empty());
    EXPECT_TRUE(ResolveMenuBarDisplays(true, {}, L"all", L"").empty());
    EXPECT_EQ(ResolveMenuBarDisplays(true, displays, L"primary", L"sec-left"), (std::vector<std::wstring>{L"primary"}));
    EXPECT_EQ(ResolveMenuBarDisplays(true, displays, L"fixed", L"sec-left"), (std::vector<std::wstring>{L"sec-left"}));
    EXPECT_EQ(ResolveMenuBarDisplays(true, displays, L"fixed", L"unplugged"), (std::vector<std::wstring>{L"primary"}));
    EXPECT_EQ(ResolveMenuBarDisplays(true, displays, L"fixed", L""), (std::vector<std::wstring>{L"primary"}));
    EXPECT_EQ(ResolveMenuBarDisplays(true, displays, L"all", L""), (std::vector<std::wstring>{L"primary", L"sec-left", L"sec-right"}));
    EXPECT_EQ(ResolveMenuBarDisplays(true, displays, L"follow", L""), (std::vector<std::wstring>{L"primary", L"sec-left", L"sec-right"}));

    const std::vector<DisplayInfo> single = {displays[1]};
    EXPECT_EQ(ResolveMenuBarDisplays(true, single, L"all", L""), (std::vector<std::wstring>{L"primary"}));
    EXPECT_EQ(ResolveMenuBarDisplays(true, single, L"follow", L""), (std::vector<std::wstring>{L"primary"}));
}

TEST(MenuBarInteractionTest, SecondaryMenuBarSkipsSourcesAndAcceptsPushedReadings)
{
    MenuBar secondary(GetModuleHandleW(nullptr), L"sec-display", false);
    EXPECT_EQ(secondary.DisplayOverride(), L"sec-display");
    EXPECT_FALSE(secondary.OwnsSources());
    MenuBarTestAccess::ConfigureHiddenLayout(secondary, {L"weather", L"bluetooth", L"clock"});
    MenuBarTestAccess::CallUpdateSources(secondary);
    EXPECT_FALSE(MenuBarTestAccess::HasWeatherSource(secondary));
    EXPECT_FALSE(MenuBarTestAccess::HasRadioThread(secondary));

    Weather w;
    w.ok = true;
    w.temp = 23.5f;
    w.code = 1;
    secondary.SetWeather(w);
    EXPECT_TRUE(secondary.CurrentWeather().ok);
    EXPECT_FLOAT_EQ(secondary.CurrentWeather().temp, 23.5f);

    secondary.SetRadio(true, true);
    EXPECT_TRUE(secondary.BtPresent());
    EXPECT_TRUE(secondary.BtOn());
}

TEST(MenuBarInkTest, VotesOnlyAcrossTheOccupiedRangeIncludingPartialCells)
{
    InkField field;
    EXPECT_FLOAT_EQ(field.DarkFraction(0, 10, 0.7f), 0.7f);
    field.w = 4;
    field.h = 2;
    field.cellX = 10;
    field.dark = {1, 1, 0, 0, 1, 0, 0, 0};
    EXPECT_FLOAT_EQ(field.DarkFraction(-5, 10, 0), 1);
    EXPECT_FLOAT_EQ(field.DarkFraction(5, 20, 0), 2.f / 3);
    EXPECT_FLOAT_EQ(field.DarkFraction(20, 48, 1), 0);
    EXPECT_FLOAT_EQ(field.DarkFraction(40, 48, 1), 1);
}

TEST(MenuBarInkTest, ReversingStatusFadeKeepsCurrentValueWithoutChangingPanelTiming)
{
    InkFade status{.durationMs = kStatusInkFadeMs};
    InkFade panel;
    for (auto* fade : {&status, &panel}) {
        fade->Target(0, 0);
        fade->Target(1, 10);
    }
    const float mid = status.Value(60);
    EXPECT_GT(mid, 0);
    EXPECT_LT(mid, 1);
    status.Target(0, 60);
    EXPECT_FLOAT_EQ(status.Value(60), mid);
    EXPECT_FALSE(status.Moving(60 + kStatusInkFadeMs));
    EXPECT_FLOAT_EQ(status.Value(60 + kStatusInkFadeMs), 0);
    EXPECT_TRUE(panel.Moving(60 + kStatusInkFadeMs));
}

TEST(MenuBarSlideTest, EaseOutSlideInFasterRetractAndInterruptibleMidFlight)
{
    MenuBarSlideState slide;
    bool finishedHide = false;
    const RECT seated{0, 0, 1920, 40};

    // Slide in: 0 -> 1 over 240 ms with cubic Ease Out (front-loaded progress).
    slide.BeginShow(100.0, true);
    EXPECT_TRUE(slide.Step(100.0, finishedHide));
    EXPECT_FALSE(finishedHide);
    EXPECT_FLOAT_EQ(slide.value, 0.f);
    {
        // Acrylic with no monitor above: rigid HWND parked fully above seated.top, content locked.
        const auto acrylic = slide.Frame(seated, false, false);
        EXPECT_EQ(acrylic.windowRect.top, -40);
        EXPECT_EQ(acrylic.windowRect.bottom, 0);
        EXPECT_EQ(acrylic.contentOffsetPx, 0);
        EXPECT_FLOAT_EQ(acrylic.contentAlpha, 1.f);
        EXPECT_FALSE(acrylic.reserveFullBuffer);

        // Acrylic with a stacked monitor above: stays pinned to seated.top so it never bleeds upward.
        const auto stacked = slide.Frame(seated, false, true);
        EXPECT_EQ(stacked.windowRect.top, 0);
        EXPECT_EQ(stacked.windowRect.bottom, 1);
        EXPECT_EQ(stacked.contentOffsetPx, -40);
        EXPECT_FLOAT_EQ(stacked.contentAlpha, 1.f);
        EXPECT_TRUE(stacked.reserveFullBuffer);

        // Transparent: HWND stays seated for backdrop ink sampling, content slides + fades in D2D.
        const auto transparent = slide.Frame(seated, true, false);
        EXPECT_EQ(transparent.windowRect.top, 0);
        EXPECT_EQ(transparent.windowRect.bottom, 40);
        EXPECT_EQ(transparent.contentOffsetPx, -40);
        EXPECT_FLOAT_EQ(transparent.contentAlpha, 0.f);
        EXPECT_FALSE(transparent.reserveFullBuffer);
    }

    EXPECT_TRUE(slide.Step(220.0, finishedHide)); // halfway in time: EaseOut(0.5) = 0.875 -> -5 px
    EXPECT_FALSE(finishedHide);
    EXPECT_NEAR(slide.value, 0.875f, 1e-4f);
    {
        const auto acrylic = slide.Frame(seated, false, false);
        EXPECT_EQ(acrylic.windowRect.top, -5);
        EXPECT_EQ(acrylic.windowRect.bottom, 35);
        EXPECT_EQ(acrylic.contentOffsetPx, 0);
        EXPECT_FLOAT_EQ(acrylic.contentAlpha, 1.f);

        const auto stacked = slide.Frame(seated, false, true);
        EXPECT_EQ(stacked.windowRect.top, 0);
        EXPECT_EQ(stacked.windowRect.bottom, 35);
        EXPECT_EQ(stacked.contentOffsetPx, -5);
    }

    EXPECT_FALSE(slide.Step(340.0, finishedHide));
    EXPECT_FALSE(finishedHide);
    EXPECT_FLOAT_EQ(slide.value, 1.f);
    {
        const auto settled = slide.Frame(seated, false, true);
        EXPECT_EQ(settled.windowRect.top, 0);
        EXPECT_EQ(settled.windowRect.bottom, 40);
        EXPECT_EQ(settled.contentOffsetPx, 0);
        EXPECT_FLOAT_EQ(settled.contentAlpha, 1.f);
        EXPECT_FALSE(settled.reserveFullBuffer);
    }

    // Retract: faster 160 ms Ease Out; interrupt mid-flight and reverse continuously without jumping.
    slide.BeginHide(500.0);
    EXPECT_TRUE(slide.Step(540.0, finishedHide)); // u = 0.25 -> 1 - EaseOut(0.25) = 0.421875
    EXPECT_FALSE(finishedHide);
    const float midRetract = slide.value;
    EXPECT_NEAR(midRetract, 0.421875f, 1e-4f);

    slide.BeginShow(540.0, true);
    EXPECT_TRUE(slide.Step(540.0, finishedHide));
    EXPECT_FLOAT_EQ(slide.value, midRetract); // continuous position at reversal
    EXPECT_TRUE(slide.Step(660.0, finishedHide));
    EXPECT_GT(slide.value, midRetract);
    EXPECT_FALSE(slide.Step(780.0, finishedHide));
    EXPECT_FLOAT_EQ(slide.value, 1.f);

    // Full retract completes and signals finishedHide.
    slide.BeginHide(1000.0);
    EXPECT_FALSE(slide.Step(1160.0, finishedHide));
    EXPECT_TRUE(finishedHide);
    EXPECT_FLOAT_EQ(slide.value, 0.f);
}

TEST(MenuBarSlideTest, HasDisplayAboveDetectsOnlyStackedUpperMonitors)
{
    auto* primary = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(1));
    auto* side = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(2));
    auto* upper = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(3));
    const RECT seated{0, 0, 1920, 40};

    DisplayInfo dPrimary{};
    dPrimary.monitor = primary;
    dPrimary.bounds = RECT{0, 0, 1920, 1080};

    DisplayInfo dSide{};
    dSide.monitor = side;
    dSide.bounds = RECT{1920, 0, 3840, 1080};

    DisplayInfo dUpper{};
    dUpper.monitor = upper;
    dUpper.bounds = RECT{0, -1080, 1920, 0};

    EXPECT_FALSE(HasDisplayAbove({dPrimary}, primary, seated));
    EXPECT_FALSE(HasDisplayAbove({dPrimary, dSide}, primary, seated));
    EXPECT_TRUE(HasDisplayAbove({dPrimary, dUpper}, primary, seated));
}

} // namespace atrium

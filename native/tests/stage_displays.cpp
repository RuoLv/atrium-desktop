#include "settings.h"
#include "ui/display_setup.h"
#include "ui/stage_displays.h"
#include "ui/stage_manager.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>

namespace {

atrium::DisplayInfo MakeDisplay(HMONITOR mon, const wchar_t* id, RECT bounds, bool primary)
{
    RECT work = bounds;
    work.bottom -= 48;
    return {mon, id, bounds, work, primary};
}

} // namespace

TEST(DisplaySetupTest, UpgradeUnpluggedThenReconnect)
{
    using namespace atrium;
    const auto main = MakeDisplay(nullptr, L"laptop", {0, 0, 1920, 1080}, true);
    const auto other = MakeDisplay(nullptr, L"desk", {1920, 0, 3840, 1080}, false);
    Settings old;
    old.dockDisplayMode = L"fixed";
    old.dockDisplay = old.desktopDisplay = other.id;
    old.widgetDisplayMode = L"desktop";
    old.stageManager = old.menuBar = true;
    old.taskbarApps = L"primaryAndWindow";
    old.taskbarRightPrimaryOnly = true;
    ConvertDisplaySettings(old, {main});
    ASSERT_TRUE(old.displays);
    Settings saved;
    ASSERT_TRUE(Settings::FromJson(old.ToJson(), Settings{}, saved));
    ASSERT_EQ(saved.displays, old.displays);
    EXPECT_FALSE(DisplayViewFor(saved, main.id, true).taskbar);
    EXPECT_TRUE(ConnectedView(saved, main, {main}).taskbar);
    const std::vector<DisplayInfo> both{main, other};
    ConvertDisplaySettings(saved, both);
    EXPECT_EQ(saved.displays, old.displays);
    for (const auto feature : {&DisplayView::taskbar, &DisplayView::stage, &DisplayView::menuBar, &DisplayView::widgets}) {
        auto active = DisplaysShowing(saved, both, feature);
        ASSERT_EQ(active.size(), 1u);
        EXPECT_EQ(active.front().id, other.id);
        auto unplugged = DisplaysShowing(saved, {main}, feature);
        ASSERT_EQ(unplugged.size(), 1u);
        EXPECT_EQ(unplugged.front().id, main.id);
    }
    const auto view = ConnectedView(saved, other, both);
    EXPECT_FALSE(view.right);
    EXPECT_EQ(view.apps, L"window");
}

TEST(DisplaySetupTest, DisabledEverywhereDoesNotForceABar)
{
    using namespace atrium;
    Settings settings;
    settings.dockDisplayMode = L"all";
    settings.displays = std::vector<DisplaySetup>{{.id = L"laptop", .taskbar = false}, {.id = L"desk", .taskbar = false}};
    const auto main = MakeDisplay(nullptr, L"laptop", {0, 0, 1920, 1080}, true);
    EXPECT_TRUE(DisplaysShowing(settings, {main}, &DisplayView::taskbar).empty());
    settings.displays->back().taskbar = true;
    EXPECT_TRUE(ConnectedView(settings, main, {main}).taskbar);
}

TEST(StageDisplaysTest, OuterEdgeAndTargets)
{
    auto* m1 = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(1));
    auto* m2 = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(2));
    auto* m3 = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(3));

    const std::vector<atrium::DisplayInfo> single = {MakeDisplay(m1, L"disp-1", RECT{0, 0, 1920, 1080}, true)};
    EXPECT_TRUE(!atrium::ResolveStageSideForDisplay(single, 0, false, true)) << "single display follows default left";
    EXPECT_TRUE(atrium::ResolveStageSideForDisplay(single, 0, true, true)) << "single display follows default right";

    // Left secondary with negative X + right primary (typical dual-screen topology).
    const std::vector<atrium::DisplayInfo> leftSecRightPri = {
        MakeDisplay(m1, L"pri", RECT{0, 0, 1707, 1067}, true),
        MakeDisplay(m2, L"sec-left", RECT{-1707, 0, 0, 1067}, false),
    };
    const auto allOuter = atrium::ResolveStageDisplayTargets(leftSecRightPri, L"all", L"", false, true);
    EXPECT_TRUE(allOuter.size() == 2 && allOuter[0].id == L"pri" && allOuter[0].onRight && allOuter[1].id == L"sec-left" && !allOuter[1].onRight)
        << "left secondary uses left edge and right primary uses right outer edge";

    const auto allDefault = atrium::ResolveStageDisplayTargets(leftSecRightPri, L"all", L"", false, false);
    EXPECT_TRUE(allDefault.size() == 2 && !allDefault[0].onRight && !allDefault[1].onRight) << "without outerEdge all displays follow global stageOnRight";

    // Left primary + right secondary.
    const std::vector<atrium::DisplayInfo> leftPriRightSec = {
        MakeDisplay(m1, L"pri-left", RECT{0, 0, 1920, 1080}, true),
        MakeDisplay(m2, L"sec-right", RECT{1920, 0, 3840, 1080}, false),
    };
    const auto lrOuter = atrium::ResolveStageDisplayTargets(leftPriRightSec, L"all", L"", true, true);
    EXPECT_TRUE(lrOuter.size() == 2 && !lrOuter[0].onRight && lrOuter[1].onRight) << "left primary uses left edge and right secondary uses right edge";

    // Three displays: left, center, right.
    const std::vector<atrium::DisplayInfo> three = {
        MakeDisplay(m1, L"left", RECT{-1920, 0, 0, 1080}, false),
        MakeDisplay(m2, L"center", RECT{0, 0, 1920, 1080}, true),
        MakeDisplay(m3, L"right", RECT{1920, 0, 3840, 1080}, false),
    };
    const auto threeOuter = atrium::ResolveStageDisplayTargets(three, L"all", L"", true, true);
    EXPECT_TRUE(threeOuter.size() == 3 && !threeOuter[0].onRight && threeOuter[1].onRight && threeOuter[2].onRight)
        << "three-screen outer edges place left on left, right on right, center falls back to stageOnRight";

    // Vertically stacked displays: no horizontal neighbors, fall back to stageOnRight.
    const std::vector<atrium::DisplayInfo> stacked = {
        MakeDisplay(m1, L"bottom", RECT{0, 0, 1920, 1080}, true),
        MakeDisplay(m2, L"top", RECT{0, -1080, 1920, 0}, false),
    };
    const auto stackedOuter = atrium::ResolveStageDisplayTargets(stacked, L"all", L"", false, true);
    EXPECT_TRUE(stackedOuter.size() == 2 && !stackedOuter[0].onRight && !stackedOuter[1].onRight)
        << "stacked displays with no horizontal neighbors fall back to stageOnRight";

    // Desktop-only mode selects desktopDisplay or falls back to primary.
    const auto desktopPicked = atrium::ResolveStageDisplayTargets(leftSecRightPri, L"desktop", L"sec-left", true, true);
    EXPECT_TRUE(desktopPicked.size() == 1 && desktopPicked[0].id == L"sec-left" && desktopPicked[0].onRight)
        << "desktop mode selects requested desktopDisplay and preserves stageOnRight";
    const auto desktopFallback = atrium::ResolveStageDisplayTargets(leftSecRightPri, L"desktop", L"unplugged-id", false, true);
    EXPECT_TRUE(desktopFallback.size() == 1 && desktopFallback[0].id == L"pri" && !desktopFallback[0].onRight)
        << "desktop mode falls back to primary when desktopDisplay is disconnected";
}

TEST(StageDisplaysTest, StateJsonAndDesktopStow)
{
    atrium::StageHostSavedState v1;
    EXPECT_TRUE(atrium::ParseStageHostStateJson(LR"({"parked":[{"hwnd":1234,"key":"app.exe|4d2"}],"sets":[["app.exe|4d2"]]})", v1)) << "v1 stage.json parses";
    EXPECT_TRUE(v1.byDisplay.empty() && v1.legacy.has_value() && v1.legacy->parked.size() == 1 && v1.legacy->parked[0].hwnd == 1234 &&
                v1.legacy->parked[0].key == L"app.exe|4d2" && v1.legacy->sets.size() == 1)
        << "v1 stage.json populates legacy fallback";

    std::unordered_map<std::wstring, atrium::StageDisplaySavedState> map;
    map[L"disp-pri"] = {{{1001, L"a.exe|3e9"}}, {{L"a.exe|3e9"}}};
    map[L"disp-sec"] = {{{2002, L"b.exe|7d2"}}, {{L"b.exe|7d2"}}};
    const std::wstring jsonText = atrium::SerializeStageHostStateJson(map);
    atrium::StageHostSavedState v2;
    EXPECT_TRUE(atrium::ParseStageHostStateJson(jsonText, v2)) << "v2 multi-monitor stage.json parses";
    EXPECT_TRUE(!v2.legacy.has_value() && v2.byDisplay.size() == 2 && v2.byDisplay.at(L"disp-pri").parked[0].hwnd == 1001 &&
                v2.byDisplay.at(L"disp-sec").parked[0].key == L"b.exe|7d2")
        << "v2 multi-monitor stage.json round-trips per-display state";

    auto* m1 = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(1));
    auto* m2 = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(2));
    EXPECT_TRUE(atrium::IsDesktopStowOnMonitor(m1, m1) && !atrium::IsDesktopStowOnMonitor(m1, m2) && !atrium::IsDesktopStowOnMonitor(nullptr, nullptr))
        << "desktop stow predicate isolates by monitor";
}

TEST(StageDisplaysTest, SettingsRoundTrip)
{
    atrium::Settings s;
    atrium::Settings parsed;
    EXPECT_TRUE(s.stageDisplayMode == L"desktop" && !s.stageOuterEdge) << "stageDisplayMode defaults to desktop and stageOuterEdge defaults to false";
    s.stageDisplayMode = L"all";
    s.stageOuterEdge = true;
    EXPECT_TRUE(atrium::Settings::FromJson(s.ToJson(), atrium::Settings{}, parsed) && parsed.stageDisplayMode == L"all" && parsed.stageOuterEdge)
        << "stageDisplayMode and stageOuterEdge survive round trip";
    EXPECT_TRUE(atrium::Settings::FromJson(LR"({"stageDisplayMode":"bogus","stageOuterEdge":"bad"})", s, parsed) && parsed.stageDisplayMode == L"desktop" &&
                parsed.stageOuterEdge)
        << "invalid stageDisplayMode normalizes to desktop and malformed stageOuterEdge retains previous value";
}

TEST(StageDisplaysTest, SelectStageMinimizeOwnerIsolatesByDisplay)
{
    auto* m1 = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(1));
    auto* m2 = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(2));
    using C = atrium::StageMinimizeCandidate;

    const std::vector<C> both = {{m1, true, false, false, true, true, true}, {m2, true, false, false, true, true, true}};
    EXPECT_EQ(atrium::SelectStageMinimizeOwner(both, m2), 1);
    EXPECT_EQ(atrium::SelectStageMinimizeOwner(both, m1), 0);

    // Stale parked_ on m1 after cross-display move: m2 adopts when minimizeToStrip is on, never m1; off -> Genie (-1).
    const std::vector<C> staleParked = {{m1, true, true, false, true, false, true}, {m2, true, false, false, true, false, true}};
    EXPECT_EQ(atrium::SelectStageMinimizeOwner(staleParked, m2), 1);
    EXPECT_EQ(atrium::SelectStageMinimizeOwner(staleParked, m1), 0);
    const std::vector<C> stripOff = {{m1, true, true, false, false, false, true}, {m2, true, false, false, false, false, true}};
    EXPECT_EQ(atrium::SelectStageMinimizeOwner(stripOff, m2), -1);
    EXPECT_EQ(atrium::SelectStageMinimizeOwner(stripOff, m1), 0);

    // Excluded window on m2 and dock-minimized window remembered by no stage return -1.
    const std::vector<C> excluded = {{m1, true, false, false, true, true, true}, {m2, true, false, false, true, false, false}};
    EXPECT_EQ(atrium::SelectStageMinimizeOwner(excluded, m2), -1);
    const std::vector<C> dockMin = {{m1, true, false, false, true, false, true}, {m2, true, false, false, true, false, true}};
    EXPECT_EQ(atrium::SelectStageMinimizeOwner(dockMin, m2), -1);

    // Desktop-only mode: m1 owns m1 windows, never m2 windows even with stale state.
    const std::vector<C> desktop = {{m1, true, true, false, true, true, true}};
    EXPECT_EQ(atrium::SelectStageMinimizeOwner(desktop, m1), 0);
    EXPECT_EQ(atrium::SelectStageMinimizeOwner(desktop, m2), -1);
    EXPECT_EQ(atrium::SelectStageMinimizeOwner(desktop, nullptr), -1);
}

// StageHost defers replacing stages while any scope is open (a COM call inside one pumps messages).
TEST(StageDisplaysTest, BusyScopeNests)
{
    using Busy = atrium::StageManager::BusyScope;
    EXPECT_FALSE(Busy::Any());
    {
        const Busy outer;
        EXPECT_TRUE(Busy::Any());
        {
            const Busy inner;
            EXPECT_TRUE(Busy::Any());
        }
        EXPECT_TRUE(Busy::Any());
    }
    EXPECT_FALSE(Busy::Any());
}

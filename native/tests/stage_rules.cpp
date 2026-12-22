#include "ui/stage_rules.h"

#include <gtest/gtest.h>

#include <vector>

using namespace atrium;

namespace {

TEST(StageRulesTest, SystemOverlaysAndOwnProcessIgnored)
{
    EXPECT_TRUE(IsStageSystemOverlay(L"XamlExplorerHostIslandWindow", L"explorer.exe"));
    EXPECT_TRUE(IsStageSystemOverlay(L"MultitaskingViewFrame", L"explorer.exe"));
    EXPECT_TRUE(IsStageSystemOverlay(L"ForegroundStaging", L""));
    EXPECT_TRUE(IsStageSystemOverlay(L"Shell_InputSwitchTopLevelWindow", L"explorer.exe"));
    EXPECT_TRUE(IsStageSystemOverlay(L"TopLevelWindowForOverflowXamlIsland", L"explorer.exe"));
    EXPECT_TRUE(IsStageSystemOverlay(L"NotifyIconOverflowWindow", L"explorer.exe"));
    EXPECT_TRUE(IsStageSystemOverlay(L"Shell_TrayWnd", L"explorer.exe"));
    EXPECT_TRUE(IsStageSystemOverlay(L"Shell_SecondaryTrayWnd", L"explorer.exe"));
    EXPECT_TRUE(IsStageSystemOverlay(L"SysDragImage", L"explorer.exe"));

    const wchar_t* startExe = L"C:\\Windows\\SystemApps\\Microsoft.Windows.StartMenuExperienceHost_cw5n1h2txyewy\\StartMenuExperienceHost.exe";
    EXPECT_TRUE(IsStageSystemOverlay(L"Windows.UI.Core.CoreWindow", startExe));
    EXPECT_TRUE(IsStageSystemOverlay(L"Windows.UI.Core.CoreWindow", L"searchhost.exe"));
    EXPECT_TRUE(IsStageSystemOverlay(L"Windows.UI.Core.CoreWindow", L"ShellExperienceHost.exe"));
    EXPECT_TRUE(IsStageSystemOverlay(L"Windows.UI.Core.CoreWindow", L"ShellHost.exe"));
    EXPECT_FALSE(IsStageSystemOverlay(L"Windows.UI.Core.CoreWindow", L"CalculatorApp.exe")) << "ordinary UWP CoreWindows are not shell overlays";

    EXPECT_TRUE(IsStageSystemOverlay(L"WinUIDesktopWin32WindowClass", L"C:\\Windows\\System32\\ShellHost.exe"));
    EXPECT_TRUE(IsStageSystemOverlay(L"WinUIDesktopWin32WindowClass", L"ShellExperienceHost.exe"));
    EXPECT_FALSE(IsStageSystemOverlay(L"WinUIDesktopWin32WindowClass", L"Files.exe")) << "ordinary WinUI 3 apps stay managed";

    EXPECT_TRUE(IsStageSystemOverlay(L"Xaml_WindowedPopupClass", L"ShellHost.exe"));
    EXPECT_FALSE(IsStageSystemOverlay(L"Xaml_WindowedPopupClass", L"MyWinUIApp.exe"));

    EXPECT_FALSE(IsStageSystemOverlay(L"Notepad", L"notepad.exe"));
    EXPECT_TRUE(IsStageIgnoredWindow(L"AtriumSurface", L"Atrium.exe", 4242, 4242)) << "windows of Atrium's own process are always ignored";
    EXPECT_FALSE(IsStageIgnoredWindow(L"Notepad", L"notepad.exe", 1001, 4242));
}

TEST(StageRulesTest, ButtonHeldFreezesAndReevaluatesOnceOnRelease)
{
    StageButtonHoldState hold;
    EXPECT_FALSE(FreezeStageWhileButtonHeld(hold, false, true));
    EXPECT_FALSE(StepStageButtonRelease(hold, false));

    EXPECT_TRUE(FreezeStageWhileButtonHeld(hold, true, true));
    EXPECT_FALSE(StepStageButtonRelease(hold, true)) << "remains frozen while button stays down";
    EXPECT_TRUE(StepStageButtonRelease(hold, false)) << "re-evaluates once when button releases";
    EXPECT_FALSE(StepStageButtonRelease(hold, false)) << "does not re-evaluate a second time";

    EXPECT_TRUE(FreezeStageWhileButtonHeld(hold, true, false));
    EXPECT_FALSE(StepStageButtonRelease(hold, false)) << "release without pending candidate does not trigger re-eval";
}

TEST(StageRulesTest, ForegroundDecisionsAndSplitScreenJoin)
{
    StageForegroundInput base;
    base.hasForeground = true;
    base.onMonitor = true;
    base.hasTaskItem = true;

    EXPECT_EQ(DecideStageForeground(base), StageForegroundAction::TakeStage);

    StageForegroundInput overlay = base;
    overlay.systemOverlay = true;
    overlay.mouseHeld = true;
    overlay.frontArranged = true;
    overlay.stageHasArrangedOnMonitor = true;
    EXPECT_EQ(DecideStageForeground(overlay), StageForegroundAction::RefuseIgnored);

    StageForegroundInput own = base;
    own.ownProcess = true;
    EXPECT_EQ(DecideStageForeground(own), StageForegroundAction::RefuseIgnored);
    EXPECT_STREQ(StageForegroundRuleName(StageForegroundAction::RefuseIgnored, true, false, false, false, false, false, false), L"own-process");

    StageForegroundInput held = base;
    held.mouseHeld = true;
    EXPECT_EQ(DecideStageForeground(held), StageForegroundAction::FreezeHeld);
    EXPECT_STREQ(StageForegroundRuleName(StageForegroundAction::FreezeHeld, false, false, false, false, false, false, false), L"mouse-held");

    StageForegroundInput already = held;
    already.alreadyOnStage = true;
    EXPECT_EQ(DecideStageForeground(already), StageForegroundAction::None);

    StageForegroundInput sameApp = base;
    sameApp.sameAppOnStage = true;
    EXPECT_EQ(DecideStageForeground(sameApp), StageForegroundAction::JoinSameApp);

    StageForegroundInput splitJoin = base;
    splitJoin.frontArranged = true;
    splitJoin.stageHasArrangedOnMonitor = true;
    EXPECT_EQ(DecideStageForeground(splitJoin), StageForegroundAction::JoinArranged);
    EXPECT_STREQ(StageForegroundRuleName(StageForegroundAction::JoinArranged, false, false, false, false, false, false, false), L"join-arranged");

    StageForegroundInput onlyFrontArranged = base;
    onlyFrontArranged.frontArranged = true;
    onlyFrontArranged.stageHasArrangedOnMonitor = false;
    EXPECT_EQ(DecideStageForeground(onlyFrontArranged), StageForegroundAction::TakeStage) << "snapped window replaces an unarranged stage window";

    StageForegroundInput onlyStageArranged = base;
    onlyStageArranged.frontArranged = false;
    onlyStageArranged.stageHasArrangedOnMonitor = true;
    EXPECT_EQ(DecideStageForeground(onlyStageArranged), StageForegroundAction::TakeStage) << "unarranged window replaces a snapped stage";

    StageForegroundInput offMon = base;
    offMon.onMonitor = false;
    EXPECT_EQ(DecideStageForeground(offMon), StageForegroundAction::RefuseInvalid);
    EXPECT_STREQ(StageForegroundRuleName(StageForegroundAction::RefuseInvalid, false, false, false, false, true, false, false), L"off-monitor");
}

TEST(StageRulesTest, ArrangedGroupCoverageFilter)
{
    const RECT leftHalf{0, 0, 960, 1040};
    const RECT rightHalf{960, 0, 1920, 1040};
    const RECT occludedLeft{10, 10, 950, 1030};
    const std::vector<RECT> fronts = {leftHalf};
    EXPECT_FALSE(IsStageRectMostlyCovered(rightHalf, fronts)) << "side-by-side pane stays in snap group";
    EXPECT_TRUE(IsStageRectMostlyCovered(occludedLeft, fronts)) << "window hidden behind front pane is excluded";
    EXPECT_TRUE(IsStageRectMostlyCovered(RECT{0, 0, 0, 0}, fronts));
}

TEST(StageRulesTest, SpringLoadedStripHoverAndAntiPingPong)
{
    StageSpringLoadState spring;
    const std::vector<std::wstring> cardA = {L"notepad.exe|1"};
    const std::vector<std::wstring> cardB = {L"code.exe|2", L"edge.exe|3"};
    const std::vector<std::wstring> cardC = {L"calc.exe|4"};

    auto r = StepStageSpringHover(spring, 0, cardA);
    EXPECT_TRUE(r.startTimer);
    EXPECT_FALSE(r.killTimer);
    EXPECT_TRUE(r.hoverChanged);
    EXPECT_EQ(spring.hoverIndex, 0);

    r = StepStageSpringHover(spring, 0, cardA);
    EXPECT_FALSE(r.startTimer) << "staying over the same card must not restart the 600 ms timer";
    EXPECT_FALSE(r.killTimer);
    EXPECT_FALSE(r.hoverChanged);

    r = StepStageSpringHover(spring, 1, cardA);
    EXPECT_FALSE(r.startTimer) << "reordered index for the same set preserves the running timer";
    EXPECT_TRUE(r.hoverChanged);

    r = StepStageSpringHover(spring, 1, cardB);
    EXPECT_TRUE(r.killTimer);
    EXPECT_TRUE(r.startTimer);
    EXPECT_TRUE(r.hoverChanged);

    std::vector<std::wstring> picked;
    EXPECT_TRUE(TriggerStageSpringLoad(spring, picked));
    EXPECT_EQ(picked, cardB);
    EXPECT_FALSE(TriggerStageSpringLoad(spring, picked)) << "fires once";

    // The previous stage replaced cardB at slot 1 under the stationary cursor; must not bounce back.
    r = StepStageSpringHover(spring, 1, cardC);
    EXPECT_FALSE(r.startTimer);
    EXPECT_FALSE(r.killTimer);

    // Moving to a different slot clears suppression and arms the timer for that card.
    r = StepStageSpringHover(spring, 0, cardA);
    EXPECT_TRUE(r.startTimer);

    // Leaving into a gap cancels the timer and clears state.
    r = StepStageSpringHover(spring, -1, {});
    EXPECT_TRUE(r.killTimer);
    EXPECT_FALSE(r.startTimer);
    EXPECT_TRUE(r.hoverChanged);

    r = StepStageSpringHover(spring, 1, cardC);
    EXPECT_TRUE(r.startTimer);
    r = ResetStageSpringLoad(spring);
    EXPECT_TRUE(r.killTimer);
    EXPECT_TRUE(r.hoverChanged);
}

} // namespace

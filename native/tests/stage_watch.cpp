#include "ui/stage_watch.h"

#include <gtest/gtest.h>

namespace {

TEST(StageWatchTest, StripPickFromDesktopKeepsGroupUntilWindowsLand)
{
    atrium::StageDesktopStowState state;
    auto step = [&](ULONGLONG now, bool pressed) { return atrium::StepStageDesktopStow(state, true, pressed, POINT{80, 320}, 4, 4, now, 250); };
    EXPECT_FALSE(step(100, true));
    state.ConsumeStripClick();
    EXPECT_FALSE(step(180, false));
    EXPECT_FALSE(step(480, false)) << "the desktop is still in front during the 400 ms flight";
    EXPECT_FALSE(step(700, true));
    EXPECT_FALSE(step(760, false));
    EXPECT_TRUE(step(1020, false)) << "a new desktop click still stows the stage";
}

TEST(StageWatchTest, OuterEdgeVsInteriorSeamReveal)
{
    const RECT primary{1920, 0, 3840, 1080};
    const RECT primaryWork{1920, 0, 3840, 1032};

    const atrium::StageEdgeResult outerMiss =
        atrium::EvaluateStageEdge(primary, primaryWork, POINT{1925, 400}, false, false, 1.0f, false, false, 40, 100, 14.0f);
    EXPECT_FALSE(outerMiss.atEdge) << "outer left edge stays tight at 2px";

    const atrium::StageEdgeResult outerHit =
        atrium::EvaluateStageEdge(primary, primaryWork, POINT{1921, 400}, false, false, 1.0f, false, false, 40, 100, 14.0f);
    EXPECT_TRUE(outerHit.atEdge) << "outer left edge triggers within 2px at 40ms dwell";
    EXPECT_EQ(outerHit.dwellMs, 40) << "outer left edge triggers within 2px at 40ms dwell";

    const atrium::StageEdgeResult seamHit = atrium::EvaluateStageEdge(primary, primaryWork, POINT{1932, 400}, false, true, 1.0f, false, false, 40, 100, 14.0f);
    EXPECT_TRUE(seamHit.atEdge) << "interior seam widens left trigger band and uses 100ms dwell";
    EXPECT_EQ(seamHit.dwellMs, 100) << "interior seam widens left trigger band and uses 100ms dwell";

    const atrium::StageEdgeResult seamRightHit =
        atrium::EvaluateStageEdge(primary, primaryWork, POINT{3825, 400}, true, true, 1.25f, false, false, 40, 100, 14.0f);
    EXPECT_TRUE(seamRightHit.atEdge) << "scaled interior right seam widens proportionally";
    EXPECT_EQ(seamRightHit.dwellMs, 100) << "scaled interior right seam widens proportionally";

    const atrium::StageEdgeResult staggeredTight =
        atrium::EvaluateStageEdge(primary, primaryWork, POINT{1932, 950}, false, false, 1.0f, false, false, 40, 100, 14.0f);
    EXPECT_FALSE(staggeredTight.atEdge) << "non-adjacent height on staggered dual display stays tight";

    const atrium::StageEdgeResult belowWork =
        atrium::EvaluateStageEdge(primary, primaryWork, POINT{1921, 1050}, false, true, 1.0f, false, false, 40, 100, 14.0f);
    EXPECT_FALSE(belowWork.atEdge) << "cursor below work area does not trigger Stage reveal";

    const atrium::StageEdgeResult fileDragBlocked =
        atrium::EvaluateStageEdge(primary, primaryWork, POINT{1921, 400}, false, false, 1.0f, true, false, 40, 100, 14.0f);
    EXPECT_FALSE(fileDragBlocked.atEdge) << "button drag without dragWindow does not auto-reveal edge";
}

TEST(StageWatchTest, DesktopDragDoesNotStowAndSelfResets)
{
    atrium::StageDesktopStowState state{};
    const POINT start{500, 500};
    const POINT dragged{540, 500};

    EXPECT_FALSE(atrium::StepStageDesktopStow(state, true, true, start, 4, 4, 100, 250)) << "press on desktop file must not stow";
    EXPECT_FALSE(atrium::StepStageDesktopStow(state, true, true, dragged, 4, 4, 450, 250)) << "dragging desktop file past 250ms must not stow";
    EXPECT_FALSE(atrium::StepStageDesktopStow(state, true, false, dragged, 4, 4, 480, 250)) << "releasing drag on desktop must not stow";
    EXPECT_FALSE(atrium::StepStageDesktopStow(state, true, false, dragged, 4, 4, 900, 250))
        << "remaining on desktop after drag drop/cancel must stay suppressed";

    // Next independent plain click on desktop must reset suppression cleanly and stow after 250ms.
    EXPECT_FALSE(atrium::StepStageDesktopStow(state, true, true, dragged, 4, 4, 1000, 250)) << "plain click press starts fresh";
    EXPECT_FALSE(atrium::StepStageDesktopStow(state, true, false, dragged, 4, 4, 1050, 250)) << "plain click release clears prior drag suppression";
    EXPECT_FALSE(atrium::StepStageDesktopStow(state, true, false, dragged, 4, 4, 1200, 250)) << "plain click waits full 250ms before stowing";
    EXPECT_TRUE(atrium::StepStageDesktopStow(state, true, false, dragged, 4, 4, 1310, 250)) << "next plain click stows after 250ms";
    EXPECT_FALSE(atrium::StepStageDesktopStow(state, true, false, dragged, 4, 4, 1500, 250)) << "same desktop stay fires stow only once";

    // Window minimize dropping foreground onto desktop without mouse click still stows after 250ms.
    atrium::StageDesktopStowState minState{};
    EXPECT_FALSE(atrium::StepStageDesktopStow(minState, true, false, start, 4, 4, 2000, 250)) << "no-click desktop entry waits 250ms";
    EXPECT_TRUE(atrium::StepStageDesktopStow(minState, true, false, start, 4, 4, 2260, 250)) << "no-click desktop entry stows after 250ms";
}

} // namespace

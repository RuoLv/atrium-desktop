#include "shell/tray_click.h"
#include "shell/tray_image.h"
#include "shell/tray_model.h"
#include "shell/tray_target.h"

#include <gtest/gtest.h>

#include <vector>

using namespace atrium::tray;

namespace {

TEST(TrayClickTest, MenuFollow)
{
    const RECT monitor{0, 0, 2160, 1440};
    const RECT workWithBar{0, 0, 2160, 1380};
    const POINT click{1615, 1185};
    const RECT wpsCard{1970, 1120, 2370, 1600};
    EXPECT_TRUE(ShouldMoveFollowedMenu(wpsCard, click, monitor, monitor, false)) << "off-screen WPS card is moved";
    const POINT placed = PlaceMenu(click, wpsCard.right - wpsCard.left, wpsCard.bottom - wpsCard.top, monitor);
    EXPECT_EQ(placed.x, 1615) << "WPS card moves inside 2160x1440 screen next to click";
    EXPECT_EQ(placed.y, 705) << "WPS card moves inside 2160x1440 screen next to click";
    EXPECT_EQ(PlaceMenu({2100, 100}, 400, 480, monitor).x, 1700) << "PlaceMenu flips left/below when near edges";
    EXPECT_EQ(PlaceMenu({100, 100}, 400, 480, monitor).y, 100) << "PlaceMenu flips left/below when near edges";
    EXPECT_FALSE(ShouldMoveFollowedMenu({1600, 1120, 1800, 1448}, click, monitor, workWithBar, true))
        << "native #32768 near pointer keeps 8 px shadow tolerance past monitor";
    EXPECT_TRUE(ShouldMoveFollowedMenu({1600, 1120, 1800, 1449}, click, monitor, workWithBar, true)) << "native #32768 extending >8 px past monitor is moved";
    EXPECT_FALSE(ShouldMoveFollowedMenu({1600, 1120, 1800, 1388}, click, monitor, workWithBar, false))
        << "custom popup near pointer keeps 8 px tolerance past work area";
    EXPECT_TRUE(ShouldMoveFollowedMenu({1600, 1120, 1800, 1389}, click, monitor, workWithBar, false)) << "custom popup extending >8 px past work area is moved";
    EXPECT_TRUE(ShouldMoveFollowedMenu({1600, 1120, 1800, 1441}, click, monitor, monitor, false)) << "custom popup extending past monitor is moved";

    const RECT left{-1920, 0, 0, 1080};
    const POINT trayIcon{-130, 1020};
    EXPECT_TRUE(ShouldMoveFollowedMenu({1750, 960, 1920, 1080}, trayIcon, left, left, true));
    const POINT anchor = PlaceMenu(trayIcon, 170, 120, left);
    EXPECT_EQ(anchor.x, -300);
    EXPECT_EQ(anchor.y, 900);
    EXPECT_FALSE(ShouldMoveFollowedMenu({-300, 900, -130, 1020}, trayIcon, left, left, true));
}

TEST(TrayClickTest, ClassicGesture)
{
    for (Action action : {Action::Left, Action::Right, Action::Double}) {
        const std::vector<MouseEvent> expected =
            action == Action::Right  ? std::vector{MouseEvent::Move, MouseEvent::RightDown, MouseEvent::RightUp} :
            action == Action::Double ? std::vector{MouseEvent::Move, MouseEvent::LeftDown, MouseEvent::LeftUp, MouseEvent::LeftDouble, MouseEvent::LeftUp} :
                                       std::vector{MouseEvent::Move, MouseEvent::LeftDown, MouseEvent::LeftUp};
        std::vector<MouseEvent> actual;
        auto posting = PostClassicGesture(action, [&](MouseEvent event) {
            actual.push_back(event);
            return true;
        });
        EXPECT_EQ(actual, expected) << "classic message order implements native gesture";
        EXPECT_TRUE(posting.complete) << "classic message order implements native gesture";
        for (size_t failure = 0; failure < expected.size(); ++failure) {
            size_t calls = 0;
            posting = PostClassicGesture(action, [&](MouseEvent) { return calls++ != failure; });
            EXPECT_FALSE(posting.complete) << "posting stops at first failed message";
            EXPECT_EQ(posting.queued, failure) << "posting stops at first failed message";
            EXPECT_EQ(calls, failure + 1) << "posting stops at first failed message";
            EXPECT_EQ(posting.actionQueued, failure > 1) << "failure after button down has uncertain delivery";
        }
    }
}

TEST(TrayClickTest, ArtworkAndDispatch)
{
    int fallbackCalls = 0;
    auto art = LoadArtwork([] { return true; },
                           [&] {
                               ++fallbackCalls;
                               return true;
                           });
    EXPECT_EQ(art, Artwork::Snapshot) << "valid tray state image cannot be replaced by branding";
    EXPECT_EQ(fallbackCalls, 0) << "valid tray state image cannot be replaced by branding";
    art = LoadArtwork([] { return false; },
                      [&] {
                          ++fallbackCalls;
                          return true;
                      });
    EXPECT_EQ(art, Artwork::Application) << "missing or corrupt snapshot uses application fallback";
    EXPECT_EQ(fallbackCalls, 1) << "missing or corrupt snapshot uses application fallback";
    auto fail = [](Route) { return int32_t(-1); };
    auto unseen = [](bool) { return false; };
    auto r = Dispatch(Action::Left, true, fail, unseen);
    ASSERT_EQ(r.attempts.size(), 3u) << "classic left fallback order";
    EXPECT_EQ(r.attempts[1].route, Route::Toolbar) << "classic left fallback order";
    EXPECT_EQ(r.attempts[2].route, Route::LegacyDefault) << "classic left fallback order";
    r = Dispatch(Action::Right, true, fail, unseen);
    ASSERT_EQ(r.attempts.size(), 2u) << "classic right messages after failed context menu";
    EXPECT_EQ(r.attempts.back().route, Route::Toolbar) << "classic right messages after failed context menu";
    r = Dispatch(Action::Left, false, [](Route) { return int32_t(0); }, unseen);
    EXPECT_EQ(r.outcome, Outcome::AcceptedUnconfirmed) << "S_OK without evidence is not success or safe to repeat";
    EXPECT_EQ(r.attempts.size(), 1u) << "S_OK without evidence is not success or safe to repeat";
    r = Dispatch(Action::Left, true, [](Route) { return kProviderTimeout; }, unseen);
    EXPECT_EQ(r.outcome, Outcome::AcceptedUnconfirmed) << "timeout does not prove the asynchronous action was cancelled";
    EXPECT_EQ(r.attempts.size(), 1u) << "timeout does not prove the asynchronous action was cancelled";
    r = Dispatch(Action::Right, false, fail, [](bool) { return true; });
    EXPECT_EQ(r.outcome, Outcome::Observed) << "observed response wins even with provider error";
    EXPECT_EQ(r.attempts.size(), 1u) << "observed response wins even with provider error";
    r = Dispatch(Action::Double, false, fail, unseen);
    EXPECT_TRUE(r.attempts.empty()) << "XAML double click cannot be emulated by Invoke twice";
    EXPECT_EQ(r.outcome, Outcome::Unavailable) << "XAML double click cannot be emulated by Invoke twice";
    r = Dispatch(
        Action::Double, true,
        [](Route route) {
            EXPECT_EQ(route, Route::Toolbar) << "classic double route";
            return int32_t(0);
        },
        [](bool) { return true; });
    EXPECT_EQ(r.outcome, Outcome::Observed) << "classic double response";
}

TEST(TrayClickTest, TargetResolution)
{
    const ShellSession shell{42, 100, 200};
    TargetKey a{shell, {1, 2}, L"guid:a", L"a.exe", L"A"};
    TargetKey b{shell, {1, 3}, L"guid:b", L"b.exe", L"B"};
    auto target = ResolveTarget(a, shell, {b, a});
    EXPECT_EQ(target.index, 1u) << "reordering preserves exact runtime target";
    EXPECT_EQ(target.reason, Resolution::Runtime) << "reordering preserves exact runtime target";
    auto changed = a;
    changed.tip = L"A - syncing";
    EXPECT_EQ(ResolveTarget(a, shell, {changed}).index, 0u) << "live record and runtime allow changing status";
    changed.identity = b.identity;
    auto reassigned = b;
    reassigned.identity = a.identity;
    reassigned.exe = a.exe;
    EXPECT_EQ(ResolveTarget(a, shell, {changed, reassigned}).reason, Resolution::Conflict) << "record reassignment cannot redirect runtime click";
    EXPECT_EQ(ResolveTarget(a, shell, {reassigned}).reason, Resolution::Missing) << "missing runtime cannot jump to matching record";
    EXPECT_EQ(ResolveTarget(a, shell, {a, a}).reason, Resolution::Ambiguous) << "duplicate runtime fails closed";
    changed = a;
    changed.exe = b.exe;
    EXPECT_EQ(ResolveTarget(a, shell, {changed}).reason, Resolution::Conflict) << "executable metadata conflict fails closed";
    auto recordOnly = a;
    recordOnly.runtime.clear();
    EXPECT_EQ(ResolveTarget(recordOnly, shell, {b, a}).index, 1u) << "initially unmaterialized icon resolves by live identity";
    auto restarted = shell;
    ++restarted.started;
    EXPECT_EQ(ResolveTarget(a, restarted, {a}).reason, Resolution::ShellChanged) << "PID reuse does not preserve Explorer instance";
    EXPECT_EQ(ResolveTarget(recordOnly, restarted, {a}).reason, Resolution::ShellChanged) << "record clicks also reject old shell snapshots";
    restarted = shell;
    ++restarted.window;
    EXPECT_EQ(ResolveTarget(a, restarted, {a}).reason, Resolution::ShellChanged) << "taskbar window replacement invalidates runtime";
    auto unknown = a;
    unknown.identity.clear();
    unknown.exe.clear();
    changed = unknown;
    changed.tip = L"Different app";
    EXPECT_EQ(ResolveTarget(unknown, shell, {changed}).reason, Resolution::Conflict) << "unidentified recycled runtime cannot change name silently";
    TargetKey program;
    program.exe = a.exe;
    EXPECT_EQ(ResolveTarget(program, shell, {a}).reason, Resolution::Program) << "explicit program activation needs unique candidate";
    EXPECT_EQ(ResolveTarget(program, shell, {a, a}).reason, Resolution::Ambiguous) << "same exe multiple icons is ambiguous";
    EXPECT_TRUE(SameGestureTarget(a, a)) << "same icon forms a double gesture";
    changed = a;
    changed.shell = restarted;
    EXPECT_FALSE(SameGestureTarget(a, changed)) << "double gesture cannot span shell replacement";
    changed = a;
    changed.runtime = b.runtime;
    EXPECT_FALSE(SameGestureTarget(a, changed)) << "record remapping cannot combine separate gestures";
    EXPECT_FALSE(SameGestureTarget({}, {})) << "unknown gestures are not identical";
    EXPECT_EQ(StableOrder({a, b}, {b, a}), (std::vector<size_t>{1, 0})) << "refresh preserves surviving icon order";
    auto c = a;
    c.identity = L"guid:c";
    c.runtime = {9};
    EXPECT_EQ(StableOrder({a, b}, {c, b, a}), (std::vector<size_t>{2, 1, 0})) << "new icons append after survivors";
    EXPECT_EQ(StableOrder({a, b}, {c, b}), (std::vector<size_t>{1, 0})) << "removed icons disappear without reordering survivors";
    EXPECT_EQ(StableOrder({recordOnly, b}, {b, a}), (std::vector<size_t>{1, 0})) << "materializing a record preserves its place";
}

TEST(TrayClickTest, DoubleContinuation)
{
    auto unseen = [](bool) { return false; };
    std::vector<MouseEvent> continuation;
    PostClassicGesture(Action::DoubleContinuation, [&](MouseEvent e) {
        continuation.push_back(e);
        return true;
    });
    EXPECT_EQ(continuation, (std::vector{MouseEvent::Move, MouseEvent::LeftDouble, MouseEvent::LeftUp})) << "double continuation never replays first click";
    int duplicateCalls = 0;
    auto r = Dispatch(
        Action::DoubleContinuation, false,
        [&](Route) {
            ++duplicateCalls;
            return 0;
        },
        unseen);
    EXPECT_EQ(r.outcome, Outcome::AcceptedUnconfirmed) << "XAML double continuation is one second Invoke, never a fallback";
    ASSERT_EQ(r.attempts.size(), 1u) << "XAML double continuation is one second Invoke, never a fallback";
    EXPECT_EQ(r.attempts[0].route, Route::Invoke) << "XAML double continuation is one second Invoke, never a fallback";
    EXPECT_EQ(duplicateCalls, 1) << "XAML double continuation is one second Invoke, never a fallback";
    duplicateCalls = 0;
    r = Dispatch(
        Action::DoubleContinuation, false,
        [&](Route) {
            ++duplicateCalls;
            return -1;
        },
        unseen);
    EXPECT_EQ(r.attempts.size(), 1u) << "a refused second Invoke is not retried through another route";
    EXPECT_EQ(duplicateCalls, 1) << "a refused second Invoke is not retried through another route";
    r = Dispatch(Action::Double, true, [](Route) { return int32_t(1); }, unseen);
    EXPECT_EQ(r.outcome, Outcome::AcceptedUnconfirmed) << "partial toolbar delivery cannot replay a gesture";
    EXPECT_EQ(r.attempts.size(), 1u) << "partial toolbar delivery cannot replay a gesture";
}

TEST(TrayClickTest, PointerRightFallbackAndActionTarget)
{
    auto unseen = [](bool) { return false; };
    auto seen = [](bool) { return true; };

    // #28: XAML ShowContextMenu returning S_OK (0) without observed popup permits physical pointer fallback.
    const auto xamlOk = Dispatch(Action::Right, false, [](Route) { return int32_t(0); }, unseen);
    EXPECT_EQ(xamlOk.outcome, Outcome::AcceptedUnconfirmed) << "#28 XAML ShowContextMenu S_OK AcceptedUnconfirmed permits pointer right fallback";
    EXPECT_TRUE(ShouldAttemptPointerRightFallback(xamlOk, false)) << "#28 XAML ShowContextMenu S_OK AcceptedUnconfirmed permits pointer right fallback";

    // Provider timeout must NOT repeat via physical pointer fallback.
    const auto timedOut = Dispatch(Action::Right, false, [](Route) { return kProviderTimeout; }, unseen);
    EXPECT_EQ(timedOut.outcome, Outcome::AcceptedUnconfirmed) << "kProviderTimeout blocks pointer right fallback";
    EXPECT_FALSE(ShouldAttemptPointerRightFallback(timedOut, false)) << "kProviderTimeout blocks pointer right fallback";

    // Classic toolbar S_FALSE (1) or classic=true blocks pointer right fallback.
    const auto sFalse = Dispatch(Action::Right, false, [](Route) { return int32_t(1); }, unseen);
    EXPECT_EQ(sFalse.outcome, Outcome::AcceptedUnconfirmed) << "S_FALSE blocks pointer right fallback";
    EXPECT_FALSE(ShouldAttemptPointerRightFallback(sFalse, false)) << "S_FALSE blocks pointer right fallback";
    EXPECT_FALSE(ShouldAttemptPointerRightFallback(xamlOk, true)) << "classic toolbar blocks pointer right fallback";

    // Observed menu evidence blocks pointer right fallback.
    const auto observed = Dispatch(Action::Right, false, [](Route) { return int32_t(0); }, seen);
    EXPECT_EQ(observed.outcome, Outcome::Observed) << "Observed outcome blocks pointer right fallback";
    EXPECT_FALSE(ShouldAttemptPointerRightFallback(observed, false)) << "Observed outcome blocks pointer right fallback";

    // Unavailable permits fallback on XAML.
    const auto unavail = Dispatch(Action::Right, false, [](Route) { return int32_t(-1); }, unseen);
    EXPECT_EQ(unavail.outcome, Outcome::Unavailable) << "Unavailable XAML right-click permits pointer fallback";
    EXPECT_TRUE(ShouldAttemptPointerRightFallback(unavail, false)) << "Unavailable XAML right-click permits pointer fallback";

    // TrayIcon::ActionTarget() vs Target() separation.
    const ShellSession shell{42, 100, 200};
    atrium::TrayIcon icon;
    icon.tip = L"App";
    icon.exe = L"app.exe";
    icon.hostKey = L"hwnd:1:1";
    icon.recordId = L"hosted:1";
    icon.runtimeId = {10};
    icon.shell = shell;
    EXPECT_EQ(icon.ActionTarget().identity, L"hosted:1") << "ActionTarget falls back to Target when explorerTarget is unset";
    EXPECT_EQ(icon.ActionTarget().runtime, (std::vector<int>{10})) << "ActionTarget falls back to Target when explorerTarget is unset";

    icon.explorerTarget = TargetKey{shell, {20, 30}, L"uid:2:2:2", L"app.exe", L"App"};
    EXPECT_EQ(icon.Target().identity, L"hosted:1") << "Target preserves original icon identity when explorerTarget is set";
    EXPECT_EQ(icon.Target().runtime, (std::vector<int>{10})) << "Target preserves original icon identity when explorerTarget is set";
    EXPECT_EQ(icon.ActionTarget().identity, L"uid:2:2:2") << "ActionTarget returns strict Explorer binding when explorerTarget is set";
    EXPECT_EQ(icon.ActionTarget().runtime, (std::vector<int>{20, 30})) << "ActionTarget returns strict Explorer binding when explorerTarget is set";

    EXPECT_FALSE(ShouldAllowExeForegroundFallback(false)) << "ordinary tray clicks never fall back to ForegroundExisting by exe";
    EXPECT_TRUE(ShouldAllowExeForegroundFallback(true)) << "Dock OpenExisting retains exe foreground wake fallback";
}

TEST(TrayClickTest, RecordPidAndPopupPolicies)
{
    EXPECT_EQ(RecordPid(L"uid:14288:131158:1051"), 14288u) << "RecordPid parses numeric PID from uid identity";
    EXPECT_EQ(RecordPid(L"uid:0:1:2"), 0u) << "RecordPid rejects zero PID";
    EXPECT_EQ(RecordPid(L"guid:{7120A42D-CB02-4A51-B3B5-58E36E8B14E1}"), 0u) << "RecordPid ignores guid identities";
    EXPECT_EQ(RecordPid(L"uid:abc:1:2"), 0u) << "RecordPid rejects non-numeric PID";
    EXPECT_EQ(RecordPid(L"uid:999999999999999:1:2"), 0u) << "RecordPid rejects overflowing PID";
    EXPECT_EQ(RecordPid(L"uid:42"), 0u) << "RecordPid rejects malformed uid without second colon";

    EXPECT_TRUE(ShouldObserveUnattributedMenu(true, false, false, false)) << "native #32768 menu is always observed";
    EXPECT_TRUE(ShouldObserveUnattributedMenu(false, true, true, true)) << "elevated access-denied popup on right-click is observed";
    EXPECT_FALSE(ShouldObserveUnattributedMenu(false, true, false, true)) << "elevated popup is ignored for non-right clicks";
    EXPECT_FALSE(ShouldObserveUnattributedMenu(false, true, true, false)) << "non-popup window is ignored even when access is denied";

    const RECT work{0, 0, 3200, 1920};
    EXPECT_TRUE(IsHoverPopupStyle(WS_POPUP, 0, false, {100, 100, 420, 480}, work)) << "frameless WS_POPUP hover window accepted";
    EXPECT_TRUE(IsHoverPopupStyle(WS_POPUP, WS_EX_TOOLWINDOW | WS_EX_TOPMOST, false, {100, 100, 500, 400}, work)) << "toolwindow hover popup accepted";
    EXPECT_TRUE(IsHoverPopupStyle(WS_POPUP, 0, true, {100, 100, 300, 300}, work)) << "native #32768 accepted";
    EXPECT_FALSE(IsHoverPopupStyle(WS_POPUP | WS_MINIMIZEBOX, 0, false, {100, 100, 400, 300}, work)) << "window with minimize button rejected";
    EXPECT_TRUE(IsHoverPopupStyle(0x160A0000, WS_EX_TOOLWINDOW | WS_EX_TOPMOST, false, {1333, 511, 1623, 841}, work))
        << "WeChat 4 hover preview (Qt tool window with a minimize bit) accepted";
    EXPECT_FALSE(IsHoverPopupStyle(WS_POPUP, WS_EX_APPWINDOW, false, {100, 100, 400, 300}, work)) << "app window rejected";
    EXPECT_FALSE(IsHoverPopupStyle(WS_POPUP, 0, false, {0, 0, 2200, 1600}, work)) << "oversized window rejected as hover popup";
}

TEST(TrayClickTest, OverflowChevronSelection)
{
    constexpr OverflowButtonCandidate kAnchor{true, false, false};
    constexpr OverflowButtonCandidate kSys{false, true, false};
    constexpr OverflowButtonCandidate kChevronSys{false, true, true};
    constexpr OverflowButtonCandidate kOther{false, false, false};

    // Case 1: Classic pinned Win11 (chevron before anchor, system icons after).
    auto s = SelectOverflowChevron({kSys, kAnchor, kSys, kSys}, true);
    EXPECT_EQ(s.index, 0) << "pinned Win11 selects unique button before anchor";
    EXPECT_EQ(s.reason, OverflowChevronReason::BeforeAnchor) << "pinned Win11 selects unique button before anchor";
    EXPECT_TRUE(s.anchor) << "pinned Win11 selects unique button before anchor";
    EXPECT_EQ(s.before, 1) << "pinned Win11 selects unique button before anchor";
    EXPECT_EQ(s.after, 2) << "pinned Win11 selects unique button before anchor";

    // Case 2: Pinned icon with 0 secondary SystemTrayIcon buttons.
    s = SelectOverflowChevron({kSys, kAnchor}, true);
    EXPECT_EQ(s.index, 0) << "pinned icon with no trailing SystemTrayIcon buttons still selects chevron";
    EXPECT_EQ(s.reason, OverflowChevronReason::BeforeAnchor) << "pinned icon with no trailing SystemTrayIcon buttons still selects chevron";
    EXPECT_TRUE(s.anchor) << "pinned icon with no trailing SystemTrayIcon buttons still selects chevron";
    EXPECT_EQ(s.before, 1) << "pinned icon with no trailing SystemTrayIcon buttons still selects chevron";
    EXPECT_EQ(s.after, 0) << "pinned icon with no trailing SystemTrayIcon buttons still selects chevron";

    // Case 3: #291 exact scenario — 0 pinned icons, 3 SystemTrayIcon buttons, overflow window exists.
    s = SelectOverflowChevron({kSys, kSys, kSys}, true);
    EXPECT_EQ(s.index, 0) << "#291 selects first SystemTrayIcon when unpinned and overflow window exists";
    EXPECT_EQ(s.reason, OverflowChevronReason::FirstWithoutAnchor) << "#291 selects first SystemTrayIcon when unpinned and overflow window exists";
    EXPECT_FALSE(s.anchor) << "#291 selects first SystemTrayIcon when unpinned and overflow window exists";
    EXPECT_EQ(s.before, 3) << "#291 selects first SystemTrayIcon when unpinned and overflow window exists";
    EXPECT_EQ(s.after, 0) << "#291 selects first SystemTrayIcon when unpinned and overflow window exists";

    // Case 4: 0 pinned icons, ChevronIconView ancestor identified even when overflow window does not exist yet.
    s = SelectOverflowChevron({kChevronSys, kSys, kSys}, false);
    EXPECT_EQ(s.index, 0) << "ChevronIconView ancestor identifies chevron without requiring overflow window";
    EXPECT_EQ(s.reason, OverflowChevronReason::ChevronAncestor) << "ChevronIconView ancestor identifies chevron without requiring overflow window";

    // Case 5: 0 pinned icons, no chevron ancestor, no overflow window -> fail closed (must not click IME/network).
    s = SelectOverflowChevron({kSys, kSys}, false);
    EXPECT_EQ(s.index, -1) << "does not misclick SystemTrayIcon when no overflow window or chevron ancestor exists";
    EXPECT_EQ(s.reason, OverflowChevronReason::None) << "does not misclick SystemTrayIcon when no overflow window or chevron ancestor exists";

    // #529: before the overflow exists, the IME and the chevron can be siblings.
    constexpr OverflowButtonCandidate kNamed{.isSystemTrayNormal = true, .hasChevronName = true};
    s = SelectOverflowChevron({kSys, kNamed}, false);
    EXPECT_EQ(s.index, 1);
    EXPECT_EQ(s.reason, OverflowChevronReason::ChevronName);
    EXPECT_EQ(SelectOverflowChevron({kNamed, kNamed}, false).index, -1);

    // Case 6: Startup empty bridge.
    s = SelectOverflowChevron({}, true);
    EXPECT_EQ(s.index, -1) << "empty bridge returns None";
    EXPECT_EQ(s.reason, OverflowChevronReason::None) << "empty bridge returns None";

    // Case 7: Ambiguous multiple chevron ancestors -> fail closed.
    s = SelectOverflowChevron({kChevronSys, kChevronSys}, true);
    EXPECT_EQ(s.index, -1) << "multiple chevron ancestors fail closed";
    EXPECT_EQ(s.reason, OverflowChevronReason::None) << "multiple chevron ancestors fail closed";
    EXPECT_EQ(s.chevronMatches, 2) << "multiple chevron ancestors fail closed";

    // Case 8: Ambiguous anchor=true with before=2 and no chevron ancestor -> fail closed.
    s = SelectOverflowChevron({kSys, kSys, kAnchor, kSys}, true);
    EXPECT_EQ(s.index, -1) << "multiple SystemTrayIcon before anchor without chevron ancestor fail closed";
    EXPECT_EQ(s.reason, OverflowChevronReason::None) << "multiple SystemTrayIcon before anchor without chevron ancestor fail closed";
    EXPECT_TRUE(s.anchor) << "multiple SystemTrayIcon before anchor without chevron ancestor fail closed";
    EXPECT_EQ(s.before, 2) << "multiple SystemTrayIcon before anchor without chevron ancestor fail closed";

    // Case 9: Non-tray buttons interleaved before chevron.
    s = SelectOverflowChevron({kOther, kSys, kAnchor, kSys}, true);
    EXPECT_EQ(s.index, 1) << "non-tray buttons interleaved before chevron preserve exact chevron index";
    EXPECT_EQ(s.reason, OverflowChevronReason::BeforeAnchor) << "non-tray buttons interleaved before chevron preserve exact chevron index";
}

} // namespace

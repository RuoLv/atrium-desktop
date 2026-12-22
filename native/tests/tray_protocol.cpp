// The tray host's callback protocol (shell/tray_protocol.h): the notifications the
// shell sends for each action and how they are packed, per NOTIFYICON_VERSION.
#include "shell/tray_host.h"
#include "shell/tray_protocol.h"

#include <gtest/gtest.h>

#include <iterator>
#include <vector>

using namespace atrium::tray;

namespace {

TEST(TrayProtocolTest, RestoreOnlyWhenMaximizedWindowSpillsOverMenuBar)
{
    const MONITORINFO display{sizeof(MONITORINFO), {0, 0, 3200, 2000}, {0, 42, 3200, 2000}};
    const TrayRestore before{nullptr, 0, display.rcWork};
    EXPECT_TRUE(before.NeedsCorrection(display, RECT{-11, -11, 3211, 2011}));
    EXPECT_FALSE(before.NeedsCorrection(display, display.rcWork));
    EXPECT_FALSE(before.NeedsCorrection(display, RECT{-11, 31, 3211, 2011}));
    EXPECT_FALSE(before.NeedsCorrection(display, RECT{0, 0, 1600, 2000}));
    const TrayRestore fullscreen{nullptr, 0, display.rcMonitor};
    EXPECT_FALSE(fullscreen.NeedsCorrection(display, display.rcMonitor));
}

TEST(TrayProtocolTest, CallbackSequencesAndEncoding)
{
    using V = std::vector<UINT>;
    EXPECT_EQ(CallbackSequence(HostAction::Left, 0), (V{WM_MOUSEMOVE, WM_LBUTTONDOWN, WM_LBUTTONUP})) << "v0 left: no NIN_SELECT";
    EXPECT_EQ(CallbackSequence(HostAction::Left, 3), (V{WM_MOUSEMOVE, WM_LBUTTONDOWN, WM_LBUTTONUP, NIN_SELECT})) << "v3 left ends in NIN_SELECT";
    EXPECT_EQ(CallbackSequence(HostAction::Left, 4), (V{WM_MOUSEMOVE, WM_LBUTTONDOWN, WM_LBUTTONUP, NIN_SELECT})) << "v4 left ends in NIN_SELECT";
    EXPECT_EQ(CallbackSequence(HostAction::Right, 0), (V{WM_MOUSEMOVE, WM_RBUTTONDOWN, WM_RBUTTONUP})) << "v0 right: no WM_CONTEXTMENU";
    EXPECT_EQ(CallbackSequence(HostAction::Right, 4), (V{WM_MOUSEMOVE, WM_RBUTTONDOWN, WM_RBUTTONUP, WM_CONTEXTMENU})) << "v4 right ends in WM_CONTEXTMENU";
    EXPECT_EQ(CallbackSequence(HostAction::Middle, 4), (V{WM_MOUSEMOVE, WM_MBUTTONDOWN, WM_MBUTTONUP})) << "middle";
    EXPECT_EQ(CallbackSequence(HostAction::DoubleContinuation, 4), (V{WM_LBUTTONDBLCLK, WM_LBUTTONUP}))
        << "the second click of a double click never repeats the first";
    EXPECT_EQ(CallbackSequence(HostAction::Double, 4), (V{WM_MOUSEMOVE, WM_LBUTTONDOWN, WM_LBUTTONUP, NIN_SELECT, WM_LBUTTONDBLCLK, WM_LBUTTONUP}))
        << "a whole double click is a click and its continuation";
    EXPECT_TRUE(CallbackSequence(HostAction::PopupOpen, 3).empty()) << "popup requests are version 4 only";
    EXPECT_TRUE(CallbackSequence(HostAction::PopupClose, 0).empty()) << "popup requests are version 4 only";
    EXPECT_EQ(CallbackSequence(HostAction::PopupOpen, 4), (V{NIN_POPUPOPEN})) << "v4 popup requests";
    EXPECT_EQ(CallbackSequence(HostAction::PopupClose, 4), (V{NIN_POPUPCLOSE})) << "v4 popup requests";
    EXPECT_EQ(CallbackSequence(HostAction::HoverIn, 0), (V{WM_MOUSEMOVE})) << "hover is a mouse move";
    EXPECT_EQ(CallbackSequence(HostAction::Open, 0), (V{WM_LBUTTONDOWN, WM_LBUTTONUP})) << "opening from the bar is a click without the pointer's arrival";
    EXPECT_EQ(CallbackSequence(HostAction::Open, 4), (V{WM_LBUTTONDOWN, WM_LBUTTONUP, NIN_SELECT}))
        << "opening from the bar is a click without the pointer's arrival";

    WPARAM w = 0;
    LPARAM l = 0;
    EncodeCallback(0, 7, WM_LBUTTONUP, POINT{100, 200}, w, l);
    EXPECT_EQ(w, 7u) << "v0: the id in wParam, the notification in lParam";
    EXPECT_EQ(l, LPARAM(WM_LBUTTONUP)) << "v0: the id in wParam, the notification in lParam";
    EncodeCallback(4, 7, WM_CONTEXTMENU, POINT{-1200, 2000}, w, l);
    EXPECT_EQ(LOWORD(l), WM_CONTEXTMENU) << "v4: the notification and the id in lParam";
    EXPECT_EQ(HIWORD(l), 7u) << "v4: the notification and the id in lParam";
    EXPECT_EQ(short(LOWORD(w)), -1200) << "v4: the pointer in wParam, negative monitors too";
    EXPECT_EQ(short(HIWORD(w)), 2000) << "v4: the pointer in wParam, negative monitors too";
}

TEST(TrayProtocolTest, YieldPolicyOtherProcess)
{
    using atrium::TrayHostYieldPolicy;
    using atrium::TrayHostYieldReason;

    // 1. OtherProcess yields while another tray host is first, and recovers immediately once Explorer is first again.
    TrayHostYieldPolicy p;
    EXPECT_FALSE(p.OnShellPid(100, false)) << "initial shell pid does not report prior yield";
    EXPECT_TRUE(p.OnOtherProcess()) << "other process yields";
    EXPECT_TRUE(p.Yielded()) << "other process yields";
    EXPECT_EQ(p.Reason(), TrayHostYieldReason::OtherProcess) << "other process yields";
    EXPECT_FALSE(p.OnOtherProcess()) << "repeat other process does not re-notify";
    EXPECT_TRUE(p.Yielded()) << "repeat other process does not re-notify";

    bool newlyYielded = true;
    EXPECT_TRUE(p.OnExplorerFirst(1000, newlyYielded)) << "explorer first after other process exits clears yield and allows reclaim";
    EXPECT_FALSE(newlyYielded) << "explorer first after other process exits clears yield and allows reclaim";
    EXPECT_FALSE(p.Yielded()) << "explorer first after other process exits clears yield and allows reclaim";
    EXPECT_EQ(p.Reason(), TrayHostYieldReason::None) << "explorer first after other process exits clears yield and allows reclaim";
    EXPECT_FALSE(p.OnFirst()) << "OnFirst resets rapidLosses after reclaim";
    EXPECT_FALSE(p.Yielded()) << "OnFirst resets rapidLosses after reclaim";
    EXPECT_EQ(p.rapidLosses, 0) << "OnFirst resets rapidLosses after reclaim";
}

TEST(TrayProtocolTest, YieldPolicyRapidLoss)
{
    using atrium::TrayHostYieldPolicy;
    using atrium::TrayHostYieldReason;

    // 2. RapidLoss debounces losses < kLossSampleMs, trips on the 6th sampled loss within 5s with a flat 60s backoff, and resets on OnFirst().
    TrayHostYieldPolicy p;
    p.OnShellPid(100, false);
    bool newlyYielded = false;

    // Losses spaced > 5s apart do not accumulate.
    EXPECT_TRUE(p.OnExplorerFirst(1000, newlyYielded)) << "loss 1";
    EXPECT_FALSE(newlyYielded) << "loss 1";
    EXPECT_TRUE(p.OnExplorerFirst(7000, newlyYielded)) << "loss after >5s resets window";
    EXPECT_FALSE(newlyYielded) << "loss after >5s resets window";
    EXPECT_EQ(p.rapidLosses, 1) << "loss after >5s resets window";

    // Mid-burst OnFirst() resets rapidLosses (5 sampled losses >= 400ms apart).
    for (int i = 0; i < 4; ++i) {
        EXPECT_TRUE(p.OnExplorerFirst(7400 + ULONGLONG(i) * 400, newlyYielded)) << "burst before OnFirst";
        EXPECT_FALSE(newlyYielded) << "burst before OnFirst";
    }
    EXPECT_EQ(p.rapidLosses, 5) << "5 losses within 5s do not yield yet";
    EXPECT_FALSE(p.Yielded()) << "5 losses within 5s do not yield yet";
    EXPECT_FALSE(p.OnFirst()) << "OnFirst resets rapidLosses mid-burst";
    EXPECT_EQ(p.rapidLosses, 0) << "OnFirst resets rapidLosses mid-burst";

    // 6 sampled losses within 5s trips RapidLoss (60s backoff, expiring at 75000).
    for (int i = 0; i < 5; ++i) {
        EXPECT_TRUE(p.OnExplorerFirst(10000 + ULONGLONG(i) * 500, newlyYielded)) << "losses 1..5 within 5s allow reclaim";
        EXPECT_FALSE(newlyYielded) << "losses 1..5 within 5s allow reclaim";
        EXPECT_FALSE(p.Yielded()) << "losses 1..5 within 5s allow reclaim";
    }
    EXPECT_FALSE(p.OnExplorerFirst(15000, newlyYielded)) << "6th loss within 5s trips RapidLoss";
    EXPECT_TRUE(newlyYielded) << "6th loss within 5s trips RapidLoss";
    EXPECT_TRUE(p.Yielded()) << "6th loss within 5s trips RapidLoss";
    EXPECT_EQ(p.Reason(), TrayHostYieldReason::RapidLoss) << "6th loss within 5s trips RapidLoss";
    EXPECT_FALSE(p.OnExplorerFirst(74999, newlyYielded)) << "stays yielded before 60s backoff expires";
    EXPECT_FALSE(newlyYielded) << "stays yielded before 60s backoff expires";
    EXPECT_TRUE(p.Yielded()) << "stays yielded before 60s backoff expires";
    EXPECT_EQ(p.Reason(), TrayHostYieldReason::RapidLoss) << "stays yielded before 60s backoff expires";
    EXPECT_TRUE(p.OnExplorerFirst(75000, newlyYielded)) << "retries and clears yield once 60s backoff expires";
    EXPECT_FALSE(newlyYielded) << "retries and clears yield once 60s backoff expires";
    EXPECT_FALSE(p.Yielded()) << "retries and clears yield once 60s backoff expires";
    EXPECT_EQ(p.Reason(), TrayHostYieldReason::None) << "retries and clears yield once 60s backoff expires";
    EXPECT_FALSE(p.OnFirst()) << "OnFirst resets count after backoff recovery";
    EXPECT_EQ(p.rapidLosses, 0) << "OnFirst resets count after backoff recovery";
}

TEST(TrayProtocolTest, YieldPolicyStartAllBack)
{
    using atrium::TrayHostYieldPolicy;
    using atrium::TrayHostYieldReason;

    // 3. StartAllBack stays permanently yielded across > 60s and OnFirst(), clearing only on a new shellPid without StartAllBack.
    TrayHostYieldPolicy p;
    EXPECT_FALSE(p.OnShellPid(200, true)) << "StartAllBack yields immediately on shell pid detection";
    EXPECT_TRUE(p.Yielded()) << "StartAllBack yields immediately on shell pid detection";
    EXPECT_EQ(p.Reason(), TrayHostYieldReason::StartAllBack) << "StartAllBack yields immediately on shell pid detection";
    EXPECT_FALSE(p.OnFirst()) << "StartAllBack stays yielded even if our hidden window becomes first";
    EXPECT_TRUE(p.Yielded()) << "StartAllBack stays yielded even if our hidden window becomes first";
    EXPECT_EQ(p.Reason(), TrayHostYieldReason::StartAllBack) << "StartAllBack stays yielded even if our hidden window becomes first";
    bool newlyYielded = false;
    EXPECT_FALSE(p.OnExplorerFirst(1000, newlyYielded)) << "StartAllBack remains yielded on Explorer first check";
    EXPECT_FALSE(newlyYielded) << "StartAllBack remains yielded on Explorer first check";
    EXPECT_TRUE(p.Yielded()) << "StartAllBack remains yielded on Explorer first check";
    EXPECT_EQ(p.Reason(), TrayHostYieldReason::StartAllBack) << "StartAllBack remains yielded on Explorer first check";
    EXPECT_FALSE(p.OnExplorerFirst(100000, newlyYielded)) << "StartAllBack stays yielded past 60s";
    EXPECT_FALSE(newlyYielded) << "StartAllBack stays yielded past 60s";
    EXPECT_TRUE(p.Yielded()) << "StartAllBack stays yielded past 60s";
    EXPECT_EQ(p.Reason(), TrayHostYieldReason::StartAllBack) << "StartAllBack stays yielded past 60s";
    EXPECT_FALSE(p.OnOtherProcess()) << "StartAllBack reason preserved across OnOtherProcess";
    EXPECT_EQ(p.Reason(), TrayHostYieldReason::StartAllBack) << "StartAllBack reason preserved across OnOtherProcess";
    EXPECT_FALSE(p.OnShellPid(200, false)) << "same shell pid keeps StartAllBack yield";
    EXPECT_TRUE(p.Yielded()) << "same shell pid keeps StartAllBack yield";
    EXPECT_TRUE(p.OnShellPid(300, false)) << "new shell pid without StartAllBack clears yield";
    EXPECT_FALSE(p.Yielded()) << "new shell pid without StartAllBack clears yield";
    EXPECT_EQ(p.Reason(), TrayHostYieldReason::None) << "new shell pid without StartAllBack clears yield";
    EXPECT_TRUE(p.OnExplorerFirst(101000, newlyYielded)) << "reclaim allowed after shell restart";
    EXPECT_FALSE(newlyYielded) << "reclaim allowed after shell restart";
    EXPECT_FALSE(p.Yielded()) << "reclaim allowed after shell restart";
}

TEST(TrayProtocolTest, DecideHostForwardResult)
{
    EXPECT_EQ(DecideHostForwardResult(NIM_ADD, true, TRUE, false, false), TRUE) << "accepted forward is preserved";
    EXPECT_EQ(DecideHostForwardResult(NIM_MODIFY, true, 42, false, false), 42) << "non-zero forward result is preserved";
    EXPECT_EQ(DecideHostForwardResult(NIM_ADD, false, 0, false, false), TRUE) << "missing shell accepts NIM_ADD";
    EXPECT_EQ(DecideHostForwardResult(NIM_DELETE, false, 0, false, false), 0) << "missing shell does not turn unknown NIM_DELETE into TRUE";
    EXPECT_EQ(DecideHostForwardResult(NIM_DELETE, false, 0, true, false), TRUE) << "missing shell accepts NIM_DELETE for known icon";

    EXPECT_EQ(DecideHostForwardResult(NIM_ADD, true, 0, false, true), TRUE) << "refused NIM_ADD from valid live window is accepted";
    EXPECT_EQ(DecideHostForwardResult(NIM_ADD, true, 0, false, false), 0) << "refused NIM_ADD from invalid/shell window stays 0";
    EXPECT_EQ(DecideHostForwardResult(NIM_MODIFY, true, 0, true, true), TRUE) << "refused NIM_MODIFY for known icon is accepted";
    EXPECT_EQ(DecideHostForwardResult(NIM_MODIFY, true, 0, false, true), 0) << "refused NIM_MODIFY for unknown key stays 0 for probing";
    EXPECT_EQ(DecideHostForwardResult(NIM_SETVERSION, true, 0, true, true), TRUE) << "refused NIM_SETVERSION for known icon is accepted";
    EXPECT_EQ(DecideHostForwardResult(NIM_SETVERSION, true, 0, false, true), 0) << "refused NIM_SETVERSION for unknown key stays 0";
    EXPECT_EQ(DecideHostForwardResult(NIM_DELETE, true, 0, true, true), TRUE) << "refused NIM_DELETE for known icon is accepted";
    EXPECT_EQ(DecideHostForwardResult(NIM_DELETE, true, 0, false, true), 0) << "refused NIM_DELETE for unknown icon stays 0";
}

TEST(TrayProtocolTest, IconFlash)
{
    constexpr uint64_t kPicA = 0x1111, kPicB = 0x2222, kPicC = 0x3333;

    // One-off icon update and repeated identical updates do not flash.
    {
        IconFlashState s;
        EXPECT_FALSE(RecordIconPicture(s, 1000, kPicA)) << "initial picture is not a flash";
        EXPECT_FALSE(RecordIconPicture(s, 2000, kPicA)) << "same picture again is not a flash";
        EXPECT_FALSE(RecordIconPicture(s, 3000, kPicA)) << "repeated identical picture is not a flash";
        EXPECT_FALSE(RecordIconPicture(s, 10000, kPicB)) << "one-off icon update is not a flash";
        EXPECT_FALSE(RecordIconPicture(s, 10500, kPicC)) << "two updates alone are not a flash";
    }

    // 1000 +/- 30 ms jittered alternation: detected within ~2.2 s, never drops while ongoing, ends within ~4.5 s.
    {
        IconFlashState s;
        const int jitter[] = {+30, -30, +25, -20, +30, +30, -30, +15, -25, +30};
        ULONGLONG t = 10000;
        ULONGLONG detectedAt = 0;
        for (int i = 0; i < 60; ++i) {
            const uint64_t pic = (i % 2 == 0) ? kPicA : kPicB;
            if (detectedAt != 0)
                EXPECT_GT(s.until, t) << "ongoing 1 Hz alternation never drops between updates";
            const bool flashing = RecordIconPicture(s, t, pic);
            if (flashing && detectedAt == 0)
                detectedAt = t;
            t += ULONGLONG(1000 + jitter[size_t(i) % std::size(jitter)]);
        }
        EXPECT_NE(detectedAt, 0ULL) << "1000 +/- 30 ms alternation is detected within 2.2 s";
        EXPECT_LE(detectedAt - 10000, 2200ULL) << "1000 +/- 30 ms alternation is detected within 2.2 s";
        EXPECT_GT(s.until, t - 1030) << "flash ends within ~4.5 s after stopping";
        EXPECT_LE(s.until, t - 970 + 4500) << "flash ends within ~4.5 s after stopping";
        EXPECT_LE(s.until, (t - 970) + 4500) << "flash is off by +4.5 s after last change";
        EXPECT_FALSE(s.until > (t - 970) + 4500) << "flash is off by +4.5 s after last change";
    }
}

TEST(TrayProtocolTest, ResolveHostIconRect)
{
    const RECT clicked{100, 200, 140, 240};
    const RECT hovered{-400, 100, -360, 140};
    const RECT anchor{1800, 1390, 1830, 1430};
    const RECT empty{};
    auto eq = [](RECT a, RECT b) { return EqualRect(&a, &b) != FALSE; };

    const RECT unknown = ResolveHostIconRect(L"", L"guid:a", clicked, L"guid:b", hovered, anchor);
    EXPECT_TRUE(IsRectEmpty(&unknown)) << "unknown icon returns empty rect for Explorer forwarding";
    EXPECT_TRUE(eq(ResolveHostIconRect(L"guid:a", L"guid:a", clicked, L"guid:b", hovered, anchor), clicked)) << "clicked icon gets its clicked cell rect";
    EXPECT_TRUE(eq(ResolveHostIconRect(L"guid:a", L"guid:a", clicked, L"guid:a", hovered, anchor), clicked)) << "clicked cell takes priority over hovered cell";
    EXPECT_TRUE(eq(ResolveHostIconRect(L"guid:a", L"guid:a", empty, L"guid:a", hovered, anchor), hovered)) << "empty clicked rect falls back to hovered cell";
    EXPECT_TRUE(eq(ResolveHostIconRect(L"guid:b", L"guid:a", clicked, L"guid:b", hovered, anchor), hovered))
        << "hovered icon gets its hovered cell rect including negative monitor coords";
    EXPECT_TRUE(eq(ResolveHostIconRect(L"guid:c", L"guid:a", clicked, L"guid:b", hovered, anchor), anchor)) << "other known icon falls back to bar anchor";
}

TEST(TrayProtocolTest, UpdateHostIconVersionInfersV4WhenSetVersionMissedAndHonoursExplicitVersion)
{
    // Qt/v4 icon whose NIM_SETVERSION was missed (or learnt via NIM_MODIFY): NIF_SHOWTIP infers v4.
    {
        UINT version = 0;
        bool explicitVersion = false;
        UpdateHostIconVersion(version, explicitVersion, NIM_ADD, NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP, true, 0);
        EXPECT_EQ(version, NOTIFYICON_VERSION_4);
        EXPECT_FALSE(explicitVersion);

        // A later NIM_SETVERSION(0) is authoritative and is not overridden by subsequent NIF_SHOWTIP updates.
        UpdateHostIconVersion(version, explicitVersion, NIM_SETVERSION, 0, true, 0);
        EXPECT_EQ(version, 0u);
        EXPECT_TRUE(explicitVersion);
        UpdateHostIconVersion(version, explicitVersion, NIM_MODIFY, NIF_TIP | NIF_SHOWTIP, true, NOTIFYICON_VERSION_4);
        EXPECT_EQ(version, 0u);
        EXPECT_TRUE(explicitVersion);
    }

    // Icon learnt via NIM_MODIFY carrying uVersion=4 (Qt's initNotifyIconData) without NIF_SHOWTIP or NIF_INFO.
    {
        UINT version = 0;
        bool explicitVersion = false;
        UpdateHostIconVersion(version, explicitVersion, NIM_MODIFY, NIF_ICON | NIF_TIP, true, NOTIFYICON_VERSION_4);
        EXPECT_EQ(version, NOTIFYICON_VERSION_4);
        EXPECT_FALSE(explicitVersion);
    }

    // Non-balloon uVersion=3 infers v3; balloon NIF_INFO must not misread uTimeout (even 3 or 4) as a version.
    {
        UINT version = 0;
        bool explicitVersion = false;
        UpdateHostIconVersion(version, explicitVersion, NIM_MODIFY, NIF_INFO, true, NOTIFYICON_VERSION_4);
        EXPECT_EQ(version, 0u) << "NIF_INFO uTimeout is never treated as uVersion";
        UpdateHostIconVersion(version, explicitVersion, NIM_ADD, NIF_MESSAGE | NIF_ICON, true, NOTIFYICON_VERSION);
        EXPECT_EQ(version, NOTIFYICON_VERSION);
        EXPECT_FALSE(explicitVersion);
    }

    // Plain v0 icon stays v0 across NIM_ADD and NIM_MODIFY.
    {
        UINT version = 0;
        bool explicitVersion = false;
        UpdateHostIconVersion(version, explicitVersion, NIM_ADD, NIF_MESSAGE | NIF_ICON | NIF_TIP, true, 0);
        UpdateHostIconVersion(version, explicitVersion, NIM_MODIFY, NIF_TIP, true, 0);
        EXPECT_EQ(version, 0u);
        EXPECT_FALSE(explicitVersion);
    }

    // Truncated packet (hasVersion == false) ignores uVersion and NIM_SETVERSION, but still honours NIF_SHOWTIP.
    {
        UINT version = 0;
        bool explicitVersion = false;
        UpdateHostIconVersion(version, explicitVersion, NIM_SETVERSION, 0, false, NOTIFYICON_VERSION_4);
        EXPECT_EQ(version, 0u);
        EXPECT_FALSE(explicitVersion);
        UpdateHostIconVersion(version, explicitVersion, NIM_ADD, NIF_ICON, false, NOTIFYICON_VERSION_4);
        EXPECT_EQ(version, 0u);
        UpdateHostIconVersion(version, explicitVersion, NIM_MODIFY, NIF_SHOWTIP, false, 0);
        EXPECT_EQ(version, NOTIFYICON_VERSION_4);
    }
}

} // namespace

// Pure Stage Manager foreground, overlay, split-screen, button-hold, and spring-load rules.
#pragma once

#include <windows.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace atrium {

struct StageOverlayRule {
    std::wstring_view className;
    std::wstring_view processName; // empty matches any process; otherwise basename case-insensitive
};

// Keep every system overlay exclusion in one place; extended from the diagnostics log in core.log.
inline std::span<const StageOverlayRule> StageSystemOverlayRules()
{
    static constexpr std::array<StageOverlayRule, 21> kRules = {{
        // Snap Assist, Snap Layouts drop bar, Task View, Alt+Tab.
        {L"XamlExplorerHostIslandWindow", {}},
        {L"MultitaskingViewFrame", {}},
        {L"ForegroundStaging", {}},
        // Input switcher.
        {L"Shell_InputSwitchTopLevelWindow", {}},
        // Start, Search, Action Center / Notifications, and ShellHost CoreWindows.
        {L"Windows.UI.Core.CoreWindow", L"StartMenuExperienceHost.exe"},
        {L"Windows.UI.Core.CoreWindow", L"SearchHost.exe"},
        {L"Windows.UI.Core.CoreWindow", L"SearchApp.exe"},
        {L"Windows.UI.Core.CoreWindow", L"SearchUI.exe"},
        {L"Windows.UI.Core.CoreWindow", L"ShellExperienceHost.exe"},
        {L"Windows.UI.Core.CoreWindow", L"ShellHost.exe"},
        // Tray overflow and taskbars.
        {L"TopLevelWindowForOverflowXamlIsland", {}},
        {L"NotifyIconOverflowWindow", {}},
        {L"Shell_TrayWnd", {}},
        {L"Shell_SecondaryTrayWnd", {}},
        // OLE drag images.
        {L"SysDragImage", {}},
        // Windows 11 share tray shown while dragging files (Drag/Drop Tray) and shell XAML flyouts;
        // extend this table from the stage diagnostics log if another build introduces a distinct host/class.
        {L"WinUIDesktopWin32WindowClass", L"ShellHost.exe"},
        {L"WinUIDesktopWin32WindowClass", L"ShellExperienceHost.exe"},
        {L"Xaml_WindowedPopupClass", L"ShellHost.exe"},
        {L"Xaml_WindowedPopupClass", L"ShellExperienceHost.exe"},
        {L"Xaml_WindowedPopupClass", L"StartMenuExperienceHost.exe"},
        {L"Xaml_WindowedPopupClass", L"SearchHost.exe"},
    }};
    return kRules;
}

inline std::wstring_view ProcessImageBasename(std::wstring_view path)
{
    const size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring_view::npos ? path : path.substr(slash + 1);
}

inline bool StageEqualIgnoreCaseAscii(std::wstring_view a, std::wstring_view b)
{
    if (a.size() != b.size())
        return false;
    auto lower = [](wchar_t c) { return (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c + (L'a' - L'A')) : c; };
    for (size_t i = 0; i < a.size(); ++i) {
        if (lower(a[i]) != lower(b[i]))
            return false;
    }
    return true;
}

inline bool IsStageSystemOverlay(std::wstring_view className, std::wstring_view processPathOrName)
{
    if (className.empty())
        return false;
    const std::wstring_view proc = ProcessImageBasename(processPathOrName);
    return std::ranges::any_of(StageSystemOverlayRules(), [&](const StageOverlayRule& rule) {
        return className == rule.className && (rule.processName.empty() || (!proc.empty() && StageEqualIgnoreCaseAscii(proc, rule.processName)));
    });
}

inline bool IsStageIgnoredWindow(std::wstring_view className, std::wstring_view processPathOrName, DWORD windowPid, DWORD currentPid)
{
    return (currentPid != 0 && windowPid == currentPid) || IsStageSystemOverlay(className, processPathOrName);
}

struct StageButtonHoldState {
    bool buttonHeld = false;
    bool pendingReeval = false;
};

// Freezes stage changes while a mouse button is held and remembers a pending re-evaluation.
inline bool FreezeStageWhileButtonHeld(StageButtonHoldState& state, bool buttonHeldNow, bool candidateNeedsEval)
{
    state.buttonHeld = buttonHeldNow;
    if (!buttonHeldNow)
        return false;
    if (candidateNeedsEval)
        state.pendingReeval = true;
    return true;
}

// Re-evaluates once when a held mouse button is released after a deferred foreground change.
inline bool StepStageButtonRelease(StageButtonHoldState& state, bool buttonHeldNow)
{
    state.buttonHeld = buttonHeldNow;
    if (buttonHeldNow || !state.pendingReeval)
        return false;
    state.pendingReeval = false;
    return true;
}

enum class StageForegroundAction {
    None,
    FreezeHeld,
    RefuseIgnored,
    RefuseInvalid,
    JoinSameApp,
    JoinArranged,
    TakeStage,
};

struct StageForegroundInput {
    bool hasForeground = false;
    bool alreadyOnStage = false;
    bool mouseHeld = false;
    bool ownProcess = false;
    bool systemOverlay = false;
    bool isDragWindow = false;
    bool iconic = false;
    bool onMonitor = false;
    bool transient = false;
    bool blockedByPending = false;
    bool hasTaskItem = false;
    bool sameAppOnStage = false;
    bool frontArranged = false;
    bool stageHasArrangedOnMonitor = false;
};

inline StageForegroundAction DecideStageForeground(const StageForegroundInput& in)
{
    if (!in.hasForeground)
        return StageForegroundAction::None;
    if (in.ownProcess || in.systemOverlay)
        return StageForegroundAction::RefuseIgnored;
    if (in.alreadyOnStage)
        return StageForegroundAction::None;
    if (in.mouseHeld)
        return StageForegroundAction::FreezeHeld;
    if (in.isDragWindow || in.iconic || !in.onMonitor || in.transient || in.blockedByPending || !in.hasTaskItem)
        return StageForegroundAction::RefuseInvalid;
    if (in.sameAppOnStage)
        return StageForegroundAction::JoinSameApp;
    if (in.frontArranged && in.stageHasArrangedOnMonitor)
        return StageForegroundAction::JoinArranged;
    return StageForegroundAction::TakeStage;
}

inline const wchar_t* StageForegroundRuleName(StageForegroundAction action, bool ownProcess, bool isDesktop, bool isDragWindow, bool iconic, bool offMonitor,
                                              bool transient, bool blockedByPending)
{
    switch (action) {
    case StageForegroundAction::None: return L"already-staged";
    case StageForegroundAction::FreezeHeld: return L"mouse-held";
    case StageForegroundAction::RefuseIgnored: return ownProcess ? L"own-process" : L"system-overlay";
    case StageForegroundAction::RefuseInvalid:
        if (isDragWindow)
            return L"drag-window";
        if (iconic)
            return L"iconic";
        if (offMonitor)
            return L"off-monitor";
        if (transient)
            return L"transient";
        if (blockedByPending)
            return L"pending-pick";
        return isDesktop ? L"desktop" : L"untracked";
    case StageForegroundAction::JoinSameApp: return L"join-same-app";
    case StageForegroundAction::JoinArranged: return L"join-arranged";
    case StageForegroundAction::TakeStage: return L"take-stage";
    }
    return L"unknown";
}

// Excludes arranged windows mostly hidden behind higher Z-order arranged windows when capturing a snap group.
inline bool IsStageRectMostlyCovered(const RECT& candidate, std::span<const RECT> frontRects)
{
    const int64_t width = std::max<LONG>(0, candidate.right - candidate.left);
    const int64_t height = std::max<LONG>(0, candidate.bottom - candidate.top);
    const int64_t area = width * height;
    if (area <= 0)
        return true;
    return std::ranges::any_of(frontRects, [&](const RECT& front) {
        const int64_t ow = std::max<LONG>(0, std::min(candidate.right, front.right) - std::max(candidate.left, front.left));
        const int64_t oh = std::max<LONG>(0, std::min(candidate.bottom, front.bottom) - std::max(candidate.top, front.top));
        return ow * oh * 2 >= area;
    });
}

struct StageSpringLoadState {
    int hoverIndex = -1;
    std::vector<std::wstring> hoverKeys;
    bool timerArmed = false;
    bool suppressed = false;
    int suppressedIndex = -1;
};

struct StageSpringHoverResult {
    bool startTimer = false;
    bool killTimer = false;
    bool hoverChanged = false;
};

inline StageSpringHoverResult StepStageSpringHover(StageSpringLoadState& state, int hitIndex, const std::vector<std::wstring>& hitKeys)
{
    StageSpringHoverResult res;
    if (hitIndex < 0 || hitKeys.empty()) {
        state.suppressed = false;
        state.suppressedIndex = -1;
        res.hoverChanged = state.hoverIndex != -1;
        res.killTimer = state.timerArmed;
        state.hoverIndex = -1;
        state.hoverKeys.clear();
        state.timerArmed = false;
        return res;
    }
    if (state.suppressed) {
        if (hitIndex == state.suppressedIndex) {
            res.hoverChanged = state.hoverIndex != hitIndex;
            state.hoverIndex = hitIndex;
            return res;
        }
        state.suppressed = false;
        state.suppressedIndex = -1;
    }
    if (state.hoverKeys == hitKeys) {
        res.hoverChanged = state.hoverIndex != hitIndex;
        state.hoverIndex = hitIndex;
        return res;
    }
    res.hoverChanged = true;
    res.killTimer = state.timerArmed;
    res.startTimer = true;
    state.hoverIndex = hitIndex;
    state.hoverKeys = hitKeys;
    state.timerArmed = true;
    return res;
}

inline bool TriggerStageSpringLoad(StageSpringLoadState& state, std::vector<std::wstring>& outKeys)
{
    if (!state.timerArmed || state.hoverKeys.empty())
        return false;
    outKeys = state.hoverKeys;
    state.suppressed = true;
    state.suppressedIndex = state.hoverIndex;
    state.timerArmed = false;
    state.hoverKeys.clear();
    return true;
}

inline StageSpringHoverResult ResetStageSpringLoad(StageSpringLoadState& state)
{
    const StageSpringHoverResult res{false, state.timerArmed, state.hoverIndex != -1};
    state = {};
    return res;
}

struct StageWindowProbe {
    HWND hwnd = nullptr;
    std::wstring className;
    std::wstring processName;
    DWORD pid = 0;
    bool arranged = false;
    bool ownProcess = false;
    bool systemOverlay = false;
};

bool IsStageWindowArranged(HWND window);
bool IsStageSystemOverlayWindow(HWND window);
bool QueryStageMouseButtonsHeld();
StageWindowProbe ProbeStageWindow(HWND window);

} // namespace atrium

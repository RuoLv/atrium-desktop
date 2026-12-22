// Bar stacking guard and auto-hide cover detection: keeps the bar topmost
// unless a full-screen or maximized app covers its monitor, or the user is
// interacting with a revealed system taskbar.
#include "bar.h"
#include "bar_stacking.h"

#include "desktop_helpers.h"
#include "log.h"
#include "shell/games.h"
#include "shell/shell_taskbar.h"
#include "win32_path.h"

#include <dwmapi.h>
#include <shellapi.h>

#include <algorithm>
#include <array>
#include <cwchar>
#include <iterator>
#include <map>
#include <utility>
#include <vector>

namespace atrium {

namespace {

constexpr UINT kGuardFastMs = 150; // while below a system taskbar the user is using

enum class TrayAction { None, Done, Raise };

// Windows the bar never climbs over: menus, tooltips, the shell's own
// surfaces, input method windows.
bool IgnoredCover(HWND w, bool allowFullscreenRaise = false)
{
    wchar_t cls[96] = {};
    GetClassNameW(w, cls, 96);
    const LONG_PTR style = GetWindowLongPtrW(w, GWL_STYLE);
    const LONG_PTR ex = GetWindowLongPtrW(w, GWL_EXSTYLE);
    const HWND fg = GetForegroundWindow();
    RECT r{};
    const bool coversMon = GetWindowRect(w, &r) && CoversMonitor(w, r);
    const bool isFg = fg && w == fg;
    const bool ownerFg = fg && GetWindow(w, GW_OWNER) == fg;
    if (ShouldIgnoreTopmostOverlayWindow(cls, style, ex, isFg, ownerFg, coversMon))
        return true;
    // The window in front over its whole screen (a topmost capture layer or true full-screen
    // app) has the screen: the bar does not push itself over it (#264). A non-topmost maximized
    // app whose custom frame reaches the monitor edges (#326) is NOT exempt if the bar lost topmost.
    if (!IsGameWindow(w) && coversMon) {
        if ((ex & WS_EX_TOPMOST) != 0 && !(allowFullscreenRaise && IsEdgeSummonAllowlistedWindow(w)))
            return true;
        if (!allowFullscreenRaise && (isFg || ownerFg) && FillsScreen(w))
            return true;
    }
    return IsCloakedWindow(w);
}

bool AllowRaise(std::map<HWND, std::pair<int, ULONGLONG>>& raises, HWND target)
{
    // Only competing topmost windows participate in the anti-fight raise cap; a normal window
    // above the bar means the bar itself lost WS_EX_TOPMOST and must always recover.
    if (target && (GetWindowLongPtrW(target, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0)
        return true;
    const ULONGLONG now = GetTickCount64();
    for (auto it = raises.begin(); it != raises.end();)
        it = now - it->second.second > 10000 || !IsWindow(it->first) ? raises.erase(it) : std::next(it);
    auto& count = raises.try_emplace(target, 0, now).first->second;
    if (++count.first > 4) {
        if (count.first == 5) {
            wchar_t cls[64] = {};
            GetClassNameW(target, cls, 64);
            Log(L"bar: %s keeps covering the bar; leaving it in front", cls);
        }
        return false;
    }
    return true;
}

bool TrayOverlaps(HWND tray, const RECT& bar, RECT& trayRect)
{
    // Keep-window mode leaves Explorer's HWND visible and moving, but with no pixels (#473).
    RECT overlap{};
    return tray && IsWindowVisible(tray) && GetWindowRect(tray, &trayRect) && IntersectRect(&overlap, &trayRect, &bar) && overlap.right - overlap.left > 2 &&
           overlap.bottom - overlap.top > 2 && !IsCleared(tray);
}

TrayAction GuardTrayTaskbar(HWND visual, HWND input, HWND tray, bool trayOver, bool trayAbove, const RECT& trayRect, const RECT& ours, bool& belowTray,
                            bool& trayHeldUp, std::map<HWND, std::pair<int, ULONGLONG>>& raises, UINT_PTR guardTimer, UINT guardMs)
{
    if (trayOver) {
        POINT cur{};
        GetCursorPos(&cur);
        HWND fg = GetForegroundWindow();
        wchar_t fgCls[64] = {};
        GetClassNameW(fg, fgCls, 64);
        // The pointer counts on the system taskbar outside the bar: over the bar it is meant for the bar.
        const bool usingTray = (PtInRect(&trayRect, cur) && !PtInRect(&ours, cur)) || fg == tray ||
                               wcscmp(fgCls, L"TopLevelWindowForOverflowXamlIsland") == 0 || wcscmp(fgCls, L"Shell_TrayWnd") == 0;
        if (usingTray) {
            // The revealed taskbar stays in front; it slides away again by itself.
            if (!trayAbove) {
                SetWindowPos(visual, tray, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
                SetWindowPos(input, visual, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
                if (!belowTray)
                    Log(L"bar: below the revealed system taskbar (pointer %ld,%ld, foreground %s)", cur.x, cur.y, fgCls);
            }
            if (!belowTray) // the system taskbar gets the pointer now: watch for it coming back to the bar
                SetTimer(input, guardTimer, kGuardFastMs, nullptr);
            belowTray = true;
            return TrayAction::Done;
        }
        if (trayAbove) {
            const bool wasBelow = belowTray;
            if (wasBelow)
                SetTimer(input, guardTimer, guardMs, nullptr);
            belowTray = false;
            const bool wasHeld = trayHeldUp;
            trayHeldUp = true;
            if (!AllowRaise(raises, tray))
                return TrayAction::Done;
            if (wasBelow || !wasHeld)
                Log(L"bar: over the system taskbar, which an app holds up");
            return TrayAction::Raise;
        }
    }
    if (belowTray) {
        Log(L"bar: the system taskbar went down again");
        SetTimer(input, guardTimer, guardMs, nullptr);
    }
    belowTray = false;
    trayHeldUp = trayOver;
    return TrayAction::None;
}

bool ExclusiveD3dInFront(HMONITOR monitor)
{
    HWND fg = GetForegroundWindow();
    HWND root = fg ? GetAncestor(fg, GA_ROOT) : nullptr;
    if (!root || IsIconic(root) || MonitorFromWindow(root, MONITOR_DEFAULTTONULL) != monitor)
        return false;
    DWORD pid = 0;
    if (!GetWindowThreadProcessId(root, &pid) || pid == GetCurrentProcessId())
        return false;
    QUERY_USER_NOTIFICATION_STATE state{};
    return SUCCEEDED(SHQueryUserNotificationState(&state)) && state == QUNS_RUNNING_D3D_FULL_SCREEN;
}

} // namespace

bool WindowOverlapsBar(const RECT& windowBounds, const RECT& barZone)
{
    RECT overlap{};
    return IntersectRect(&overlap, &windowBounds, &barZone) != FALSE && overlap.right > overlap.left && overlap.bottom > overlap.top;
}

bool ExplorerFlyouts::Show(HWND window, HWND foreground)
{
    if (!foreground || GetWindow(window, GW_OWNER) != foreground)
        return false;
    wchar_t cls[64]{};
    GetClassNameW(window, cls, ARRAYSIZE(cls));
    if (wcscmp(cls, L"Microsoft.UI.Content.PopupWindowSiteBridge") != 0 && wcscmp(cls, L"Xaml_WindowedPopupClass") != 0)
        return false;
    if (!GetClassNameW(foreground, cls, ARRAYSIZE(cls)) || wcscmp(cls, L"CabinetWClass") != 0)
        return false;
    SetForeground(foreground);
    owner_ = foreground;
    if (std::ranges::find(popups_, window, &Popup::window) == popups_.end())
        popups_.push_back({window, {}});
    return Move(window);
}

bool ExplorerFlyouts::Hide(HWND window)
{
    return std::erase_if(popups_, [window](const Popup& popup) { return popup.window == window; }) != 0;
}

bool ExplorerFlyouts::Move(HWND window)
{
    const auto popup = std::ranges::find(popups_, window, &Popup::window);
    if (popup == popups_.end())
        return false;
    RECT bounds{};
    if (!GetWindowRect(window, &bounds) || !IsWindowVisible(window) || IsCloakedWindow(window))
        bounds = {};
    if (EqualRect(&popup->bounds, &bounds))
        return false;
    popup->bounds = bounds;
    return true;
}

bool ExplorerFlyouts::SetForeground(HWND foreground)
{
    if (popups_.empty() || owner_ == foreground)
        return false;
    popups_.clear();
    return true;
}

bool ExplorerFlyouts::Overlaps(const RECT& bar) const
{
    return std::ranges::any_of(popups_, [&](const Popup& popup) { return WindowOverlapsBar(popup.bounds, bar); });
}

bool IsMeetingShareToolbarBounds(LONG_PTR exStyle, const RECT& bounds, const RECT& barZone, float scale)
{
    if (!(exStyle & WS_EX_TOPMOST) || ((exStyle & WS_EX_TRANSPARENT) && (exStyle & WS_EX_LAYERED)))
        return false;
    if (!WindowOverlapsBar(bounds, barZone))
        return false;
    const LONG w = bounds.right - bounds.left, h = bounds.bottom - bounds.top;
    const float s = std::max(scale, 0.5f);
    return w >= LONG(100.f * s) && h >= LONG(20.f * s) && h <= LONG(140.f * s) && w > h;
}

bool IsMeetingShareExeStem(std::wstring_view exeStem)
{
    if (exeStem.empty())
        return false;
    const std::wstring stem = FoldCase(std::wstring(exeStem));
    static constexpr std::array<std::wstring_view, 9> kStems = {L"feishu",   L"lark",   L"wemeetapp", L"wemeet",  L"zoom",
                                                                L"dingtalk", L"wxwork", L"teams",     L"ms-teams"};
    return std::ranges::find(kStems, std::wstring_view(stem)) != kStems.end();
}

namespace {

bool IsWindowMeetingToolbar(HWND window, LONG_PTR ex, const RECT& bounds, const RECT& barZone, float scale)
{
    if (!IsMeetingShareToolbarBounds(ex, bounds, barZone, scale))
        return false;
    const std::wstring program = ProgramOf(window);
    if (program.empty())
        return false;
    std::wstring file = program.substr(program.find_last_of(L"\\/") + 1);
    if (file.size() > 4 && FoldCase(file.substr(file.size() - 4)) == L".exe")
        file.resize(file.size() - 4);
    return IsMeetingShareExeStem(file);
}

} // namespace

RECT Bar::BarOverlapZone() const
{
    const LONG barLeft = LONG(scene_.bar.left), barTop = LONG(scene_.bar.top), barRight = LONG(scene_.bar.right);
    const LONG barBottom = LONG(scene_.bar.bottom);
    if (barRight <= barLeft || barBottom <= barTop)
        return RECT{};
    const EdgeFrame frame{edge_, window_};
    const LONG outer = std::max<LONG>(barBottom, frame.FromArea(monitor_).bottom);
    return frame.ToArea(RECT{barLeft, barTop, barRight, outer});
}

bool Bar::ScanMonitorCover(bool checkAppCover, bool checkBarOverlap, bool checkMeetingToolbar) const
{
    if (!checkAppCover && !checkBarOverlap && !checkMeetingToolbar)
        return false;
    const RECT zone = (checkBarOverlap || checkMeetingToolbar) ? BarOverlapZone() : RECT{};
    const bool checkZone = zone.right > zone.left && zone.bottom > zone.top;
    if (!checkAppCover && !checkZone)
        return false;

    MONITORINFO mi{sizeof(mi)};
    if (checkAppCover)
        GetMonitorInfoW(hmonitor_, &mi);
    std::vector<RECT> tiles; // snapped windows in front, filling the screen together
    const DWORD selfPid = GetCurrentProcessId();
    for (HWND window = GetTopWindow(nullptr); window; window = GetWindow(window, GW_HWNDNEXT)) {
        if (ShouldSkipCoverWindow(window, selfPid))
            continue;
        const LONG_PTR ex = GetWindowLongPtrW(window, GWL_EXSTYLE);
        if ((ex & WS_EX_TRANSPARENT) && (ex & WS_EX_LAYERED))
            continue;
        const bool nonAppTransient = !(ex & WS_EX_APPWINDOW) && ((ex & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE)) || GetWindow(window, GW_OWNER));
        if (checkZone && (checkMeetingToolbar || checkBarOverlap) && ((ex & WS_EX_TOPMOST) != 0 || (checkBarOverlap && !nonAppTransient))) {
            RECT bounds{};
            if (TryGetWindowExtendedOrRect(window, bounds)) {
                if ((ex & WS_EX_TOPMOST) != 0 && IsWindowMeetingToolbar(window, ex, bounds, zone, scale_))
                    return true;
                if (checkBarOverlap && !nonAppTransient && WindowOverlapsBar(EffectiveDodgeBounds(window, bounds), zone))
                    return true;
            }
        }
        if (checkAppCover && !nonAppTransient && WindowCoversMonitorTileOrFrame(window, hmonitor_, monitor_, mi.rcWork, tiles))
            return true;
    }
    return false;
}

void Bar::UpdateCover()
{
    const bool thisMonitorGame = GameInFront(hmonitor_);
    const bool anyGame =
        thisMonitorGame || std::ranges::any_of(displays_, [this](const DisplayInfo& d) { return d.monitor != hmonitor_ && GameInFront(d.monitor); });
    SetDesktopBackdropPaused(anyGame);
    if (!visible_) {
        covered_ = revealed_ = revealedOverGame_ = false;
        edgeDwell_.Reset();
        leftAt_ = 0;
        KillTimer(input_, kPointerTimer);
        UpdateAutoHide();
        return;
    }
    // Apply the hide mode independently on each display.
    const std::wstring& mode = settings_.autoHide;
    const bool dodge = settings_.barDodge && mode != L"always";
    const bool allowFullscreenHide = mode != L"never" || settings_.barFullscreenHide;
    const bool expected = mode != L"never" && GetTickCount64() < expectCoverUntil_;
    bool knownFullScreen = false;
    bool covered = false;
    if (!allowFullscreenHide) {
        // Respect autoHide == "never" + barFullscreenHide == false for non-exclusive windows/games;
        // exclusive D3D fullscreen still owns the display.
        knownFullScreen = ExclusiveD3dInFront(hmonitor_);
        covered = knownFullScreen || (dodge && ScanMonitorCover(false, true, true));
    } else if (mode == L"never") {
        knownFullScreen = thisMonitorGame || FullScreenInFront(hmonitor_);
        covered = knownFullScreen || ScanMonitorCover(false, dodge, true);
    } else if (mode == L"always") {
        knownFullScreen = thisMonitorGame;
        covered = true;
    } else {
        knownFullScreen = thisMonitorGame;
        covered = knownFullScreen || expected || ScanMonitorCover(true, dodge, true);
    }
    if (covered == covered_) {
        if (covered_ && revealed_) {
            const bool blocked = BlocksEdgeReveal(hmonitor_);
            if (revealedOverGame_ && !blocked) {
                revealedOverGame_ = false;
            } else if (!revealedOverGame_ && blocked) {
                revealed_ = false;
                leftAt_ = 0;
            }
        }
        UpdateAutoHide();
        return;
    }
    covered_ = covered;
    edgeDwell_.Reset();
    // Maximizing with the pointer on the bar keeps it up until the pointer leaves;
    // in dodge mode, dragging a window edge down with the mouse button pressed lets it tuck right away.
    POINT p{};
    GetCursorPos(&p);
    RECT zone = EdgeZone();
    const bool draggingWindow = dodge && (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
    revealed_ = covered && !slidOut_ && !draggingWindow && PtInRect(&zone, p) && !(knownFullScreen || FullScreenInFront(hmonitor_));
    revealedOverGame_ = false;
    leftAt_ = 0;
    if (mode == L"fullscreen" || dodge)
        Log(L"bar: monitor %p %s (%s%s)", hmonitor_, covered ? L"covered: auto-hide" : L"clear", mode.c_str(), dodge ? L"+dodge" : L"");
    else
        Log(L"bar: auto-hide %s (%s)", covered ? L"always" : L"never", mode.c_str());
    if (covered)
        SetTimer(input_, kPointerTimer, kPointerMs, nullptr);
    else
        KillTimer(input_, kPointerTimer);
    UpdateAutoHide();
}

void Bar::Raise()
{
    SetWindowPos(visual_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    SetWindowPos(input_, visual_, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
}

Bar::TopWindowScan Bar::ScanAboveVisual(const RECT& area, HWND tray, bool allowFullscreenRaise) const
{
    TopWindowScan scan;
    RECT r{}, overlap{};
    for (HWND w = GetTopWindow(nullptr); w && w != visual_; w = GetWindow(w, GW_HWNDNEXT)) {
        if (w == tray) {
            scan.trayAbove = true;
            continue;
        }
        if (w == input_ || !IsWindowVisible(w))
            continue;
        DWORD pid = 0;
        GetWindowThreadProcessId(w, &pid);
        if (pid == GetCurrentProcessId() || IsCloakedWindow(w))
            continue;
        const LONG_PTR ex = GetWindowLongPtrW(w, GWL_EXSTYLE);
        if (IsClickThroughLayered(ex))
            continue;
        const bool overlapping = GetWindowRect(w, &r) && IntersectRect(&overlap, &r, &area);
        if (!(ex & WS_EX_TOPMOST)) {
            if (!IgnoredCover(w, allowFullscreenRaise)) {
                if (!scan.cover)
                    scan.cover = w; // the bar has lost its topmost place
            } else if (overlapping) {
                scan.ignoredCover = true;
            }
            continue;
        }
        if (overlapping) {
            if (!IgnoredCover(w, allowFullscreenRaise)) {
                if (!scan.cover)
                    scan.cover = w;
            } else {
                scan.ignoredCover = true;
            }
        }
    }
    return scan;
}

void Bar::PlaceWindows(const RECT& win, bool shown)
{
    const UINT show = shown ? SWP_SHOWWINDOW : SWP_HIDEWINDOW;
    const bool becomingVisible = shown && !appliedVisible_;
    const bool allowFs = revealed_ || (settings_.autoHide == L"never" && !settings_.barFullscreenHide);
    const bool wantTopmost = shown && !belowTray_ && (becomingVisible || (GetWindowLongPtrW(visual_, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0);
    const bool canRaise = wantTopmost && !ScanAboveVisual(win, ShellTaskbar(), allowFs).ignoredCover;
    const UINT visualZ = canRaise ? 0 : SWP_NOZORDER;
    SetWindowPos(visual_, HWND_TOPMOST, win.left, win.top, win.right - win.left, win.bottom - win.top, SWP_NOACTIVATE | show | visualZ);
    // Input window right below the visual one, region = the rounded shape.
    SetWindowPos(input_, visual_, win.left, win.top, win.right - win.left, win.bottom - win.top, SWP_NOACTIVATE | show);
    applied_ = win;
    appliedVisible_ = shown;
    if (becomingVisible)
        ReapplyOwnCaptureExclusion();
}

bool ShouldIgnoreTopmostCover(std::wstring_view cls, LONG_PTR style, LONG_PTR exStyle, bool isForeground, bool ownerIsForeground)
{
    return ShouldIgnoreTopmostOverlayWindow(cls, style, exStyle, isForeground, ownerIsForeground);
}

// Keeps the bar on top: hidden behind a full-screen app, below a revealed
// system taskbar that overlaps it while the user is using that taskbar (the
// pointer on it outside the bar, or the keyboard in it), and otherwise raised again when
// another topmost window covers it. A taskbar held up only by an app's
// flashing button does not push the bar down (the bar shows the app's
// attention itself). A window that keeps pushing itself over the bar
// wins after a few rounds, so two always-on-top windows never fight.
void Bar::GuardStacking(const wchar_t* why)
{
    UpdateCover();
    if (!visible_ || tucked_ || dragging_) {
        if (tucked_ && belowTray_) {
            belowTray_ = false;
            SetTimer(input_, kGuardTimer, kGuardMs, nullptr);
        }
        return;
    }
    const RECT bar = BarRect();
    RECT trayRect{};
    HWND tray = ShellTaskbar();
    const bool trayOver = TrayOverlaps(tray, bar, trayRect);
    const bool allowFs = revealed_ || (settings_.autoHide == L"never" && !settings_.barFullscreenHide);
    const TopWindowScan top = ScanAboveVisual(bar, tray, allowFs);
    const TrayAction action =
        GuardTrayTaskbar(visual_, input_, tray, trayOver, top.trayAbove, trayRect, EdgeZone(), belowTray_, trayHeldUp_, raises_, kGuardTimer, kGuardMs);
    if (action == TrayAction::Raise) {
        if (!top.ignoredCover)
            Raise(); // Up without the user (an app's button flashing): the bar stays in front.
        return;
    }
    if (action == TrayAction::Done || top.ignoredCover)
        return;
    if (!top.cover && !belowTray_ && (GetWindowLongPtrW(visual_, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0) {
        Raise();
        return;
    }
    if (!top.cover || !AllowRaise(raises_, top.cover))
        return;
    Raise();
    if (top.cover != lastCover_) {
        wchar_t cls[64] = {};
        GetClassNameW(top.cover, cls, 64);
        Log(L"bar: raised over %s (%s)", cls, why ? why : L"check");
        lastCover_ = top.cover;
    }
}

} // namespace atrium

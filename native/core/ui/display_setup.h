// What each display shows (setting displays), as Windows' display settings do: the settings app's
// Displays page sets a display's own choices; what it leaves out follows the role's default: everything
// on the primary display, widgets and the sidebar alone on any other (one newly connected). The modules'
// own switches (bar, menuBar, sidebar, stageManager, widgets) stay above these.
#pragma once

#include "bar_edge.h"
#include "settings.h"
#include "shell/displays.h"
#include "ui/stage_displays.h"

#include <algorithm>
#include <string>
#include <vector>

namespace atrium {

struct DisplayView {
    bool taskbar = true;    // the pointer's bar (dockDisplayMode follow) goes to every display instead
    BarEdge edge = BarEdge::Bottom;
    std::wstring apps = L"all"; // all | window (those with a window on this display)
    bool right = true;      // the taskbar's right side
    bool menuBar = true, stage = true, stageRight = false, widgets = true, widgetsOnRight = false;
    bool sidebar = true, sidebarOnLeft = false; // opposite Stage Manager where that shows
};

inline DisplayView DisplayViewFor(const Settings& s, const std::wstring& id, bool primary)
{
    DisplaySetup own;
    if (s.displays)
        if (const auto it = std::ranges::find(*s.displays, id, &DisplaySetup::id); it != s.displays->end())
            own = *it;
    const bool stage = own.stage.value_or(primary), stageRight = own.stageRight.value_or(s.stageOnRight);
    return {.taskbar = own.taskbar.value_or(primary),
            .edge = ParseBarEdge(own.barEdge.empty() ? s.barEdge : own.barEdge),
            .apps = own.apps.empty() ? L"all" : own.apps,
            .right = own.right.value_or(true),
            .menuBar = own.menuBar.value_or(primary),
            .stage = stage,
            .stageRight = stageRight,
            .widgets = own.widgets.value_or(true),
            .widgetsOnRight = own.widgetsOnRight.value_or(s.widgetsOnRight),
            .sidebar = own.sidebar.value_or(true),
            .sidebarOnLeft = s.stageManager && stage ? stageRight : own.sidebarOnLeft.value_or(s.sidebarOnLeft)};
}

inline bool BarFollowsPointer(const Settings& s) { return s.dockDisplayMode == L"follow"; }

// A disconnected target may be the only screen chosen for a module. Borrow the primary
// until it returns, without changing the saved choices. An explicit "off everywhere" stays off.
inline DisplayView ConnectedView(const Settings& s, const DisplayInfo& d, const std::vector<DisplayInfo>& displays)
{
    DisplayView view = DisplayViewFor(s, d.id, d.primary);
    if (!d.primary || !s.displays)
        return view;
    auto fallback = [&](bool DisplayView::* field, std::optional<bool> DisplaySetup::* choice) {
        if (view.*field || !std::ranges::any_of(*s.displays, [&](const DisplaySetup& own) { return (own.*choice).value_or(false); }))
            return;
        view.*field = std::ranges::none_of(displays, [&](const DisplayInfo& other) { return !other.primary && DisplayViewFor(s, other.id, false).*field; });
    };
    fallback(&DisplayView::taskbar, &DisplaySetup::taskbar);
    fallback(&DisplayView::menuBar, &DisplaySetup::menuBar);
    fallback(&DisplayView::stage, &DisplaySetup::stage);
    fallback(&DisplayView::widgets, &DisplaySetup::widgets);
    if (s.stageManager && view.stage)
        view.sidebarOnLeft = view.stageRight;
    return view;
}

// The displays whose view has `shown` set, the primary one first.
inline std::vector<DisplayInfo> DisplaysShowing(const Settings& s, const std::vector<DisplayInfo>& displays, bool DisplayView::* shown)
{
    std::vector<DisplayInfo> out;
    std::ranges::copy_if(displays, std::back_inserter(out), [&](const DisplayInfo& d) { return ConnectedView(s, d, displays).*shown; });
    std::ranges::stable_partition(out, &DisplayInfo::primary);
    return out;
}

// The settings from before each display had its own (modes for the taskbar, the widgets and Stage
// Manager), read into the connected displays' choices. Once: `displays` is there from then on.
inline void ConvertDisplaySettings(Settings& s, const std::vector<DisplayInfo>& displays)
{
    if (s.displays || displays.empty())
        return;
    // Convert saved IDs even on a laptop started with its external display unplugged.
    auto targets = displays;
    auto remember = [&](const std::wstring& id) {
        if (!id.empty() && std::ranges::find(targets, id, &DisplayInfo::id) == targets.end())
            targets.push_back({.id = id});
    };
    const bool fixed = s.dockDisplayMode == L"fixed" && !s.dockDisplay.empty();
    if (fixed)
        remember(s.dockDisplay);
    if (s.widgetDisplayMode == L"desktop" || s.stageDisplayMode == L"desktop")
        remember(s.desktopDisplay);
    std::vector<DisplaySetup> converted;
    for (size_t i = 0; i < targets.size(); ++i) {
        const DisplayInfo& d = targets[i];
        DisplaySetup own{.id = d.id};
        auto set = [&](std::optional<bool>& field, bool value, bool byDefault) {
            if (value != byDefault)
                field = value;
        };
        const bool everywhere = s.dockDisplayMode == L"all" || s.dockDisplayMode == L"follow";
        const bool bar = everywhere || (fixed ? s.dockDisplay == d.id : d.primary);
        const bool desktop = s.desktopDisplay.empty() ? d.primary : s.desktopDisplay == d.id;
        if (fixed)
            own.taskbar = bar;
        else if (s.dockDisplayMode != L"follow")
            set(own.taskbar, bar, d.primary);
        if (s.menuBar)
            set(own.menuBar, bar, d.primary);
        set(own.stage, s.stageDisplayMode == L"all" || desktop, d.primary);
        if (s.stageDisplayMode == L"all")
            set(own.stageRight, ResolveStageSideForDisplay(displays, i, s.stageOnRight, s.stageOuterEdge), s.stageOnRight);
        if (s.widgetDisplayMode == L"desktop")
            own.widgets = desktop;
        set(own.right, !s.taskbarRightPrimaryOnly || d.primary, true);
        if (s.taskbarApps == L"window" || (s.taskbarApps == L"primaryAndWindow" && !d.primary))
            own.apps = L"window";
        if (own != DisplaySetup{.id = d.id})
            converted.push_back(std::move(own));
    }
    s.displays = std::move(converted);
    if (s.dockDisplayMode != L"follow")
        s.dockDisplayMode = L"all";
}

} // namespace atrium

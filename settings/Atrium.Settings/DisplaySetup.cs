namespace Atrium.Settings;

// What one display was set to on the Displays page (native/core/settings.h DisplaySetup, setting `displays`);
// what is null or empty follows the default for its role (BarSettings.ViewOf).
internal sealed record DisplaySetup(string Id)
{
    public bool? Taskbar { get; init; }
    public string BarEdge { get; init; } = "";
    public string Apps { get; init; } = "";
    public bool? Right { get; init; }
    public bool? MenuBar { get; init; }
    public bool? Sidebar { get; init; }
    public bool? SidebarOnLeft { get; init; }
    public bool? Stage { get; init; }
    public bool? StageRight { get; init; }
    public bool? Widgets { get; init; }
    public bool? WidgetsOnRight { get; init; }
}

// What a display shows (display_setup.h DisplayView).
internal sealed record DisplayView(bool Taskbar, string BarEdge, string Apps, bool Right, bool MenuBar, bool Stage, bool StageRight, bool Widgets,
    bool WidgetsOnRight, bool Sidebar, bool SidebarOnLeft);

internal sealed partial class BarSettings
{
    internal List<DisplaySetup>? Displays { get; set; } // null: a core from before each display had its own

    // DisplayViewFor: everything on the primary display, widgets and the sidebar alone on any other.
    internal DisplayView ViewOf(DesktopDisplay? display)
    {
        bool primary = display?.Primary ?? true;
        var own = Displays?.FirstOrDefault(d => d.Id == display?.Id);
        bool stage = own?.Stage ?? primary, stageRight = own?.StageRight ?? StageOnRight;
        return new(own?.Taskbar ?? primary, own?.BarEdge is { Length: > 0 } edge ? edge : BarEdge, own?.Apps == "window" ? "window" : "all",
                   own?.Right ?? true, own?.MenuBar ?? primary, stage, stageRight, own?.Widgets ?? true,
                   own?.WidgetsOnRight ?? WidgetsOnRight, own?.Sidebar ?? true, StageManager && stage ? stageRight : own?.SidebarOnLeft ?? SidebarOnLeft);
    }

    // Previews include temporary placement on the primary screen. Keep the switches on the saved choices.
    internal DisplayView ConnectedView(DesktopDisplay? display, IReadOnlyList<DesktopDisplay> connected)
    {
        var view = ViewOf(display);
        if (display?.Primary != true || Displays == null) return view;
        bool Fallback(Func<DisplaySetup, bool?> own, Func<DisplayView, bool> shown) =>
            Displays.Any(d => own(d) == true) && !connected.Any(d => !d.Primary && shown(ViewOf(d)));
        bool stage = view.Stage || Fallback(d => d.Stage, d => d.Stage);
        return view with
        {
            Taskbar = view.Taskbar || Fallback(d => d.Taskbar, d => d.Taskbar),
            MenuBar = view.MenuBar || Fallback(d => d.MenuBar, d => d.MenuBar),
            Stage = stage,
            SidebarOnLeft = StageManager && stage ? view.StageRight : view.SidebarOnLeft,
            Widgets = view.Widgets || Fallback(d => d.Widgets, d => d.Widgets),
        };
    }

    internal bool BarFollowsPointer => DockDisplayMode == "follow";

    internal void SetDisplay(string id, Func<DisplaySetup, DisplaySetup> change)
    {
        Displays ??= [];
        int i = Displays.FindIndex(d => d.Id == id);
        if (i >= 0) Displays[i] = change(Displays[i]);
        else Displays.Add(change(new(id)));
    }

    // The modules' own pages choose for every display at once.
    internal void SetEveryBarEdge(string edge)
    {
        BarEdge = edge;
        Displays = Displays?.ConvertAll(d => d with { BarEdge = "" });
    }

    internal void SetEveryStageSide(bool right)
    {
        StageOnRight = right;
        Displays = Displays?.ConvertAll(d => d with { StageRight = null });
    }

    internal void SetEverySidebarSide(bool left)
    {
        SidebarOnLeft = left;
        Displays = Displays?.ConvertAll(d => d with { SidebarOnLeft = null });
    }

    internal void SetEveryWidgetSide(bool right)
    {
        WidgetsOnRight = right;
        Displays = Displays?.ConvertAll(d => d with { WidgetsOnRight = null });
    }
}

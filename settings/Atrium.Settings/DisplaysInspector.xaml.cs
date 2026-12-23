using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;

namespace Atrium.Settings;

/// <summary>What the display chosen on the Displays page shows.</summary>
public sealed partial class DisplaysInspector : UserControl
{
    private Func<BarSettings>? _settings;
    private Action? _changed;
    private List<DesktopDisplay> _displays = [];
    private string _chosen = "";
    private bool _loading;

    // The sidebar is out in the picture while it is what is being set, as it only comes out when called.
    internal bool SidebarOut { get; private set; }

    public DisplaysInspector()
    {
        InitializeComponent();
        DelayTile.Configure(Loc.T("Cross-display dwell time"), 100, 2000, 50, "ms");
        DelayTile.UserValueChanged += value => Apply(s => s.DockDisplayDelay = value);
    }

    internal void Bind(Func<BarSettings> settings, Action changed)
    {
        _settings = settings;
        _changed = changed;
    }

    internal DesktopDisplay? Chosen => _displays.FirstOrDefault(d => d.Id == _chosen) ?? _displays.FirstOrDefault();

    internal void Choose(string id)
    {
        _chosen = id;
        SidebarOut = false;
        Load(_displays);
    }

    internal void Load(List<DesktopDisplay> displays)
    {
        _loading = true;
        _displays = displays;
        var s = _settings!();
        var view = s.ViewOf(Chosen);
        bool several = displays.Count > 1, follow = s.BarFollowsPointer, taskbar = s.Bar && (follow || view.Taskbar);
        DisplayTitle.Text = Loc.F("Display {0}", Chosen?.Number ?? 1);
        TaskbarSwitch.IsOn = taskbar;
        TaskbarSwitch.IsEnabled = !(follow && several && s.Bar); // it goes to every display: the switch below
        TaskbarOptions.Visibility = Shown(taskbar);
        Check(EdgeTrack, view.BarEdge);
        MenuBarSwitch.IsOn = s.MenuBar && view.MenuBar;
        bool stage = s.StageManager && view.Stage;
        SidebarSwitch.IsOn = s.Sidebar && view.Sidebar;
        SidebarOptions.Visibility = Shown(s.Sidebar && view.Sidebar);
        Check(SidebarTrack, view.SidebarOnLeft ? "left" : "right");
        foreach (var button in SidebarTrack.Children.OfType<RadioButton>())
        {
            button.IsEnabled = !stage || button.IsChecked == true; // opposite Stage Manager
            ToolTipService.SetToolTip(button, button.IsEnabled ? null : Loc.T("Stage Manager is on this side"));
        }
        StageSwitch.IsOn = stage;
        StageOptions.Visibility = Shown(stage);
        Check(StageTrack, view.StageRight ? "right" : "left");
        WidgetsSwitch.IsOn = s.Widgets && view.Widgets;
        WidgetsOptions.Visibility = Shown(s.Widgets && view.Widgets);
        Check(WidgetsTrack, view.WidgetsOnRight ? "right" : "left");
        AllDisplays.Visibility = Shown(several);
        Check(AppsTrack, displays.All(d => s.ViewOf(d).Apps == "window") ? "window" : "all");
        PrimaryRightSwitch.IsOn = several && displays.All(d => d.Primary || !s.ViewOf(d).Right);
        FollowSwitch.IsOn = follow;
        DelayTile.SetValue(s.DockDisplayDelay);
        DelayTile.Visibility = Shown(follow);
        _loading = false;
    }

    private static Visibility Shown(bool on) => on ? Visibility.Visible : Visibility.Collapsed;

    private static void Check(SegmentTrack track, string tag)
    {
        foreach (var button in track.Children.OfType<RadioButton>()) button.IsChecked = (string)button.Tag == tag;
    }

    private void Apply(Action<BarSettings> change, bool sidebar = false)
    {
        if (_loading || _settings == null) return;
        change(_settings());
        SidebarOut = sidebar;
        Load(_displays);
        _changed?.Invoke();
    }

    private void ApplyEvery(Func<DesktopDisplay, DisplaySetup, DisplaySetup> change) => Apply(s =>
    {
        foreach (var d in _displays) s.SetDisplay(d.Id, own => change(d, own));
    });

    private void ApplyOwn(Func<DisplaySetup, DisplaySetup> change, bool sidebar = false)
    {
        if (Chosen is { } d) Apply(s => s.SetDisplay(d.Id, change), sidebar);
    }

    // A module that is off everywhere (`on` false) comes on here alone: the other displays keep it off.
    private void Switch(bool on, Action<BarSettings> turnOn, Func<DisplaySetup, bool, DisplaySetup> set, bool value, bool sidebar = false)
    {
        if (Chosen is not { } chosen) return;
        Apply(s =>
        {
            if (!on)
            {
                turnOn(s);
                foreach (var d in _displays.Where(d => d.Id != chosen.Id)) s.SetDisplay(d.Id, own => set(own, false));
            }
            s.SetDisplay(chosen.Id, own => set(own, value));
        }, sidebar);
    }

    private void OnTaskbarToggled(object sender, RoutedEventArgs e) => Switch(_settings!().Bar, s => s.Bar = true, (d, on) =>
    {
        _settings().DockDisplayMode = "all"; // off here, or on here alone: it no longer goes about
        return d with { Taskbar = on };
    }, TaskbarSwitch.IsOn);

    private void OnMenuBarToggled(object sender, RoutedEventArgs e) =>
        Switch(_settings!().MenuBar, s => s.MenuBar = true, (d, on) => d with { MenuBar = on }, MenuBarSwitch.IsOn);
    private void OnSidebarToggled(object sender, RoutedEventArgs e) =>
        Switch(_settings!().Sidebar, s => s.Sidebar = true, (d, on) => d with { Sidebar = on }, SidebarSwitch.IsOn, sidebar: true);
    private void OnStageToggled(object sender, RoutedEventArgs e) =>
        Switch(_settings!().StageManager, s => s.StageManager = true, (d, on) => d with { Stage = on }, StageSwitch.IsOn);
    private void OnWidgetsToggled(object sender, RoutedEventArgs e) =>
        Switch(_settings!().Widgets, s => s.Widgets = true, (d, on) => d with { Widgets = on }, WidgetsSwitch.IsOn);

    private void OnRestore(object sender, RoutedEventArgs e) => ApplyOwn(d => new(d.Id));
    private void OnPrimaryRightToggled(object sender, RoutedEventArgs e) =>
        ApplyEvery((d, own) => own with { Right = PrimaryRightSwitch.IsOn && !d.Primary ? false : null });
    private void OnFollowToggled(object sender, RoutedEventArgs e) => Apply(s => s.DockDisplayMode = FollowSwitch.IsOn ? "follow" : "all");
    private void OnEdgeChecked(object sender, RoutedEventArgs e) => ApplyOwn(d => d with { BarEdge = (string)((RadioButton)sender).Tag });
    private void OnAppsChecked(object sender, RoutedEventArgs e) => ApplyEvery((_, own) => own with { Apps = (string)((RadioButton)sender).Tag });
    private void OnSidebarSideChecked(object sender, RoutedEventArgs e) =>
        ApplyOwn(d => d with { SidebarOnLeft = (string)((RadioButton)sender).Tag == "left" }, sidebar: true);
    private void OnWidgetsSideChecked(object sender, RoutedEventArgs e) =>
        ApplyOwn(d => d with { WidgetsOnRight = (string)((RadioButton)sender).Tag == "right" });
    private void OnStageSideChecked(object sender, RoutedEventArgs e) =>
        ApplyOwn(d => d with { StageRight = (string)((RadioButton)sender).Tag == "right" });
}

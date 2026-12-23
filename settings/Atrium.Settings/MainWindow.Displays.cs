using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Automation;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Media;
using Windows.Foundation;

namespace Atrium.Settings;

// The Displays page: the displays where they stand, and the chosen one with the taskbar, the menu bar,
// Stage Manager and the widgets as they are on it; the inspector has its settings.
public sealed partial class MainWindow
{
    private const int DisplaysPageIndex = 6;
    private List<DesktopDisplay> _displays = [];

    private void InitDisplays()
    {
        SideDisplays.Bind(() => CurrentSettings, OnDisplaySettingsChanged);
        MainDisplays.SizeChanged += (_, e) =>
        {
            if (Math.Abs(e.NewSize.Width - e.PreviousSize.Width) <= 0.5) return;
            ArrangeDisplays();
            ShowDisplay();
        };
        RefreshDisplays();
    }

    private void RefreshDisplays()
    {
        bool loading = _loading;
        _loading = true;
        _displays = DesktopDisplay.Read();
        SideDisplays.Load(_displays);
        UpdateWidthSliderRange();
        _loading = loading;
        ArrangeDisplays();
        ShowDisplay();
    }

    private void OnDisplaySettingsChanged()
    {
        // A module may have been turned on here: its own page's switch follows.
        _loading = true;
        BarSwitch.IsOn = CurrentSettings.Bar;
        UpdateBarModule();
        _sbSwitch?.IsOn = CurrentSettings.Sidebar;
        UpdateSidebarControls();
        SideMenuBar.MenuBarSwitch.IsOn = CurrentSettings.MenuBar;
        SideStage.Load(CurrentSettings);
        SideWidgets.Load(CurrentSettings);
        UpdateGallery();
        UpdateWidthSliderRange();
        _loading = false;
        ShowDisplay();
        Changed();
    }

    // The displays where they stand, numbered as in Windows' settings; a click chooses one.
    private void ArrangeDisplays()
    {
        var map = MainDisplays.DisplayMap;
        double width = MainDisplays.ActualWidth - 2 * Design.SpaceL;
        if (width <= 0 || _displays.Count == 0) return;
        double left = _displays.Min(d => d.Left), top = _displays.Min(d => d.Top);
        double spanW = _displays.Max(d => d.Left + d.Width) - left, spanH = _displays.Max(d => d.Top + d.Height) - top;
        double k = Math.Min(width / spanW, 136 / spanH), x0 = (width - spanW * k) / 2;
        map.Height = Math.Round(spanH * k);
        map.Children.Clear();
        foreach (var d in _displays)
        {
            bool chosen = d == SideDisplays.Chosen;
            var number = Text($"{d.Number}", "RowTitleStyle", Design.TypeTitle);
            number.Foreground = Tokens.Brush(chosen ? "OnAccentBrush" : "InkBrush");
            number.HorizontalAlignment = HorizontalAlignment.Center;
            number.VerticalAlignment = VerticalAlignment.Center;
            var screen = new Button
            {
                Style = StyleOf("CardButtonStyle"),
                Width = Math.Round(d.Width * k) - Design.SpaceXs,
                Height = Math.Round(d.Height * k) - Design.SpaceXs,
                Content = new Border
                {
                    CornerRadius = new CornerRadius(Design.RadiusM),
                    Background = Tokens.Brush(chosen ? "AccentBrush" : "FillBrush"),
                    Child = number,
                },
            };
            AutomationProperties.SetName(screen, d.Name);
            screen.Click += (_, _) =>
            {
                SideDisplays.Choose(d.Id);
                ArrangeDisplays();
                ShowDisplay();
                ((Button)map.Children[_displays.IndexOf(d)]).Focus(FocusState.Programmatic);
            };
            Canvas.SetLeft(screen, x0 + (d.Left - left) * k + Design.SpaceXs / 2);
            Canvas.SetTop(screen, (d.Top - top) * k + Design.SpaceXs / 2);
            map.Children.Add(screen);
            ContinuousCorners.Install(screen);
        }
    }

    // The chosen display as it looks.
    private void ShowDisplay()
    {
        if (!_windowLoaded || _session.Closed || _page != DisplaysPageIndex || MainDisplays.ActualWidth <= 0 || SideDisplays.Chosen is not { } d) return;
        if (_stageArtLoading is not { IsCompleted: true })
            LoadStageArt().ContinueWith(_ => DispatcherQueue.TryEnqueue(ShowDisplay), TaskScheduler.Default);
        if (_widgetSends == 0 && TryReadWidgets(_displays.FirstOrDefault(x => x.Primary)?.Id ?? "", out var widgets)) _widgets = widgets;
        var stage = MainDisplays.DisplayStage;
        if (ContinuousCorners.Original(stage) is not ImageBrush) stage.Background = PhotoBrush();
        double k = Math.Min(MainDisplays.ActualWidth / d.Width, 560.0 / d.Height), w = Math.Round(d.Width * k), h = Math.Round(d.Height * k);
        (stage.Width, stage.Height) = (w, h);
        DrawScreen(d, stage, MainDisplays.DisplayContent, w, h);
        MainDisplays.DisplayCaption.Text = _displays.Count > 1 ? $"{d.Name} · {d.Details}" : d.Details;
    }

    // The display's glass is rendered over the picture first; what stands on it is laid out again when that
    // has come, all in the display's DIP.
    private void DrawScreen(DesktopDisplay d, Border stage, Viewbox content, double w, double h)
    {
        var s = CurrentSettings;
        var own = s.ConnectedView(d, _displays);
        double dipW = d.Width / d.Scale, dipH = d.Height / d.Scale, k = w / dipW;
        bool taskbar = s.Bar && (own.Taskbar || s.BarFollowsPointer), menuBar = s.MenuBar && own.MenuBar;
        double menuH = menuBar ? Design.MenuBarHeight : 0;
        bool upright = own.BarEdge is "left" or "right";

        var (tiles, widgets) = s.Widgets && own.Widgets ? LayWidgets(d, own, new Rect(0, menuH, dipW, dipH - menuH)) : ([], []);
        var look = s.Clone();
        if (!own.Right) look.ShowTray = look.ImeStatus = look.ShowStatus = look.ShowNotifications = look.ShowClock = false;
        var bar = BarLayout(look, dipW, own.BarEdge == "top" ? menuH + 2 * s.Margin + s.Height : dipH, 1, false);
        double tall = Math.Min(bar.BarW, dipH - menuH - 2 * s.Margin);
        var barTile = upright
            ? new GlassTile(own.BarEdge == "left" ? s.Margin : dipW - s.Margin - s.Height, menuH + (dipH - menuH - tall) / 2, s.Height, tall, bar.Radius)
            : new GlassTile(bar.BarX, bar.BarY, bar.BarW, bar.BarH, bar.Radius);
        bool sidebar = s.Sidebar && own.Sidebar && SideDisplays.SidebarOut;
        double Bar(string edge) => taskbar && own.BarEdge == edge ? s.Margin + s.Height : 0;
        double sideTop = menuH + Bar("top") + Design.SpaceM, sideH = dipH - Bar("bottom") - Design.SpaceM - sideTop;
        double sideX = own.SidebarOnLeft ? Bar("left") + Design.SpaceM : dipW - Bar("right") - Design.SpaceM - 384;
        var sideTile = new GlassTile(sideX, sideTop, 384, sideH, Design.RadiusXl);
        GlassTile OnMap(GlassTile t) => new(t.X * k, t.Y * k, t.W * k, t.H * k, t.Radius * k);
        PostTiles(stage, w, h, k, [.. tiles.Select(OnMap), OnMap(sideTile), OnMap(barTile)], null, frame =>
        {
            frame.Apply(stage);
            var layer = new Canvas { Width = dipW, Height = dipH };
            void Glass(int i, GlassTile t)
            {
                var piece = frame.Overlays![i];
                Place(new Image { Source = frame.Overlay(i), Stretch = Stretch.Fill }, t, piece.Width / frame.Rs / k, piece.Height / frame.Rs / k);
            }
            void Place(FrameworkElement e, GlassTile t, double width, double height) // centred on the tile
            {
                (e.Width, e.Height) = (width, height);
                Canvas.SetLeft(e, t.X + (t.W - width) / 2);
                Canvas.SetTop(e, t.Y + (t.H - height) / 2);
                layer.Children.Add(e);
            }
            for (int i = 0; i < widgets.Count; i++)
            {
                Glass(i, tiles[i]);
                var widget = widgets[i];
                Place(WidgetFaces.Face(widget.Kind, widget.Size, frame.Lumas[i] > 0.5f, PhotoBrush(), s.WidgetMaterial, widget,
                                       widget.Options.Place?.In(s) ?? s), tiles[i], tiles[i].W, tiles[i].H);
            }
            if (s.StageManager && own.Stage && _stageArt.Count > 0)
            {
                double Reserve(string edge) => taskbar && own.BarEdge == edge ? WBarReserve : 0;
                double left = Reserve("left"), top = menuH + Reserve("top");
                ScreenStage(layer, new Rect(left, top, dipW - Reserve("right") - left, dipH - Reserve("bottom") - top), own, tiles);
            }
            if (sidebar)
            {
                Glass(widgets.Count, sideTile);
                Place(ScreenSidebar(s, frame.Lumas[widgets.Count] > 0.5f), sideTile, sideTile.W, sideTile.H);
            }
            if (menuBar) layer.Children.Add(ScreenMenuBar(dipW));
            if (taskbar)
            {
                Glass(widgets.Count + 1, barTile);
                bool dark = s.TextColor == "dark" || (s.TextColor == "auto" && frame.Lumas[^1] > 0.5f);
                if (upright) Place(UprightBar(s, own.Right, dark), barTile, barTile.W, barTile.H);
                else layer.Children.Add(ScreenBar(bar, dark, dipW, dipH));
            }
            content.Child = layer;
            ContinuousCorners.Install(content);
        }, overlays: true, scaled: true, material: s.ForSurface(MaterialSurface.Widgets), lastMaterial: s.ForSurface(MaterialSurface.Taskbar));
    }

    private Canvas ScreenBar(BarGeometry bar, bool dark, double w, double h)
    {
        var canvas = new Canvas { Width = w, Height = h };
        var face = new BarFace(canvas, MaxPreviewApps);
        for (int i = 0; i < MaxPreviewApps; i++)
        {
            face.Icons[i].SetBinding(Image.SourceProperty, new Microsoft.UI.Xaml.Data.Binding { Path = new PropertyPath(nameof(PinVm.Icon)) });
            face.Icons[i].DataContext = i < _previewPins.Length ? _previewPins[i] : _previewRunning;
        }
        var clock = PreviewClock.Now;
        face.SetClock(clock.ToString(CurrentSettings.ShowClockSeconds ? "H:mm:ss" : "H:mm"), clock.ToString("yyyy/M/d"));
        face.Layout(bar, dark, bar.N, CurrentSettings.ShowRunning && bar.N > _previewPins.Length ? _previewPins.Length : -1, 2, 1, 0, 0, StatusLook.Current());
        return canvas;
    }

    // At a side: the apps down its middle, the time at its foot.
    private Grid UprightBar(BarSettings s, bool right, bool dark)
    {
        var icons = new StackPanel
        {
            Spacing = s.IconSize * 0.55 + s.IconSpacing,
            HorizontalAlignment = HorizontalAlignment.Center,
            VerticalAlignment = VerticalAlignment.Center,
        };
        foreach (var icon in LoadedIcons()) icons.Children.Add(new Image { Source = icon, Width = s.IconSize, Height = s.IconSize });
        var grid = new Grid { Children = { icons } };
        if (right && s.ShowClock)
        {
            var clock = Text(PreviewClock.Now.ToString("H:mm"), "RowTitleStyle", s.Height * 0.25);
            clock.Foreground = new SolidColorBrush(dark ? BarFace.DarkInk : BarFace.LightInk);
            clock.HorizontalAlignment = HorizontalAlignment.Center;
            clock.VerticalAlignment = VerticalAlignment.Bottom;
            clock.Margin = new Thickness(0, 0, 0, s.Height / 3);
            grid.Children.Add(clock);
        }
        return grid;
    }

    // The sidebar's sections, each with a few of its items (SidebarScene has them in full).
    private static StackPanel ScreenSidebar(BarSettings s, bool dark)
    {
        var ink = new PanelInk();
        ink.Set(dark);
        var field = SceneKit.Field(ink, placeholder: Loc.T("Search"));
        field.Height = Design.ControlFieldHeight;
        var panel = new StackPanel { Padding = new Thickness(Design.SpaceL), Spacing = Design.SpaceS, Children = { field } };
        foreach (var (on, title, icon, items) in new[]
        {
            (s.SidebarClipboard, "Clipboard", Icon.Note, SidebarClips),
            (s.SidebarRecent, "Recent files", Icon.File, SidebarFiles),
            (s.SidebarShelf, "Shelf", Icon.Folder, SidebarShelved),
        })
        {
            if (!on) continue;
            var header = SceneKit.SectionHeader(ink, Loc.T(title));
            header.Margin = new Thickness(0, Design.SpaceM, 0, 0);
            panel.Children.Add(header);
            foreach (string item in items)
            {
                var row = SceneKit.Row(ink, Design.RadiusS, Loc.T(item), icon: icon);
                row.Height = Design.RowL;
                panel.Children.Add(row);
            }
        }
        return panel;
    }
    private static readonly string[] SidebarClips =
        ["Quarterly review notes: finalize the Q4 milestones before Friday.", "https://github.com/atrium-desktop/atrium"];
    private static readonly string[] SidebarFiles = ["Design spec v3.md", "Budget 2026.xlsx", "Hero banner.png"];
    private static readonly string[] SidebarShelved = ["Slides.pptx", "Notes.txt"];

    // Its ends stand clear of the picture's round corners.
    private Border ScreenMenuBar(double w)
    {
        var left = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 16, VerticalAlignment = VerticalAlignment.Center };
        var right = new StackPanel
        {
            Orientation = Orientation.Horizontal,
            Spacing = 16,
            VerticalAlignment = VerticalAlignment.Center,
            HorizontalAlignment = HorizontalAlignment.Right,
        };
        var strip = new Border
        {
            Width = w,
            Height = Design.MenuBarHeight,
            Padding = new Thickness(40, 0, 40, 0),
            Child = new Grid { Children = { left, right } },
        };
        FillMenuBar(strip, left, right);
        return strip;
    }

    // Stage Manager in what the bars leave of the screen: the apps waiting at the side where the core lays
    // them out (stage_layout.cpp: 176 x 112, 24 from the edge, 36 apart), and the one in front beside them,
    // clear of the widgets while there is room.
    private void ScreenStage(Canvas layer, Rect area, DisplayView own, List<GlassTile> widgets)
    {
        const double Edge = 24, Slot = 112 + 36, K = 176 / StageBoxW; // StageCard's DIP to the desktop's
        double left = area.Left + (own.StageRight ? 0 : WStageStrip), right = area.Right - (own.StageRight ? WStageStrip : 0);
        double clearLeft = widgets.Count > 0 && !own.WidgetsOnRight ? widgets.Max(t => t.X + t.W) : left;
        double clearRight = widgets.Count > 0 && own.WidgetsOnRight ? widgets.Min(t => t.X) : right;
        if (clearRight - clearLeft >= 480) (left, right) = (clearLeft, clearRight);
        const double Gap = 40;
        double w = Math.Min(right - left - 2 * Gap, (area.Height - 2 * Gap) * 1.6), h = w / 1.6;
        var front = Shadowed(StageWindow(StageApps[_stageFront[0]], w, h, 8), w, h, 8, 40, 0.32f, 12);
        Canvas.SetLeft(front, (left + right - w) / 2);
        Canvas.SetTop(front, area.Top + (area.Height - h) / 2);
        layer.Children.Add(front);

        var strip = new Canvas { RenderTransform = new ScaleTransform { ScaleX = K, ScaleY = K } };
        double x = own.StageRight ? area.Right - Edge - 176 : area.Left + Edge, middle = area.Top + area.Height / 2;
        double y = middle - (_stageStrip.Count * Slot - 36) / 2;
        for (int i = 0; i < _stageStrip.Count; i++)
        {
            var box = new Rect(x / K, (y + i * Slot) / K, StageBoxW, StageBoxH);
            strip.Children.Add(StageCard(_stageStrip[i], box, own.StageRight ? -1 : 1, middle / K, live: false));
        }
        layer.Children.Add(strip);
    }
}

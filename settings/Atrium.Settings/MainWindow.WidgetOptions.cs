using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Automation;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Input;

namespace Atrium.Settings;

// The widget chosen on the desktop's picture and its own settings, kept with it in the core and applied at
// once; with none chosen, the place clocks and weather share.
public sealed partial class MainWindow
{
    private List<DesktopWidget> _widgets = [];   // every display's, as last read
    private string _widgetId = "";               // the chosen one's
    private string _widgetCategory = "Clock";
    private string _widgetDisplay = "";          // the display the picture shows
    private bool _widgetReveal;                  // chosen from elsewhere: show its display and category
    private HashSet<string>? _widgetsBefore;     // one is being added: the new one is chosen when it comes
    private string _widgetOptionsKey = "";       // what the settings card was built for
    private string _widgetDisplayKey = "";
    private int _widgetSends;
    private static readonly int[] PhotoMinutes = [1, 5, 10, 30, 60];

    private DesktopWidget? ChosenWidget => _widgets.FirstOrDefault(w => w.Id == _widgetId);

    private static string CategoryOf(string kind) => WidgetChoices.First(c => c.Kind == kind).Category;

    private string? _addFrom;

    private void SelectWidget(nint target)
    {
        if (target == 0) return;
        _addFrom = target < 0 ? WidgetTarget.Id(target) : null;
        _widgetId = target > 0 ? WidgetTarget.Id(target) : "";
        _widgetReveal = target > 0;
        ShowWidgetMap();
    }

    // After the widgets were read: the one to choose, and the display to show.
    private DesktopDisplay? ResolveWidgetSelection(List<DesktopDisplay> displays)
    {
        if (_widgetsBefore != null && _widgets.FirstOrDefault(w => !_widgetsBefore.Contains(w.Id)) is { } added)
        {
            _widgetsBefore = null;
            _widgetId = added.Id;
            _widgetReveal = true;
        }
        if (_addFrom != null)
        {
            _widgetDisplay = _widgets.FirstOrDefault(w => w.Id == _addFrom)?.Display ?? "";
            _addFrom = null;
        }
        var chosen = ChosenWidget;
        if (chosen == null)
        {
            _widgetId = "";
        }
        else if (_widgetReveal)
        {
            _widgetDisplay = chosen.Display;
            Check(WidgetCategories, CategoryOf(chosen.Kind));
        }
        _widgetReveal = false;
        var showing = displays.Where(d => CurrentSettings.ConnectedView(d, displays).Widgets).ToList();
        var display = showing.FirstOrDefault(d => d.Id == _widgetDisplay) ?? showing.FirstOrDefault() ?? displays.FirstOrDefault();
        _widgetDisplay = display?.Id ?? "";
        if (chosen != null && chosen.Display != _widgetDisplay) _widgetId = "";
        ShowWidgetDisplays(showing);
        return display;
    }

    private void ShowWidgetDisplays(List<DesktopDisplay> showing)
    {
        string key = string.Join("|", showing.Select(d => d.Id));
        if (key != _widgetDisplayKey)
        {
            _widgetDisplayKey = key;
            WidgetDisplays.Child = showing.Count < 2 ? null
                : OptionSegments("widgetdisplay", [.. showing.Select(d => (Loc.F("Display {0}", d.Number), d.Id))], _widgetDisplay, id =>
                {
                    if (_widgetDisplay == id) return;
                    _widgetDisplay = id;
                    _widgetId = "";
                    ShowWidgetMap();
                });
        }
        Check(WidgetDisplays.Child as SegmentTrack, _widgetDisplay);
    }

    private void OnWidgetStageTapped(object sender, TappedRoutedEventArgs e) => ChooseWidget("");

    // On the picture: its outline, its category and its settings; an empty place chooses none.
    private void ChooseWidget(string id)
    {
        if (_page != WidgetsPage || _widgetId == id) return;
        _widgetId = id;
        if (ChosenWidget is { } w) Check(WidgetCategories, CategoryOf(w.Kind));
        OutlineWidgets();
        ShowWidgetOptions();
    }

    private void OutlineWidgets()
    {
        foreach (var card in _mapCards) card.Outline.BorderThickness = new Thickness(card.Widget.Id == _widgetId ? 2 : 0);
    }

    private void OnWidgetCategoryChecked(object sender, RoutedEventArgs e)
    {
        if (sender is not RadioButton { Tag: string category }) return;
        _widgetCategory = category;
        foreach (var (name, section) in _widgetSections) section.Visibility = category == name ? Visibility.Visible : Visibility.Collapsed;
        if (!_windowLoaded) return;
        if (ChosenWidget is { } w && CategoryOf(w.Kind) != category)
        {
            _widgetId = "";
            OutlineWidgets();
        }
        ShowWidgetOptions();
    }

    // ---- The settings card ----

    private static string OptionsKey(DesktopWidget w) => $"{w.Id}|{w.Kind}|{w.Size}|{w.Options.ToJson().ToJsonString()}";

    private void ShowWidgetOptions()
    {
        var w = ChosenWidget;
        string key = w != null ? OptionsKey(w) : $"{_widgetCategory}|{WidgetPlace.Of(CurrentSettings)}";
        if (key == _widgetOptionsKey) return;
        _widgetOptionsKey = key;
        WidgetOptionRows.Children.Clear();
        bool shared = w == null && (_widgetCategory is "Clock" or "Weather");
        SharedLocation.Visibility = shared ? Visibility.Visible : Visibility.Collapsed;
        if (shared) SharedLocation.Load();
        if (w != null) AddWidgetOptions(w);
        WidgetOptionsTitle.Text = w == null ? Loc.T("All clocks and weather") : WidgetChoices.First(c => c.Kind == w.Kind).Name;
        WidgetOptionsBlock.Visibility = shared || WidgetOptionRows.Children.Count > 0 ? Visibility.Visible : Visibility.Collapsed;
    }

    private void AddWidgetOptions(DesktopWidget w)
    {
        var rows = WidgetOptionRows.Children;
        bool small = w.Size == "small";
        switch (w.Kind)
        {
            case "clock" when !small:
                rows.Add(CityRows(w, 4));
                break;
            case "clock" or "digital" or "weather":
                rows.Add(PlaceRow(w));
                if (w.Kind == "digital" && !small) rows.Add(CityRows(w, 3));
                break;
            case "weathercalendar":
                rows.Add(PlaceRow(w));
                if (w.Size == "large") rows.Add(LunarRow(w));
                break;
            case "calendar":
                rows.Add(LunarRow(w));
                break;
            case "deskfiles":
            case "deskapps" when !small:
                rows.Add(OptionToggle("Show names", !w.Options.HideNames, on => EditWidget(o => o with { HideNames = !on })));
                break;
            case "photos":
                AddPhotoOptions(w);
                break;
            case "system":
                AddSystemOptions(w);
                break;
        }
    }

    private ToggleTile LunarRow(DesktopWidget w) =>
        OptionToggle("Lunar calendar", w.Options.Lunar, on => EditWidget(o => o with { Lunar = on }));

    private LocationPicker PlaceRow(DesktopWidget w)
    {
        var place = (w.Options.Place ?? WidgetPlace.Of(CurrentSettings)).In(CurrentSettings);
        var picker = new LocationPicker();
        picker.Bind(() => place, () => EditWidget(o => o with { Place = WidgetPlace.Of(place) }), () =>
        {
            place = CurrentSettings.Clone();
            picker.Load(isDefault: true);
            EditWidget(o => o with { Place = null });
        });
        picker.Load(isDefault: w.Options.Place == null);
        return picker;
    }

    private ResponsiveGrid CityRows(DesktopWidget w, int count)
    {
        string[] cities = WidgetFaces.CitiesOf(w.Kind, w.Options.Cities), names = WidgetFaces.CityNames;
        var grid = new ResponsiveGrid { MinCellWidth = 200, Gap = 8 };
        for (int i = 0; i < count; i++)
        {
            int at = i;
            var box = new ComboBox
            {
                HorizontalAlignment = HorizontalAlignment.Stretch,
                ItemsSource = names.Select(n => Loc.T(n)).ToList(),
                SelectedIndex = Array.IndexOf(names, cities[i]),
            };
            string title = Loc.F("City {0}", i + 1);
            AutomationProperties.SetName(box, title);
            box.SelectionChanged += (_, _) =>
            {
                cities = [.. cities.Select((c, n) => n == at ? names[box.SelectedIndex] : c)];
                EditWidget(o => o with { Cities = cities });
            };
            grid.Children.Add(Row(title, box));
        }
        return grid;
    }

    private void AddPhotoOptions(DesktopWidget w)
    {
        var path = Text("", "RowNoteStyle");
        path.TextTrimming = TextTrimming.CharacterEllipsis;
        path.VerticalAlignment = VerticalAlignment.Center;
        path.Text = w.Options.Folder.Length > 0 ? w.Options.Folder : Loc.T("Pictures");
        var pick = new Button { Content = Loc.T("Choose…") };
        pick.Click += (_, _) =>
        {
            if (NativeFileDialog.PickFolder(WinRT.Interop.WindowNative.GetWindowHandle(this), App.LogCrash) is not { } folder || _session.Closed) return;
            path.Text = folder;
            EditWidget(o => o with { Folder = folder });
        };
        var line = new Grid { ColumnSpacing = 12 };
        line.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
        line.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        Grid.SetColumn(pick, 1);
        line.Children.Add(path);
        line.Children.Add(pick);
        WidgetOptionRows.Children.Add(Row("Folder", line));
        (string, string)[] times = [.. PhotoMinutes.Select(m => (Loc.F("{0} min", m), m.ToString())), (Loc.T("Never"), "0")];
        WidgetOptionRows.Children.Add(Row("Change the photo every", OptionSegments("photominutes", times, w.Options.PhotoMinutes.ToString(),
            tag => EditWidget(o => o with { PhotoMinutes = int.Parse(tag) }))));
    }

    // Up to three gauges in one line and, beside the disk's, which disk.
    private void AddSystemOptions(DesktopWidget w)
    {
        (string Key, string Title)[] all = [("cpu", "CPU"), ("gpu", "Graphics"), ("memory", "Memory"), ("disk", "Disk")];
        var shown = WidgetFaces.MetricsOf(w.Options).ToHashSet();
        var line = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 24 };
        string system = Path.GetPathRoot(Environment.SystemDirectory)![..2];
        string[] drives = [.. DriveInfo.GetDrives().Where(d => d.DriveType == DriveType.Fixed).Select(d => d.Name[..2])];
        var disk = new ComboBox
        {
            ItemsSource = drives,
            SelectedItem = w.Options.Drive.Length > 0 ? w.Options.Drive : system,
            Margin = new Thickness(-12, 0, 0, 0),
        };
        AutomationProperties.SetName(disk, Loc.T("Which disk"));
        disk.SelectionChanged += (_, _) =>
        {
            string drive = (string)disk.SelectedItem;
            EditWidget(o => o with { Drive = drive == system ? "" : drive });
        };
        void Enable()
        {
            foreach (var (box, metric) in line.Children.OfType<CheckBox>().Zip(all))
                box.IsEnabled = shown.Contains(metric.Key) ? shown.Count > 1 : shown.Count < 3;
            disk.Visibility = drives.Length > 1 && shown.Contains("disk") ? Visibility.Visible : Visibility.Collapsed;
        }
        foreach (var (key, title) in all)
        {
            var box = new CheckBox { Content = Loc.T(title), IsChecked = shown.Contains(key) };
            box.Click += (_, _) =>
            {
                if (box.IsChecked == true) shown.Add(key);
                else shown.Remove(key);
                Enable();
                EditWidget(o => o with { Metrics = [.. all.Select(m => m.Key).Where(shown.Contains)] });
            };
            line.Children.Add(box);
        }
        line.Children.Add(disk);
        WidgetOptionRows.Children.Add(Row("Shows (up to three)", line));
        Enable();
    }

    private static ToggleTile OptionToggle(string title, bool on, Action<bool> set)
    {
        var tile = new ToggleTile { Title = Loc.T(title), SwitchName = Loc.T(title), Flat = true, IsOn = on };
        tile.Toggled += (_, _) => set(tile.IsOn);
        return tile;
    }

    // Labels as they show.
    private static SegmentTrack OptionSegments(string group, (string Label, string Tag)[] items, string chosen, Action<string> set)
    {
        var track = new SegmentTrack();
        foreach (var (label, tag) in items)
        {
            var button = new RadioButton { GroupName = group, Content = label, Tag = tag, Style = StyleOf("SegmentStyle"), IsChecked = tag == chosen };
            button.Checked += (_, _) => set(tag);
            track.Children.Add(button);
        }
        return track;
    }

    // Saved with the widget and shown on the desktop at once. The file is read again when the last
    // change has been answered.
    private async void EditWidget(Func<WidgetOptions, WidgetOptions> change)
    {
        if (ChosenWidget is not { } w) return;
        var next = w with { Options = change(w.Options) };
        _widgets = _widgets.ConvertAll(o => o.Id == w.Id ? next : o);
        _widgetOptionsKey = OptionsKey(next); // the card already shows it
        var json = next.Options.ToJson();
        json["id"] = w.Id;
        _widgetSends++;
        string? error = await _client.SetWidgetAsync(json);
        _widgetSends--;
        if (_tilesStopped || _session.Closed) return;
        WidgetHint.Text = error == null ? "" : Loc.F("Not saved: {0}", error);
        WidgetHint.Visibility = error == null ? Visibility.Collapsed : Visibility.Visible;
        ShowWidgetMap();
    }
}

using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Controls.Primitives;
using Microsoft.UI.Xaml.Input;
using Windows.System;

namespace Atrium.Settings;

/// <summary>A place for clocks and weather: Windows' location or a chosen city; one widget's may also follow the default.</summary>
public sealed partial class LocationPicker : UserControl
{
    private Func<BarSettings>? _place; // its WidgetLocation values are read and written
    private Action? _changed, _followDefault;
    private bool _isDefault;
    private bool _syncingLocation;
    private bool _locationLocalized;
    private string _selectedCountryKey = "China";
    private string _selectedRegionKey = "Beijing";
    private WidgetCityEntry? _selectedCityEntry;

    public LocationPicker()
    {
        InitializeComponent();
        Loaded += (_, _) => Loc.Localize(this);
    }

    // followDefault: the place is one widget's; `isDefault` while it has none of its own.
    internal void Bind(Func<BarSettings> place, Action changed, Action? followDefault = null)
    {
        _place = place;
        _changed = changed;
        _followDefault = followDefault;
        LocationDefault.Visibility = followDefault != null ? Visibility.Visible : Visibility.Collapsed;
    }

    internal void Load(bool isDefault = false)
    {
        _isDefault = isDefault;
        _syncingLocation = true;
        SyncLocationUi(_place!());
        PopulateCascadePickers(_place());
        _syncingLocation = false;
    }

    private void Chosen() => _changed?.Invoke();

    private void SyncLocationUi(BarSettings s)
    {
        bool prev = _syncingLocation;
        _syncingLocation = true;
        try
        {
            (_isDefault ? LocationDefault : s.WidgetLocationMode == "manual" ? LocationManual : LocationAuto).IsChecked = true;
            string summary = WidgetLocations.FormatSummary(s, Loc.Chinese, Loc.T("Windows location"));
            LocationSummaryText.Text = _isDefault ? Loc.F("Default · {0}", summary) : summary;
        }
        finally
        {
            _syncingLocation = prev;
        }
    }

    private void EnsureLocationPanelLocalized()
    {
        if (_locationLocalized) return;
        _locationLocalized = true;
        Loc.Localize(LocationPanel);
    }

    private void OnLocationPanelLoaded(object sender, RoutedEventArgs e) => EnsureLocationPanelLocalized();

    private bool _locationOpen;

    private void SetLocationPanelOpen(bool open)
    {
        if (_locationOpen == open) return;
        _locationOpen = open;
        if (open)
        {
            EnsureLocationPanelLocalized();
            _syncingLocation = true;
            try
            {
                LocationSearchBox.Text = "";
                LocationSearchScroll.Visibility = Visibility.Collapsed;
                LocationCascadePanel.Visibility = Visibility.Visible;
                PopulateCascadePickers(_place?.Invoke());
            }
            finally
            {
                _syncingLocation = false;
            }
        }
        DisclosureAnimator.Toggle(LocationPanelHost, LocationPanel, LocationChevronRotate, open);
    }

    private void OnLocationButtonClick(object sender, RoutedEventArgs e) =>
        SetLocationPanelOpen(!_locationOpen);

    private void PopulateCascadePickers(BarSettings? s)
    {
        bool zh = Loc.Chinese;
        var entry = s != null
            ? WidgetLocations.FindEntry(s.WidgetLocationCountry, s.WidgetLocationRegion, s.WidgetLocationCity)
            : null;
        bool customCity = s != null && !string.IsNullOrWhiteSpace(s.WidgetLocationCity) && entry == null;
        if (customCity)
        {
            _selectedCountryKey = "";
            _selectedRegionKey = "";
            _selectedCityEntry = null;
            UpdateCascadeLabels("—", "—", "—", muted: true);
            return;
        }
        string targetCountry = entry?.CountryEn ?? (s?.WidgetLocationCountry is { Length: > 0 } c ? c : "China");
        var countries = WidgetLocations.Countries();
        var country = countries.FirstOrDefault(x =>
            string.Equals(x.CountryEn, targetCountry, StringComparison.OrdinalIgnoreCase) ||
            string.Equals(x.CountryZh, targetCountry, StringComparison.OrdinalIgnoreCase)) ?? countries[0];
        _selectedCountryKey = country.CountryEn;

        string targetRegion = entry?.RegionEn ?? s?.WidgetLocationRegion ?? "";
        var regions = WidgetLocations.Regions(_selectedCountryKey);
        var region = (!string.IsNullOrWhiteSpace(targetRegion)
            ? regions.FirstOrDefault(x =>
                string.Equals(x.RegionEn, targetRegion, StringComparison.OrdinalIgnoreCase) ||
                string.Equals(x.RegionZh, targetRegion, StringComparison.OrdinalIgnoreCase))
            : null) ?? (regions.Count > 0 ? regions[0] : null);
        _selectedRegionKey = region?.RegionEn ?? "";

        string targetCity = entry?.CityEn ?? s?.WidgetLocationCity ?? "";
        var cities = WidgetLocations.Cities(_selectedCountryKey, _selectedRegionKey);
        var city = (!string.IsNullOrWhiteSpace(targetCity)
            ? cities.FirstOrDefault(x =>
                string.Equals(x.CityEn, targetCity, StringComparison.OrdinalIgnoreCase) ||
                string.Equals(x.CityZh, targetCity, StringComparison.OrdinalIgnoreCase))
            : null) ?? (cities.Count > 0 ? cities[0] : null);
        _selectedCityEntry = city;

        UpdateCascadeLabels(country.CountryName(zh), region?.RegionName(zh) ?? "—", city?.CityName(zh) ?? "—", muted: false);
    }

    private void UpdateCascadeLabels(string country, string region, string city, bool muted)
    {
        var brush = Tokens.Brush(muted ? "InkSecondaryBrush" : "InkBrush");
        CountryPickerText.Text = country;
        CountryPickerText.Foreground = brush;
        RegionPickerText.Text = region;
        RegionPickerText.Foreground = brush;
        CityPickerText.Text = city;
        CityPickerText.Foreground = brush;
    }

    private void OnLocationModeChecked(object sender, RoutedEventArgs e)
    {
        if (_syncingLocation || _place == null || sender is not RadioButton { Tag: string tag })
            return;
        if (tag == "default")
        {
            _followDefault?.Invoke();
            return;
        }
        var s = _place();
        if (tag == "auto")
        {
            if (s.WidgetLocationMode == "auto" && !_isDefault) return;
            _isDefault = false;
            s.WidgetLocationMode = "auto";
            SyncLocationUi(s);
            Chosen();
            return;
        }
        if (!string.IsNullOrWhiteSpace(s.WidgetLocationCity))
        {
            _isDefault = false;
            s.WidgetLocationMode = "manual";
            _syncingLocation = true;
            try
            {
                SyncLocationUi(s);
                PopulateCascadePickers(s);
            }
            finally { _syncingLocation = false; }
            Chosen();
            return;
        }
        var fallback = _selectedCityEntry ?? WidgetLocations.All[0];
        ApplyEntry(fallback, closePanel: false);
        PopulateCascadePickers(s);
    }

    private void OnCountryPickerClick(object sender, RoutedEventArgs e)
    {
        bool zh = Loc.Chinese;
        var countries = WidgetLocations.Countries();
        var items = countries.Select(c => (
            Label: c.CountryName(zh),
            Selected: string.Equals(c.CountryEn, _selectedCountryKey, StringComparison.OrdinalIgnoreCase),
            OnPick: (Action)(() =>
            {
                var firstCity = WidgetLocations.Regions(c.CountryEn)
                    .SelectMany(r => WidgetLocations.Cities(c.CountryEn, r.RegionEn))
                    .FirstOrDefault();
                if (firstCity == null) return;
                ApplyEntry(firstCity, closePanel: false);
                PopulateCascadePickers(_place?.Invoke());
            }))).ToList();
        ShowPickerFlyout(CountryPickerButton, items);
    }

    private void OnRegionPickerClick(object sender, RoutedEventArgs e)
    {
        bool zh = Loc.Chinese;
        string countryKey = !string.IsNullOrWhiteSpace(_selectedCountryKey) ? _selectedCountryKey : "China";
        var regions = WidgetLocations.Regions(countryKey);
        var items = regions.Select(r => (
            Label: r.RegionName(zh),
            Selected: string.Equals(r.RegionEn, _selectedRegionKey, StringComparison.OrdinalIgnoreCase),
            OnPick: (Action)(() =>
            {
                var regionCities = WidgetLocations.Cities(countryKey, r.RegionEn);
                if (regionCities.Count == 0) return;
                ApplyEntry(regionCities[0], closePanel: false);
                PopulateCascadePickers(_place?.Invoke());
            }))).ToList();
        ShowPickerFlyout(RegionPickerButton, items);
    }

    private void OnCityPickerClick(object sender, RoutedEventArgs e)
    {
        bool zh = Loc.Chinese;
        string countryKey = !string.IsNullOrWhiteSpace(_selectedCountryKey) ? _selectedCountryKey : "China";
        var regions = WidgetLocations.Regions(countryKey);
        string regionKey = !string.IsNullOrWhiteSpace(_selectedRegionKey)
            ? _selectedRegionKey
            : (regions.Count > 0 ? regions[0].RegionEn : "");
        var cities = WidgetLocations.Cities(countryKey, regionKey);
        var items = cities.Select(c => (
            Label: c.CityName(zh),
            Selected: _selectedCityEntry != null &&
                      string.Equals(c.CityEn, _selectedCityEntry.CityEn, StringComparison.OrdinalIgnoreCase),
            OnPick: (Action)(() =>
            {
                ApplyEntry(c, closePanel: false);
                PopulateCascadePickers(_place?.Invoke());
            }))).ToList();
        ShowPickerFlyout(CityPickerButton, items);
    }

    private void ShowPickerFlyout(Button anchor, List<(string Label, bool Selected, Action OnPick)> items)
    {
        if (items.Count == 0) return;
        double itemWidth = Math.Max(200, anchor.ActualWidth - 12);
        var list = new StackPanel { Spacing = 2, Width = itemWidth, Padding = new Thickness(0, 0, 12, 0) };
        var rowStyle = (Style)Application.Current.Resources["MenuRowStyle"];
        var flyout = new Flyout
        {
            Placement = FlyoutPlacementMode.BottomEdgeAlignedLeft,
            FlyoutPresenterStyle = (Style)Resources["LocationFlyoutStyle"],
            Content = list,
        };
        Button? selectedBtn = null;
        foreach (var (label, selected, onPick) in items)
        {
            var grid = new Grid { ColumnSpacing = 8 };
            grid.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
            grid.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
            grid.Children.Add(new TextBlock
            {
                Text = label,
                FontSize = 13,
                Foreground = Tokens.Brush("InkBrush"),
                TextTrimming = TextTrimming.CharacterEllipsis,
                VerticalAlignment = VerticalAlignment.Center,
            });
            if (selected)
            {
                var check = new IconView
                {
                    Icon = Icon.Check,
                    Size = IconSize.Sm,
                    Foreground = Tokens.Brush("AccentBrush"),
                    VerticalAlignment = VerticalAlignment.Center,
                };
                Grid.SetColumn(check, 1);
                grid.Children.Add(check);
            }
            var btn = new Button
            {
                Style = rowStyle,
                Content = grid,
                HorizontalContentAlignment = HorizontalAlignment.Stretch,
                Background = Tokens.Brush(selected ? "FillBrush" : "TransparentBrush"),
            };
            if (selected)
                selectedBtn ??= btn;
            btn.Click += (_, _) =>
            {
                flyout.Hide();
                onPick();
            };
            list.Children.Add(btn);
        }
        flyout.Opened += (_, _) => selectedBtn?.StartBringIntoView();
        flyout.ShowAt(anchor);
    }

    private void OnLocationSearchChanged(object sender, TextChangedEventArgs e)
    {
        string query = LocationSearchBox.Text.Trim();
        LocationSearchList.Children.Clear();
        if (query.Length == 0)
        {
            LocationSearchScroll.Visibility = Visibility.Collapsed;
            LocationCascadePanel.Visibility = Visibility.Visible;
            return;
        }
        LocationSearchScroll.Visibility = Visibility.Visible;
        LocationCascadePanel.Visibility = Visibility.Collapsed;
        bool zh = Loc.Chinese;
        var matches = WidgetLocations.Search(query);
        foreach (var item in matches)
            LocationSearchList.Children.Add(BuildSearchResultButton(item, zh));
        bool exact = matches.Any(m => string.Equals(m.CityEn, query, StringComparison.OrdinalIgnoreCase) ||
                                      string.Equals(m.CityZh, query, StringComparison.OrdinalIgnoreCase));
        if (!exact)
            LocationSearchList.Children.Add(BuildCustomCityButton(query));
    }

    private void OnLocationSearchKeyDown(object sender, KeyRoutedEventArgs e)
    {
        if (e.Key != VirtualKey.Enter)
            return;
        string query = LocationSearchBox.Text.Trim();
        if (query.Length == 0)
            return;
        var exact = WidgetLocations.All.FirstOrDefault(m =>
            string.Equals(m.CityEn, query, StringComparison.OrdinalIgnoreCase) ||
            string.Equals(m.CityZh, query, StringComparison.OrdinalIgnoreCase));
        if (exact != null)
            ApplyEntry(exact, closePanel: true);
        else
            ApplyCustomCity(query, closePanel: true);
        e.Handled = true;
    }

    private Button BuildSearchResultButton(WidgetCityEntry entry, bool zh)
    {
        var title = new TextBlock
        {
            Text = entry.CityName(zh),
            FontSize = 13,
            Foreground = Tokens.Brush("InkBrush"),
            TextTrimming = TextTrimming.CharacterEllipsis,
        };
        string subText = string.Equals(entry.RegionName(zh), entry.CityName(zh), StringComparison.OrdinalIgnoreCase)
            ? entry.CountryName(zh)
            : $"{entry.RegionName(zh)} · {entry.CountryName(zh)}";
        var sub = new TextBlock
        {
            Text = subText,
            FontSize = 12,
            Foreground = Tokens.Brush("InkSecondaryBrush"),
            TextTrimming = TextTrimming.CharacterEllipsis,
        };
        var stack = new StackPanel { Spacing = 1, Children = { title, sub } };
        var btn = new Button
        {
            Style = (Style)Application.Current.Resources["MenuRowStyle"],
            Content = stack,
            HorizontalContentAlignment = HorizontalAlignment.Left,
        };
        btn.Click += (_, _) => ApplyEntry(entry, closePanel: true);
        return btn;
    }

    private Button BuildCustomCityButton(string query)
    {
        var title = new TextBlock
        {
            Text = Loc.F("Use “{0}”", query),
            FontSize = 13,
            Foreground = Tokens.Brush("AccentBrush"),
            TextTrimming = TextTrimming.CharacterEllipsis,
        };
        var sub = new TextBlock { Text = Loc.T("Custom city"), FontSize = 12, Foreground = Tokens.Brush("InkSecondaryBrush") };
        var stack = new StackPanel { Spacing = 1, Children = { title, sub } };
        var btn = new Button
        {
            Style = (Style)Application.Current.Resources["MenuRowStyle"],
            Content = stack,
            HorizontalContentAlignment = HorizontalAlignment.Left,
        };
        btn.Click += (_, _) => ApplyCustomCity(query, closePanel: true);
        return btn;
    }

    private void ApplyEntry(WidgetCityEntry entry, bool closePanel)
    {
        if (_place == null || _syncingLocation)
            return;
        _isDefault = false;
        var s = _place();
        s.WidgetLocationMode = "manual";
        s.WidgetLocationCountry = entry.CountryEn;
        s.WidgetLocationRegion = entry.RegionEn;
        s.WidgetLocationCity = entry.CityEn;
        s.WidgetLocationCoords = WidgetLocations.FormatCoords(entry.Lat, entry.Lon);
        s.WidgetLocationTimezone = entry.TimeZoneId;
        SyncLocationUi(s);
        if (closePanel)
            SetLocationPanelOpen(false);
        Chosen();
    }

    private void ApplyCustomCity(string city, bool closePanel)
    {
        if (_place == null || _syncingLocation)
            return;
        _isDefault = false;
        var s = _place();
        s.WidgetLocationMode = "manual";
        s.WidgetLocationCountry = "";
        s.WidgetLocationRegion = "";
        s.WidgetLocationCity = city.Trim();
        s.WidgetLocationCoords = "";
        s.WidgetLocationTimezone = "";
        SyncLocationUi(s);
        if (closePanel)
            SetLocationPanelOpen(false);
        Chosen();
    }
}

using System.Numerics;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Media;
using Windows.Foundation;

namespace Atrium.Settings;

// Sidebar's preview (DESIGN.md §17): one glass sheet at the chosen screen edge with a shared search
// field and up to three sections (Clipboard, Recent files, Shelf) divided by splitters in a 5:3:2 ratio.
public sealed partial class MainWindow
{
    private sealed class SidebarScene : ModuleScene
    {
        private const double CW = 384, DefaultCH = 768, Pad = Design.SpaceL, ContentW = CW - 2 * Pad, Edge = Design.SpaceM;
        private const double SearchH = Design.ControlFieldHeight, SearchGap = Design.SpaceM;
        private const double HeaderH = Design.RowXs, GroupH = Design.RowXs, PinnedH = 24, SplitterH = Design.SpaceS + 1;
        private const double GripW = 32, GripH = 4, CardPad = Design.SpaceM, CardGap = Design.SpaceS, ImageH = 68;
        private const double RowH = Design.RowL, TileW = 82, TileH = 96, TileGap = Design.SpaceS, TileArt = 64;
        private const double MinShelfH = HeaderH + TileH;

        private readonly PanelInk _ink = new();
        private readonly FrameworkElement _search;
        private readonly Canvas _clipboardSection = new() { IsHitTestVisible = false };
        private readonly Canvas _recentSection = new() { IsHitTestVisible = false };
        private readonly Canvas _shelfSection = new() { IsHitTestVisible = false };
        private readonly Canvas _clipboardBody = new() { IsHitTestVisible = false };
        private readonly Canvas _recentBody = new() { IsHitTestVisible = false };
        private readonly Canvas _shelfBody = new() { IsHitTestVisible = false };
        private readonly Grid[] _splitters = new Grid[2];

        private sealed record Frame(double Left, double Top, double LogicalH);

        public SidebarScene(MainWindow m, Border stage, Canvas root) : base(m, stage, root)
        {
            _search = SceneKit.Field(_ink, placeholder: Loc.T("Search"));
            Marks.Children.Add(_search);

            BuildClipboardSection();
            BuildRecentSection();
            BuildShelfSection();

            Marks.Children.Add(_clipboardSection);
            Marks.Children.Add(_recentSection);
            Marks.Children.Add(_shelfSection);

            for (int i = 0; i < _splitters.Length; i++)
            {
                _splitters[i] = BuildSplitter(showGrip: i == 0);
                Marks.Children.Add(_splitters[i]);
            }
        }

        private Grid BuildSectionHeader(string title, int count, string? actionLabel)
        {
            var grid = new Grid { Width = ContentW, Height = HeaderH, IsHitTestVisible = false };
            var left = new StackPanel
            {
                Orientation = Orientation.Horizontal,
                Spacing = Design.SpaceXs,
                VerticalAlignment = VerticalAlignment.Center,
                HorizontalAlignment = HorizontalAlignment.Left,
                IsHitTestVisible = false,
            };
            var titleText = Words(Design.TypeFootnote, _ink.Sub, bold: true);
            titleText.Text = title;
            var countText = Words(Design.TypeFootnote, _ink.Faint);
            countText.Text = count.ToString(System.Globalization.CultureInfo.CurrentCulture);
            left.Children.Add(titleText);
            left.Children.Add(countText);
            grid.Children.Add(left);

            var right = new StackPanel
            {
                Orientation = Orientation.Horizontal,
                Spacing = Design.SpaceS,
                VerticalAlignment = VerticalAlignment.Center,
                HorizontalAlignment = HorizontalAlignment.Right,
                IsHitTestVisible = false,
            };
            if (!string.IsNullOrEmpty(actionLabel))
            {
                var action = Words(Design.TypeFootnote, _ink.Sub);
                action.Text = actionLabel;
                right.Children.Add(action);
            }
            right.Children.Add(new IconView
            {
                Icon = Icon.ChevronDown,
                Size = IconSize.Sm,
                Foreground = _ink.Sub,
                Width = Design.IconSmBox,
                Height = Design.IconSmBox,
                IsHitTestVisible = false,
            });
            grid.Children.Add(right);
            return grid;
        }

        private Grid BuildSplitter(bool showGrip)
        {
            var grid = new Grid { Width = ContentW, Height = SplitterH, IsHitTestVisible = false };
            grid.Children.Add(new Border
            {
                Height = 1,
                Background = _ink.Divider,
                VerticalAlignment = VerticalAlignment.Center,
                IsHitTestVisible = false,
            });
            if (showGrip)
            {
                grid.Children.Add(new Border
                {
                    Width = GripW,
                    Height = GripH,
                    CornerRadius = new(GripH / 2),
                    Background = _ink.Track,
                    HorizontalAlignment = HorizontalAlignment.Center,
                    VerticalAlignment = VerticalAlignment.Center,
                    IsHitTestVisible = false,
                });
            }
            return grid;
        }

        private StackPanel BuildSourceLine(Icon appIcon, string source)
        {
            var row = new StackPanel
            {
                Orientation = Orientation.Horizontal,
                Spacing = Design.SpaceXs,
                VerticalAlignment = VerticalAlignment.Center,
                IsHitTestVisible = false,
            };
            row.Children.Add(new IconView
            {
                Icon = appIcon,
                Size = IconSize.Sm,
                Foreground = _ink.Sub,
                Width = Design.IconSmBox,
                Height = Design.IconSmBox,
                IsHitTestVisible = false,
            });
            var label = Words(Design.TypeFootnote, _ink.Sub);
            label.Text = source;
            row.Children.Add(label);
            return row;
        }

        private Border BuildTextCard(string text, Icon appIcon, string source, out double height)
        {
            var body = Words(Design.TypeBody, _ink.Text, wrap: true);
            body.MaxLines = 3;
            body.Text = text;
            var stack = new StackPanel { Spacing = Design.SpaceS, IsHitTestVisible = false };
            stack.Children.Add(body);
            stack.Children.Add(BuildSourceLine(appIcon, source));
            var card = new Border
            {
                Width = ContentW,
                CornerRadius = new(Design.RadiusS),
                Background = _ink.Card,
                Padding = new(CardPad),
                IsHitTestVisible = false,
                Child = stack,
            };
            card.Measure(new Size(ContentW, double.PositiveInfinity));
            height = Math.Ceiling(card.DesiredSize.Height);
            return card;
        }

        private Border BuildImageCard(Icon appIcon, string source, out double height)
        {
            var thumb = new Grid
            {
                Height = ImageH,
                CornerRadius = new(Design.RadiusXs),
                Background = new SolidColorBrush(PanelInk.WithAlpha(Design.ColorAccent, 0.24)),
                IsHitTestVisible = false,
            };
            thumb.Children.Add(new Border
            {
                CornerRadius = new(Design.RadiusXs),
                Background = new LinearGradientBrush
                {
                    StartPoint = new Point(0, 0),
                    EndPoint = new Point(1, 1),
                    GradientStops =
                    {
                        new GradientStop { Color = PanelInk.WithAlpha(Design.ColorAccent, 0.82), Offset = 0 },
                        new GradientStop { Color = PanelInk.WithAlpha(Design.ColorIndigo, 0.85), Offset = 1 },
                    },
                },
                IsHitTestVisible = false,
            });
            thumb.Children.Add(new Microsoft.UI.Xaml.Shapes.Ellipse
            {
                Width = 22,
                Height = 22,
                Fill = new SolidColorBrush(PanelInk.FromArgb(Design.ColorOrange)),
                HorizontalAlignment = HorizontalAlignment.Right,
                VerticalAlignment = VerticalAlignment.Top,
                Margin = new(0, Design.SpaceS, Design.SpaceL, 0),
                IsHitTestVisible = false,
            });
            thumb.Children.Add(new Border
            {
                Height = 24,
                CornerRadius = new(Design.RadiusS, Design.RadiusS, Design.RadiusXs, Design.RadiusXs),
                Background = new SolidColorBrush(PanelInk.WithAlpha(Design.ColorGreen, 0.72)),
                VerticalAlignment = VerticalAlignment.Bottom,
                IsHitTestVisible = false,
            });
            var stack = new StackPanel { Spacing = Design.SpaceS, IsHitTestVisible = false };
            stack.Children.Add(thumb);
            stack.Children.Add(BuildSourceLine(appIcon, source));
            var card = new Border
            {
                Width = ContentW,
                CornerRadius = new(Design.RadiusS),
                Background = _ink.Card,
                Padding = new(CardPad),
                IsHitTestVisible = false,
                Child = stack,
            };
            card.Measure(new Size(ContentW, double.PositiveInfinity));
            height = Math.Ceiling(card.DesiredSize.Height);
            return card;
        }

        private void BuildClipboardSection()
        {
            _clipboardSection.Children.Add(BuildSectionHeader(Loc.T("Clipboard"), 3, Loc.T("Clear", "sidebar")));
            _clipboardSection.Children.Add(_clipboardBody);

            double y = 0;
            var pinned = SceneKit.SectionHeader(_ink, Loc.T("Pinned"));
            _clipboardBody.Children.Add(pinned);
            Box(pinned, 0, y, ContentW, PinnedH);
            y += PinnedH;

            var card1 = BuildTextCard(
                Loc.T("Quarterly review notes: finalize the Q4 milestones before Friday."),
                Icon.Note,
                $"{Loc.T("Notes")} \u00B7 {Loc.T("2m ago")}",
                out double h1);
            _clipboardBody.Children.Add(card1);
            Put(card1, 0, y, ContentW, h1);
            y += h1 + Design.SpaceL; // the pinned group ends

            var card2 = BuildTextCard(
                "https://github.com/atrium-desktop/atrium",
                Icon.AppWindow,
                $"{Loc.T("Browser")} \u00B7 {Loc.T("14m ago")}",
                out double h2);
            _clipboardBody.Children.Add(card2);
            Put(card2, 0, y, ContentW, h2);
            y += h2 + CardGap;

            var card3 = BuildImageCard(
                Icon.Photo,
                $"{Loc.T("Photos")} \u00B7 {Loc.T("1h ago")}",
                out double h3);
            _clipboardBody.Children.Add(card3);
            Put(card3, 0, y, ContentW, h3);
        }

        private static Border BuildBadgeIcon(Icon icon, uint colorArgb, double size, double radius, IconSize glyphSize) => new()
        {
            Width = size,
            Height = size,
            CornerRadius = new(radius),
            Background = new SolidColorBrush(PanelInk.FromArgb(colorArgb)),
            IsHitTestVisible = false,
            Child = new IconView
            {
                Icon = icon,
                Size = glyphSize,
                Foreground = new SolidColorBrush(PanelInk.FromArgb(Design.ColorInk.Dark)),
                HorizontalAlignment = HorizontalAlignment.Center,
                VerticalAlignment = VerticalAlignment.Center,
                IsHitTestVisible = false,
            },
        };

        private void BuildRecentSection()
        {
            _recentSection.Children.Add(BuildSectionHeader(Loc.T("Recent files"), 3, null));
            _recentSection.Children.Add(_recentBody);

            double y = 0;
            var today = SceneKit.SectionHeader(_ink, Loc.T("Today"));
            _recentBody.Children.Add(today);
            Box(today, 0, y, ContentW, GroupH);
            y += GroupH;

            (string Name, string Detail, Icon Icon, uint Color)[] items =
            [
                ("Design spec v3.md", $"{Loc.T("Documents")} \u00B7 {Loc.T("10m ago")}", Icon.File, Design.ColorAccent),
                ("Budget 2026.xlsx", $"{Loc.T("Documents")} \u00B7 {Loc.T("42m ago")}", Icon.File, Design.ColorGreen),
                ("Hero banner.png", $"{Loc.T("Pictures")} \u00B7 {Loc.T("2h ago")}", Icon.Photo, Design.ColorOrange),
            ];
            foreach (var item in items)
            {
                var lead = BuildBadgeIcon(item.Icon, item.Color, Design.IconXlBox, Design.RadiusS, IconSize.Md);
                var row = SceneKit.Row(_ink, Design.RadiusS, item.Name, subtitle: item.Detail, lead: lead);
                _recentBody.Children.Add(row);
                Put(row, 0, y, ContentW, RowH);
                y += RowH;
            }
        }

        private void BuildShelfSection()
        {
            _shelfSection.Children.Add(BuildSectionHeader(Loc.T("Shelf"), 4, Loc.T("Clear", "shelf")));
            _shelfSection.Children.Add(_shelfBody);

            (string Name, Icon Icon, uint Color)[] tiles =
            [
                ("Slides.pptx", Icon.File, Design.ColorOrange),
                ("Preview.png", Icon.Photo, Design.ColorPink),
                ("Notes.txt", Icon.Note, Design.ColorIndigo),
                ("Assets", Icon.Folder, Design.ColorAccent),
            ];
            for (int i = 0; i < tiles.Length; i++)
            {
                var tile = new Grid { Width = TileW, Height = TileH, IsHitTestVisible = false };
                var stack = new StackPanel
                {
                    Spacing = Design.SpaceXs,
                    HorizontalAlignment = HorizontalAlignment.Center,
                    VerticalAlignment = VerticalAlignment.Center,
                    IsHitTestVisible = false,
                };
                stack.Children.Add(BuildBadgeIcon(tiles[i].Icon, tiles[i].Color, TileArt, Design.RadiusS, IconSize.Xl));
                var label = Words(Design.TypeFootnote, _ink.Text, align: TextAlignment.Center);
                label.Width = TileW - Design.SpaceS;
                label.Text = tiles[i].Name;
                stack.Children.Add(label);
                tile.Children.Add(stack);
                _shelfBody.Children.Add(tile);
                Put(tile, i * (TileW + TileGap), 0, TileW, TileH);
            }
        }

        protected override bool IsOpen => M.CurrentSettings.Sidebar;
        protected override Size PopupSize => new(CW, DefaultCH);
        protected override Vector2 Anchor => new((float)(M.CurrentSettings.SidebarOnLeft ? Edge * S : W - Edge * S), (float)(H / 2));
        protected override void Ink(int piece, bool dark) => _ink.Set(dark);

        protected override (GlassTile[] Tiles, object State) Pieces()
        {
            double w = CW * S;
            double top = Edge * S;
            double h = Math.Max(200 * S, PopupBottom - top);
            double left = M.CurrentSettings.SidebarOnLeft ? Edge * S : Math.Max(Edge * S, W - Edge * S - w);
            return (new[] { new GlassTile(left, top, w, h, Math.Max(Radius, Design.RadiusXl) * S) }, new Frame(left, top, h / S));
        }

        private static void LayoutSection(Canvas section, Canvas body, double x, double y, double height)
        {
            section.Visibility = Visibility.Visible;
            Put(section, x, y, ContentW, height);
            double bodyH = Math.Max(0, height - HeaderH);
            Put(body, 0, HeaderH, ContentW, bodyH);
            body.Clip = new RectangleGeometry { Rect = new Rect(0, 0, ContentW, bodyH) };
        }

        protected override bool Arrange(object state, double dt)
        {
            var f = (Frame)state;
            PlaceMarks(f.Left, f.Top);
            Put(_search, Pad, Pad, ContentW, SearchH);

            var s = M.CurrentSettings;
            var active = new List<(Canvas Section, Canvas Body, double Weight, bool IsShelf)>(3);
            if (s.SidebarClipboard) active.Add((_clipboardSection, _clipboardBody, 5, false));
            else _clipboardSection.Visibility = Visibility.Collapsed;
            if (s.SidebarRecent) active.Add((_recentSection, _recentBody, 3, false));
            else _recentSection.Visibility = Visibility.Collapsed;
            if (s.SidebarShelf) active.Add((_shelfSection, _shelfBody, 2, true));
            else _shelfSection.Visibility = Visibility.Collapsed;

            foreach (var sp in _splitters) sp.Visibility = Visibility.Collapsed;
            if (active.Count == 0) return false;

            double y = Pad + SearchH + SearchGap;
            int dividerCount = active.Count - 1;
            double avail = Math.Max(0, f.LogicalH - Pad - y - dividerCount * SplitterH);
            double[] heights = AllocateHeights(active, avail);

            for (int i = 0; i < active.Count; i++)
            {
                LayoutSection(active[i].Section, active[i].Body, Pad, y, heights[i]);
                y += heights[i];
                if (i < dividerCount)
                {
                    _splitters[i].Visibility = Visibility.Visible;
                    Put(_splitters[i], Pad, y, ContentW, SplitterH);
                    y += SplitterH;
                }
            }
            return false;
        }

        private static double[] AllocateHeights(List<(Canvas Section, Canvas Body, double Weight, bool IsShelf)> active, double avail)
        {
            double[] heights = new double[active.Count];
            double totalWeight = active.Sum(a => a.Weight);
            for (int i = 0; i < active.Count; i++)
                heights[i] = avail * (active[i].Weight / totalWeight);

            int shelfIndex = active.FindIndex(a => a.IsShelf);
            if (shelfIndex >= 0 && active.Count > 1 && heights[shelfIndex] < MinShelfH)
            {
                double shelfH = Math.Min(MinShelfH, avail);
                heights[shelfIndex] = shelfH;
                double restAvail = Math.Max(0, avail - shelfH);
                double restWeight = totalWeight - active[shelfIndex].Weight;
                for (int i = 0; i < active.Count; i++)
                {
                    if (i != shelfIndex)
                        heights[i] = restWeight > 0 ? restAvail * (active[i].Weight / restWeight) : 0;
                }
            }
            return heights;
        }
    }
}

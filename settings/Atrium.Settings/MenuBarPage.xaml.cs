using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Windows.Foundation;

namespace Atrium.Settings;

// The menu bar's page: its controls only; MainWindow.MenuBar.cs fills and wires them.
public sealed partial class MenuBarPage : UserControl
{
    public MenuBarPage()
    {
        InitializeComponent();
    }

    internal event TypedEventHandler<ListViewBase, DragItemsCompletedEventArgs>? MenuBarAppsDragCompleted;

    private void OnMenuBarAppsDragCompleted(ListViewBase sender, DragItemsCompletedEventArgs args) =>
        MenuBarAppsDragCompleted?.Invoke(sender, args);

    internal event RoutedEventHandler? MenuBarRunningOnlyToggled;

    private void OnMenuBarRunningOnlyToggled(object sender, RoutedEventArgs e) =>
        MenuBarRunningOnlyToggled?.Invoke(sender, e);

    private void OnLocalizeTemplate(object sender, RoutedEventArgs e)
    {
        if (sender is DependencyObject root) Loc.LocalizeTemplateControls(root);
    }
}

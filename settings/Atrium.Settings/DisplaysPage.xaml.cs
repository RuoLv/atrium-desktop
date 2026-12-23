using System.Diagnostics;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;

namespace Atrium.Settings;

/// <summary>The displays as they stand, as in Windows' settings.</summary>
public sealed partial class DisplaysPage : UserControl
{
    public DisplaysPage()
    {
        InitializeComponent();
    }

    private void OnSystemDisplays(object sender, RoutedEventArgs e) =>
        Process.Start(new ProcessStartInfo("ms-settings:display") { UseShellExecute = true });
}

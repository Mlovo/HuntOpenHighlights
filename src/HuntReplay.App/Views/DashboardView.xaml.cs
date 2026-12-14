using System.Windows;
using System.Windows.Controls;
using HuntReplay.App.ViewModels;
namespace HuntReplay.App.Views;
public partial class DashboardView : UserControl
{
    private const double RecentCardWidth = 330;
    private const double NarrowWidth = 900;

    public DashboardView()
    {
        InitializeComponent();
        // One more recent clip per ~330 px instead of ever-wider thumbnails: 3 at the minimum window, up to 6.
        SizeChanged += (_, e) =>
        {
            if (DataContext is MainViewModel model) model.RecentCount = Math.Clamp((int)(e.NewSize.Width / RecentCardWidth), 3, 6);
            // Below ~900 px the engine card is too narrow for the GPU name beside the adapter facts: they move under it.
            bool narrow = e.NewSize.Width < NarrowWidth;
            Grid.SetRow(AdapterFacts, narrow ? 1 : 0);
            Grid.SetColumn(AdapterFacts, narrow ? 0 : 1);
            Grid.SetColumnSpan(AdapterFacts, narrow ? 2 : 1);
            AdapterFacts.Margin = narrow ? new Thickness(0, 14, 0, 0) : new Thickness(18, 0, 0, 0);
        };
    }
    private void OpenGallery(object sender, RoutedEventArgs e) { if (DataContext is MainViewModel model) model.Page = "Gallery"; }
}

using System.Windows;
using System.Windows.Controls;
using System.Windows.Media;

namespace HuntReplay.App.Views;

/// <summary>
/// The app's own message box, in the app's theme and language. Called like <see cref="MessageBox.Show(string)"/> so it
/// replaces it one for one; before the theme is loaded (a setup or startup failure) it falls back to the system box.
/// </summary>
internal sealed class StudioDialog : Window
{
    private MessageBoxResult result;

    public static MessageBoxResult Show(string message) => Show(null, message, "HuntReplay Studio");
    public static MessageBoxResult Show(string message, string title, MessageBoxButton buttons = MessageBoxButton.OK,
        MessageBoxImage image = MessageBoxImage.None, string? destructive = null) => Show(null, message, title, buttons, image, destructive);

    /// <param name="destructive">For a Yes/No question whose Yes cannot be undone (a delete): Yes reads this, in red, and Enter answers No.</param>
    public static MessageBoxResult Show(Window? owner, string message, string title, MessageBoxButton buttons = MessageBoxButton.OK,
        MessageBoxImage image = MessageBoxImage.None, string? destructive = null)
    {
        if (Application.Current?.TryFindResource("Background") is not Brush)
            return owner is null ? MessageBox.Show(message, title, buttons, image) : MessageBox.Show(owner, message, title, buttons, image);
        owner ??= Application.Current.MainWindow;
        var dialog = new StudioDialog(message, title, buttons, image, destructive);
        // A hidden window (the app in the tray) cannot own a dialog.
        if (owner is { IsVisible: true } && owner != dialog) dialog.Owner = owner;
        else dialog.WindowStartupLocation = WindowStartupLocation.CenterScreen;
        dialog.ShowDialog();
        return dialog.result;
    }

    private StudioDialog(string message, string title, MessageBoxButton buttons, MessageBoxImage image, string? destructive)
    {
        var loc = Services.LocalizationService.Instance;
        SourceInitialized += (_, _) => Interop.WindowAppearance.DarkCaption(this);
        Title = title; Width = 480; SizeToContent = SizeToContent.Height; ResizeMode = ResizeMode.NoResize;
        WindowStartupLocation = WindowStartupLocation.CenterOwner; ShowInTaskbar = false;
        Background = (Brush)FindResource("Background");
        // Closing with the title bar's X answers like Escape: Cancel, else No, else OK.
        result = buttons switch { MessageBoxButton.YesNoCancel or MessageBoxButton.OKCancel => MessageBoxResult.Cancel, MessageBoxButton.YesNo => MessageBoxResult.No, _ => MessageBoxResult.OK };

        var (glyph, brush) = image switch
        {
            MessageBoxImage.Error => ("", "EventDown"),
            MessageBoxImage.Warning => ("", "Warning"),
            MessageBoxImage.Question => ("", "Accent"),
            _ => ("", "Accent")
        };
        var body = new Grid { Margin = new Thickness(24, 24, 24, 0) };
        body.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        body.ColumnDefinitions.Add(new ColumnDefinition());
        var icon = new Border
        {
            Width = 40, Height = 40, CornerRadius = new CornerRadius(10), Background = (Brush)FindResource("SurfaceRaised"),
            VerticalAlignment = VerticalAlignment.Top, Margin = new Thickness(0, 0, 16, 0),
            Child = new TextBlock { Text = glyph, FontFamily = new FontFamily("Segoe MDL2 Assets"), FontSize = 18, Foreground = (Brush)FindResource(brush), HorizontalAlignment = HorizontalAlignment.Center, VerticalAlignment = VerticalAlignment.Center }
        };
        body.Children.Add(icon);
        var text = new StackPanel();
        Grid.SetColumn(text, 1);
        text.Children.Add(new TextBlock { Text = title, FontSize = 16, FontWeight = FontWeights.SemiBold, TextWrapping = TextWrapping.Wrap, Margin = new Thickness(0, 2, 0, 10) });
        // Long text (release notes) scrolls instead of growing the dialog past the screen.
        text.Children.Add(new ScrollViewer
        {
            MaxHeight = 360, VerticalScrollBarVisibility = ScrollBarVisibility.Auto,
            Content = new TextBlock { Text = message, TextWrapping = TextWrapping.Wrap, Foreground = (Brush)FindResource("Muted"), LineHeight = 19 }
        });
        body.Children.Add(text);

        var row = new StackPanel { Orientation = Orientation.Horizontal, HorizontalAlignment = HorizontalAlignment.Right, Margin = new Thickness(24, 22, 24, 24) };
        void Add(string label, MessageBoxResult value, bool primary = false, bool cancel = false, bool danger = false)
        {
            var button = new Button { Content = label, MinWidth = 96, Margin = new Thickness(10, 0, 0, 0), IsDefault = primary, IsCancel = cancel };
            if (primary) button.Style = (Style)FindResource("PrimaryButton");
            if (danger) { button.Foreground = (Brush)FindResource("EventDown"); button.BorderBrush = (Brush)FindResource("DangerBorder"); }
            button.Click += (_, _) => { result = value; DialogResult = true; };
            row.Children.Add(button);
        }
        switch (buttons)
        {
            case MessageBoxButton.YesNo when destructive is not null:
                Add(loc["Common.Cancel"], MessageBoxResult.No, primary: true, cancel: true); Add(destructive, MessageBoxResult.Yes, danger: true); break;
            case MessageBoxButton.YesNo: Add(loc["Common.No"], MessageBoxResult.No, cancel: true); Add(loc["Common.Yes"], MessageBoxResult.Yes, primary: true); break;
            case MessageBoxButton.YesNoCancel:
                Add(loc["Common.Cancel"], MessageBoxResult.Cancel, cancel: true); Add(loc["Common.No"], MessageBoxResult.No); Add(loc["Common.Yes"], MessageBoxResult.Yes, primary: true); break;
            case MessageBoxButton.OKCancel: Add(loc["Common.Cancel"], MessageBoxResult.Cancel, cancel: true); Add(loc["Common.Ok"], MessageBoxResult.OK, primary: true); break;
            default: Add(loc["Common.Ok"], MessageBoxResult.OK, primary: true, cancel: true); break;
        }
        var root = new DockPanel();
        DockPanel.SetDock(row, Dock.Bottom);
        root.Children.Add(row);
        root.Children.Add(body);
        Content = root;
    }
}

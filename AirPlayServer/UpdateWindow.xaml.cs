using System.Windows;

namespace AirPlayServer;

public partial class UpdateWindow : Window
{
    private readonly string pageUrl;

    internal UpdateWindow(UpdateInfo update)
    {
        pageUrl = update.PageUrl;
        InitializeComponent();
        TitleText.Text = $"{App.ProductName} {update.Version} is available";
        DetailText.Text = $"You have version {UpdateChecker.CurrentVersion}. " +
            "Update opens the release page, where you can download the new version.";
    }

    // Later, Esc and the title bar leave this unset; the next check asks again.
    public bool Ignored { get; private set; }

    private void Update_Click(object sender, RoutedEventArgs e)
    {
        if (!App.OpenExternal(pageUrl))
        {
            MessageBox.Show(this, $"Could not open the release page. Download the update from:\n\n{pageUrl}",
                App.ProductName, MessageBoxButton.OK, MessageBoxImage.Warning);
        }
        Close();
    }

    private void Ignore_Click(object sender, RoutedEventArgs e)
    {
        Ignored = true;
        Close();
    }
}

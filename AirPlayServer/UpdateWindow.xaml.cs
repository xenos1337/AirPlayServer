using System.Windows;

namespace AirPlayServer;

public partial class UpdateWindow : Window
{
    private readonly string pageUrl;

    internal UpdateWindow(UpdateInfo update, bool needsApproval, bool failed)
    {
        pageUrl = update.PageUrl;
        InitializeComponent();
        TitleText.Text = $"{App.ProductName} {update.Tag} is available";
        DetailText.Text = $"You have v{UpdateChecker.CurrentVersion}. The receiver will restart after any active session ends." +
            (needsApproval ? " Windows will ask for administrator permission." : "");
        NotesText.Text = update.Notes.Length > 0 ? update.Notes : "No release notes were provided.";
        ProblemText.Visibility = failed ? Visibility.Visible : Visibility.Collapsed;
    }

    // Later, Esc and the title bar leave both choices unset.
    public bool Install { get; private set; }
    public bool Skipped { get; private set; }

    private void Update_Click(object sender, RoutedEventArgs e)
    {
        Install = true;
        Close();
    }

    private void Skip_Click(object sender, RoutedEventArgs e)
    {
        Skipped = true;
        Close();
    }

    private void Release_Click(object sender, RoutedEventArgs e)
    {
        if (!App.OpenExternal(pageUrl))
        {
            MessageBox.Show(this, $"Could not open the release page. Download the update from:\n\n{pageUrl}",
                App.ProductName, MessageBoxButton.OK, MessageBoxImage.Warning);
        }
    }
}

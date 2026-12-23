using System;
using System.Globalization;
using System.Text;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Input;
using System.Windows.Interop;

namespace AirPlayServer;

// Changes apply immediately, like the rest of the UI; the receiver restarts
// with a new name or PIN policy once it is idle.
public partial class SettingsWindow : Window
{
    private readonly Settings settings;
    private readonly Action applySettings;
    private bool suppressEvents = true;

    internal unsafe SettingsWindow(Settings settings, string hostName, nint mainWindow, Action applySettings)
    {
        this.settings = settings;
        this.applySettings = applySettings;
        InitializeComponent();

        int monitorWidth;
        int monitorHeight;
        Native.GetMonitorSize(mainWindow, &monitorWidth, &monitorHeight);
        MatchMonitorItem.Content = $"Match monitor ({monitorWidth} × {monitorHeight})";

        string defaultName = Settings.DefaultReceiverName(hostName);
        NameDescription.Text = "Shown in Screen Mirroring. An empty box means " +
            (defaultName == hostName ? $"the PC name, {hostName}." : $"{defaultName}.") +
            " Changes apply automatically when disconnected.";
        NameBox.Text = settings.DeviceName;
        ResolutionCombo.SelectedIndex = settings.MatchReceiverMonitor ? 0 : 1;
        WidthBox.Text = $"{settings.CustomWidth}";
        HeightBox.Text = $"{settings.CustomHeight}";
        AutoFullscreenCheck.IsChecked = settings.AutoFullscreenOnConnect;
        VideoStreamingCheck.IsChecked = settings.VideoStreaming;
        MinimizeOnCloseCheck.IsChecked = settings.MinimizeOnClose;
        HideOnDisconnectCheck.IsChecked = settings.HideToTrayOnDisconnect;
        AutoStartCheck.IsChecked = Settings.QueryAutoStart();
        RequirePinCheck.IsChecked = settings.RequirePin;
        HidePinCheck.IsChecked = settings.HidePin;
        CheckForUpdatesCheck.IsChecked = settings.CheckForUpdates;
        AutoUpdateCheck.IsChecked = settings.AutoUpdate;
        VersionText.Text = $"Version {UpdateChecker.CurrentVersion}";
        suppressEvents = false;
        UpdateVisibility();
        UpdateSizeHint();
    }

    public bool QuitRequested { get; private set; }
    internal event Action? CheckRequested;
    internal event Action? UpdateOptionsChanged;

    internal void ShowUpdateStatus(string status, bool busy)
    {
        bool enabled = settings.CheckForUpdates && UpdateChecker.IsReleaseBuild;
        CheckNowButton.IsEnabled = enabled && !busy;
        AutoUpdateCheck.IsEnabled = enabled;
        LastCheckText.Text = settings.LastUpdateCheck is DateTimeOffset check
            ? $"Last checked {check.LocalDateTime:dd MMM yyyy, HH:mm}" : "Never checked";
        UpdateStatusText.Text = !UpdateChecker.IsReleaseBuild ? "Updates are available for x64 release builds."
            : !enabled ? "Update checks are off." : status;
        UpdateStatusText.Visibility = UpdateStatusText.Text.Length == 0 ? Visibility.Collapsed : Visibility.Visible;
    }

    private void CheckNow_Click(object sender, RoutedEventArgs e) => CheckRequested?.Invoke();

    protected override void OnSourceInitialized(EventArgs e)
    {
        base.OnSourceInitialized(e);
        Win32.RemoveMinimizeAndMaximize(new WindowInteropHelper(this).Handle);
    }

    protected override void OnClosed(EventArgs e)
    {
        CommitCustomSize();
        base.OnClosed(e);
    }

    private void UpdateVisibility()
    {
        CustomSizePanel.Visibility = settings.MatchReceiverMonitor ? Visibility.Collapsed : Visibility.Visible;
        PinDescription.Text = settings.RequirePin
            ? "New connections need your approval. After you allow one, this app shows a 4-digit PIN."
            : "Off - devices on your network can connect.";
        VideoStreamingPinWarning.Visibility = settings.VideoStreaming && settings.RequirePin
            ? Visibility.Visible : Visibility.Collapsed;
        PinWarning.Visibility = settings.RequirePin ? Visibility.Visible : Visibility.Collapsed;
        HidePinCard.Visibility = settings.RequirePin ? Visibility.Visible : Visibility.Collapsed;
    }

    // The text is never changed from here, so typing through an input method
    // is not disturbed. A name the receiver cannot use gets a hint and is not
    // applied; the last good one stays in effect.
    private void NameBox_TextChanged(object sender, TextChangedEventArgs e)
    {
        if (suppressEvents)
        {
            return;
        }
        string name = string.IsNullOrWhiteSpace(NameBox.Text) ? "" : NameBox.Text;
        string? problem = name.Length == 0 ? null
            : Encoding.UTF8.GetByteCount(name) > Native.NameMaxBytes
                ? $"Too long. A name can have {Native.NameMaxBytes} plain letters, or fewer with accents, " +
                    "other scripts or emoji."
            : !Native.IsValidName(name) ? "Not supported. A name cannot contain Chinese or control characters."
            : null;
        NameHint.Text = problem == null ? "" : $"{problem} The receiver keeps its current name.";
        NameHint.Visibility = problem != null ? Visibility.Visible : Visibility.Collapsed;
        if (problem != null || name == settings.DeviceName)
        {
            return;
        }
        settings.DeviceName = name;
        applySettings();
    }

    private void Resolution_SelectionChanged(object sender, SelectionChangedEventArgs e)
    {
        if (suppressEvents)
        {
            return;
        }
        settings.MatchReceiverMonitor = ResolutionCombo.SelectedIndex == 0;
        UpdateVisibility();
        applySettings();
    }

    private void Digits_PreviewTextInput(object sender, TextCompositionEventArgs e)
    {
        e.Handled = !IsDigits(e.Text);
    }

    private void Digits_Pasting(object sender, DataObjectPastingEventArgs e)
    {
        if (e.DataObject.GetData(DataFormats.UnicodeText) is not string text || !IsDigits(text))
        {
            e.CancelCommand();
        }
    }

    private static bool IsDigits(string text)
    {
        foreach (char c in text)
        {
            if (!char.IsAsciiDigit(c))
            {
                return false;
            }
        }
        return true;
    }

    private void Size_TextChanged(object sender, TextChangedEventArgs e)
    {
        if (!suppressEvents)
        {
            UpdateSizeHint();
        }
    }

    private void Size_KeyDown(object sender, KeyEventArgs e)
    {
        if (e.Key == Key.Enter)
        {
            CommitCustomSize();
        }
    }

    private void Size_LostKeyboardFocus(object sender, KeyboardFocusChangedEventArgs e)
    {
        CommitCustomSize();
    }

    // Says what can be entered, and warns while what is there is not it.
    private void UpdateSizeHint()
    {
        bool valid = TryReadCustomSize(out _, out _);
        string range = $"Width {Settings.MinReceiverWidth}–{Settings.MaxReceiverWidth} and height " +
            $"{Settings.MinReceiverHeight}–{Settings.MaxReceiverHeight} pixels, even numbers.";
        SizeHint.Text = valid ? range : $"Not applied. {range}";
        SizeHint.Style = (Style)FindResource(valid ? "Description" : "Warning");
    }

    // Only a complete, valid pair is applied. Anything else stays in the boxes
    // for the user to finish and changes nothing.
    private void CommitCustomSize()
    {
        if (!TryReadCustomSize(out int width, out int height) ||
            (width == settings.CustomWidth && height == settings.CustomHeight))
        {
            return;
        }
        settings.CustomWidth = width;
        settings.CustomHeight = height;
        applySettings();
    }

    private bool TryReadCustomSize(out int width, out int height)
    {
        height = 0;
        return TryReadDimension(WidthBox.Text, Settings.MinReceiverWidth, Settings.MaxReceiverWidth, out width) &&
            TryReadDimension(HeightBox.Text, Settings.MinReceiverHeight, Settings.MaxReceiverHeight, out height);
    }

    private static bool TryReadDimension(string text, int minimum, int maximum, out int value)
    {
        return int.TryParse(text, NumberStyles.None, CultureInfo.InvariantCulture, out value) &&
            value >= minimum && value <= maximum && value % 2 == 0;
    }

    private void Option_Click(object sender, RoutedEventArgs e)
    {
        settings.AutoFullscreenOnConnect = AutoFullscreenCheck.IsChecked == true;
        settings.VideoStreaming = VideoStreamingCheck.IsChecked == true;
        settings.MinimizeOnClose = MinimizeOnCloseCheck.IsChecked == true;
        settings.HideToTrayOnDisconnect = HideOnDisconnectCheck.IsChecked == true;
        settings.RequirePin = RequirePinCheck.IsChecked == true;
        settings.HidePin = HidePinCheck.IsChecked == true;
        bool check = CheckForUpdatesCheck.IsChecked == true;
        bool automatic = AutoUpdateCheck.IsChecked == true;
        if (settings.CheckForUpdates != check || settings.AutoUpdate != automatic)
        {
            settings.CheckForUpdates = check;
            settings.AutoUpdate = automatic;
            UpdateOptionsChanged?.Invoke();
        }
        UpdateVisibility();
        applySettings();
    }

    private void AutoStart_Click(object sender, RoutedEventArgs e)
    {
        Settings.ApplyAutoStart(AutoStartCheck.IsChecked == true);
        AutoStartCheck.IsChecked = Settings.QueryAutoStart();
    }

    private void Quit_Click(object sender, RoutedEventArgs e)
    {
        QuitRequested = true;
        Close();
    }
}

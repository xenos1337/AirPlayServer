using System;
using System.Windows;
using System.Windows.Interop;
using System.Windows.Threading;

namespace AirPlayServer;

// Asks whether a device may connect, then shows the receiver's temporary PIN.
// The receiver waits for the answer for a limited time and tells the main
// window when the request or the PIN is no longer valid. However this window
// is closed, the receiver hears about it exactly once: a request that is
// still open is denied, and an approval is withdrawn.
public partial class PinWindow : Window
{
    private enum Stage
    {
        Asking,
        // Allowed; the PIN is on screen or about to be.
        Approved,
        // Answered, or retired by the receiver. Nothing is left to tell it.
        Settled,
    }

    private readonly string pin;
    private readonly bool hidePin;
    private Stage stage = Stage.Asking;
    private DispatcherTimer? privacyDelay;

    internal PinWindow(int generation, string remoteAddress, string pin, bool hidePin)
    {
        Generation = generation;
        this.pin = pin;
        this.hidePin = hidePin;
        InitializeComponent();
        RemoteText.Text = $"From {remoteAddress}";
        Win32.MessageBeep(Win32.MbIconAsterisk);
    }

    public int Generation { get; }

    // The receiver has given up on the request itself. A window that is only
    // still open to say why the connection was denied stays.
    internal void CloseRetired()
    {
        if (stage != Stage.Settled)
        {
            stage = Stage.Settled;
            Close();
        }
    }

    protected override void OnClosed(EventArgs e)
    {
        privacyDelay?.Stop();
        Stage closedIn = stage;
        stage = Stage.Settled;
        if (closedIn == Stage.Asking)
        {
            Native.PinAnswer(Generation, 0);
        }
        else if (closedIn == Stage.Approved)
        {
            Native.PinDismiss(Generation);
        }
        base.OnClosed(e);
    }

    private void Allow_Click(object sender, RoutedEventArgs e)
    {
        if (stage != Stage.Asking)
        {
            return;
        }
        // The window must be out of screen captures before the receiver hears
        // the answer, and only an answer it took makes the PIN valid.
        if (hidePin &&
            !Win32.SetWindowDisplayAffinity(new WindowInteropHelper(this).Handle, Win32.WdaExcludeFromCapture))
        {
            stage = Stage.Settled;
            Native.PinAnswer(Generation, 0);
            AskPanel.Visibility = Visibility.Collapsed;
            FailedPanel.Visibility = Visibility.Visible;
            return;
        }
        if (Native.PinAnswer(Generation, 1) == 0)
        {
            // The request timed out or was replaced while this was open.
            stage = Stage.Settled;
            Close();
            return;
        }
        stage = Stage.Approved;
        AskPanel.Visibility = Visibility.Collapsed;
        PinPanel.Visibility = Visibility.Visible;
        if (!hidePin)
        {
            PinText.Text = pin;
            return;
        }
        // Give the capture exclusion time to take effect before the digits are
        // drawn.
        privacyDelay = new DispatcherTimer { Interval = TimeSpan.FromSeconds(1) };
        privacyDelay.Tick += (_, _) =>
        {
            privacyDelay.Stop();
            PinText.Text = pin;
        };
        privacyDelay.Start();
    }

    // Deny, Close, Esc and the title bar all end here; OnClosed tells the receiver.
    private void Close_Click(object sender, RoutedEventArgs e)
    {
        Close();
    }
}

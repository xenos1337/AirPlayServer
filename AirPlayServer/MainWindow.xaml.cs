using System;
using System.ComponentModel;
using System.IO;
using System.Linq;
using System.Threading.Tasks;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Input;
using System.Windows.Interop;
using System.Windows.Media;
using System.Windows.Media.Animation;
using System.Windows.Media.Imaging;
using System.Windows.Shapes;
using System.Windows.Threading;
using Drawing = System.Drawing;
using Forms = System.Windows.Forms;

namespace AirPlayServer;

public partial class MainWindow : Window
{
    private const double PipLongEdge = 420;
    private const double PipMinLongEdge = 240;
    private const double PipEdgeMargin = 24;
    private const int ConnectVolume = 30;
    private static readonly TimeSpan ServerStartGrace = TimeSpan.FromSeconds(5);
    private const double PanelWidth = 320;
    private static readonly Duration PanelSlideDuration = new(TimeSpan.FromMilliseconds(200));
    private static readonly Duration FadeDuration = new(TimeSpan.FromMilliseconds(200));
    private static readonly TimeSpan UpdateCheckInterval = TimeSpan.FromDays(1);
    private static readonly TimeSpan UpdateRetryInterval = TimeSpan.FromHours(1);
    // How long a requested disconnect may take to be counted as the user's.
    private static readonly TimeSpan SessionEndGrace = TimeSpan.FromSeconds(5);
    // A cover and the track details that belong to it arrive within this.
    private static readonly TimeSpan CoverArtTrackWindow = TimeSpan.FromSeconds(2);
    // Track details and cover art can arrive this long before their session.
    private static readonly TimeSpan EarlyDetailsWindow = TimeSpan.FromSeconds(5);
    private static readonly TimeSpan RecentDropWindow = TimeSpan.FromSeconds(5);
    private static readonly TimeSpan CleanFeedStartGrace = TimeSpan.FromSeconds(2);

    private const int VkEscape = 0x1B;
    private const int VkF1 = 0x70;

    private readonly Settings settings;
    private readonly string hostName;
    private readonly DispatcherTimer statsTimer;
    private readonly DispatcherTimer disconnectTimer;
    private readonly DispatcherTimer saveTimer;
    private readonly DispatcherTimer updateTimer;
    private UpdateInfo? pendingUpdate;
    private UpdateWindow? updatePrompt;
    private bool updatePromptQueued;
    private bool updatePromptInterrupted;
    private readonly Drawing.Icon? trayIcon = LoadTrayIcon();
    private readonly Forms.ContextMenuStrip trayMenu = new();
    private readonly Forms.NotifyIcon tray;
    private nint hwnd;
    private VideoHost? videoHost;
    private PinWindow? pinWindow;
    private PerfWindow? perfWindow;
    private ApStats lastStats;

    private bool connected;
    private string connectedName = "";
    private bool senderPaused;
    private string trackTitle = "";
    private string trackArtist = "";
    private string trackAlbum = "";
    private DateTime trackInfoTime;
    private DateTime coverArtTime;
    // Changes whenever the cover on screen, or on its way there, stops being wanted.
    private int coverArtVersion;
    private byte[]? queuedCoverArt;
    private bool decodingCoverArt;
    private bool disconnectNotice;
    private int serverState = Native.ServerStarting;
    private DateTime serverStartingSince = DateTime.UtcNow;
    private bool receiverReported;
    private int videoWidth;
    private int videoHeight;
    private int rotation;
    private bool videoReady;
    private bool sessionVideoSeen;
    private DateTime sessionEndRequested;
    // The volume in effect. The saved one only changes when the user moves a slider.
    private int volume;
    private ulong droppedFrames;
    private DateTime lastDropTime;
    private DateTime cleanFeedWaitingSince;
    private FirewallStatus firewallStatus = FirewallStatus.Unknown;
    private int firewallCheckId;
    private int firewallChecksRunning;
    private bool controlsPanelShown;
    // Capture privacy keeps the panel open without touching the saved choice.
    private bool controlsForcedOpen;
    private bool fullscreen;
    private bool pip;
    private bool capturePrivacy;
    private bool captureExcluded;
    private bool captureExclusionFailed;
    private bool saveFailureReported;
    private bool quitting;
    private bool updatingControls = true;

    // Restored when leaving fullscreen or picture in picture.
    private WindowStyle savedStyle;
    private ResizeMode savedResizeMode;
    private WindowState savedState;
    private Rect savedBounds;
    private Win32.Rect savedNormalPosition;
    private double savedMinWidth;
    private double savedMinHeight;

    // The window before the session's video was first fitted into it, where
    // the latest fit left it, and whether only the fits have moved it since.
    private Win32.Rect? preSessionRect;
    private double preSessionScale;
    private Win32.Rect fittedRect;
    private bool fitsUntouched;

    internal MainWindow(Settings settings, string hostName)
    {
        this.settings = settings;
        this.hostName = hostName;
        InitializeComponent();

        statsTimer = new DispatcherTimer { Interval = TimeSpan.FromMilliseconds(250) };
        statsTimer.Tick += (_, _) => RefreshStats();
        disconnectTimer = new DispatcherTimer { Interval = TimeSpan.FromMilliseconds(1400) };
        disconnectTimer.Tick += (_, _) =>
        {
            disconnectTimer.Stop();
            disconnectNotice = false;
            UpdateHome();
        };
        saveTimer = new DispatcherTimer { Interval = TimeSpan.FromSeconds(1) };
        saveTimer.Tick += (_, _) =>
        {
            saveTimer.Stop();
            SaveSettings();
        };
        tray = CreateTray();
        // First check shortly after start; CheckForUpdates sets the pace from then on.
        updateTimer = new DispatcherTimer { Interval = TimeSpan.FromSeconds(10) };
        updateTimer.Tick += (_, _) => CheckForUpdates();
        IsVisibleChanged += (_, _) => OnShownOrHidden();
        StateChanged += (_, _) => OnShownOrHidden();
        Activated += (_, _) => QueueUpdatePrompt();

        ScreenCastCheck.IsChecked = settings.ScreenCastEnabled;
        HideInterfaceCheck.IsChecked = settings.ScreenCastHideInterface;
        CropCheck.IsChecked = settings.ScreenCastCropToVideo;
        QualityCombo.SelectedIndex = settings.QualityPreset;
        volume = StartVolume;
        ShowVolume();
        updatingControls = false;

        UpdateView();
    }

    internal bool IsQuitting => quitting;

    private double DpiScale => VisualTreeHelper.GetDpi(this).DpiScaleX;

    private bool VideoShown => connected && videoReady;

    private bool ControlsWanted => settings.ShowControls || controlsForcedOpen;

    // Senders often report full volume when they connect, so every session
    // starts quietly and the user turns it up. The receiver is kept at this
    // volume between sessions: audio can start before the UI hears of it.
    private int StartVolume => Math.Min(settings.LocalVolume, ConnectVolume);

    // Dialogs are never taller than the screen the window is on.
    private double MaxDialogHeight => Win32.GetWorkArea(hwnd).Height / DpiScale;

    internal unsafe bool StartReceiver()
    {
        hwnd = new WindowInteropHelper(this).EnsureHandle();
        HwndSource.FromHwnd(hwnd).AddHook(WndProc);

        ApCallbacks callbacks = NativeCallbacks.Create(this);
        ApConfig config = settings.ToConfig(hostName, volume);
        if (Native.Start(hwnd, &callbacks, &config) == 0)
        {
            return false;
        }

        // Created only now: HwndHost asks for the child window as soon as it is
        // part of a window that has a handle.
        videoHost = new VideoHost(Native.GetView()) { Visibility = Visibility.Collapsed };
        VideoArea.Children.Add(videoHost);

        UpdateCaptureExclusion();
        UpdateStatsTimer();
        CheckFirewall();
        updateTimer.Start();
        // Re-check after the user returns, e.g. from network settings.
        Activated += (_, _) =>
        {
            if (firewallStatus != FirewallStatus.Allowed && firewallChecksRunning == 0)
            {
                CheckFirewall();
            }
        };
        return true;
    }

    private async void CheckForUpdates()
    {
        // Once a day from here on; a check that did not get through is repeated sooner.
        updateTimer.Interval = UpdateCheckInterval;
        if (!settings.CheckForUpdates || !UpdateChecker.IsReleaseBuild)
        {
            return;
        }
        try
        {
            UpdateCheck check = await UpdateChecker.CheckAsync();
            if (quitting)
            {
                return;
            }
            if (!check.Reached)
            {
                updateTimer.Interval = UpdateRetryInterval;
            }
            else if (check.Update != null && check.Update.Tag != settings.IgnoredVersion && updatePrompt == null)
            {
                pendingUpdate = check.Update;
                QueueUpdatePrompt();
            }
        }
        catch (Exception e)
        {
            App.LogError("update", e);
        }
    }

    // Offers a found update once the dispatcher is idle. That is never inside
    // the event that made it possible: showing the window, a disconnect or a
    // dialog closing all finish first, and the conditions are checked again.
    private void QueueUpdatePrompt()
    {
        if (pendingUpdate == null || updatePromptQueued || quitting)
        {
            return;
        }
        updatePromptQueued = true;
        Dispatcher.BeginInvoke(DispatcherPriority.ApplicationIdle, () =>
        {
            updatePromptQueued = false;
            ShowPendingUpdate();
        });
    }

    // Only over an idle home screen in plain view: not during a session or a
    // PIN request, in fullscreen or picture in picture, or over another dialog.
    private void ShowPendingUpdate()
    {
        if (pendingUpdate == null || updatePrompt != null || quitting || connected || pinWindow != null ||
            fullscreen || pip || !IsVisible || WindowState == WindowState.Minimized || !Win32.IsWindowEnabled(hwnd))
        {
            return;
        }
        UpdateInfo update = pendingUpdate;
        pendingUpdate = null;
        UpdateWindow prompt = new(update) { Owner = this };
        updatePrompt = prompt;
        updatePromptInterrupted = false;
        prompt.ShowDialog();
        updatePrompt = null;
        if (prompt.Ignored)
        {
            settings.IgnoredVersion = update.Tag;
            ScheduleSave();
        }
        else if (updatePromptInterrupted)
        {
            pendingUpdate ??= update;
        }
    }

    // A session or a PIN request takes over the window; the update is offered
    // again once that is done.
    private void InterruptUpdatePrompt()
    {
        if (updatePrompt != null)
        {
            updatePromptInterrupted = true;
            updatePrompt.Close();
        }
    }

    private async void CheckFirewall()
    {
        try
        {
            await RefreshFirewallStatus();
        }
        catch (Exception e)
        {
            App.LogError("firewall", e);
        }
    }

    // A check asked for while another is under way reads the rules again, and
    // the one started last has the last word.
    private async Task RefreshFirewallStatus()
    {
        if (Environment.ProcessPath is not string program)
        {
            return;
        }
        int id = ++firewallCheckId;
        FirewallStatus status;
        firewallChecksRunning++;
        try
        {
            status = await Task.Run(() => Firewall.Check(program));
        }
        finally
        {
            firewallChecksRunning--;
        }
        if (id == firewallCheckId && !quitting)
        {
            firewallStatus = status;
            UpdateHome();
        }
    }

    internal void Quit(int exitCode = 0)
    {
        if (quitting)
        {
            return;
        }
        quitting = true;
        // Whatever fails during cleanup, the process must still exit; with
        // every window closed it would otherwise keep running unseen.
        try
        {
            statsTimer.Stop();
            disconnectTimer.Stop();
            saveTimer.Stop();
            updateTimer.Stop();
            pinWindow?.Close();
            perfWindow?.Close();
            // Nobody can act on a failed save any more; it is only logged.
            if (!settings.TrySave(out string error))
            {
                App.LogError("settings", error);
            }

            // Detach WPF from the video window before AirPlayCore destroys it.
            videoHost?.Dispose();
            Native.Stop();
        }
        finally
        {
            tray.Visible = false;
            tray.Dispose();
            trayMenu.Dispose();
            trayIcon?.Dispose();
            Application.Current.Shutdown(exitCode);
        }
    }

    internal void OnConnectionChanged(bool isConnected, string deviceName)
    {
        if (quitting)
        {
            return;
        }
        bool changed = connected != isConnected;
        connected = isConnected;
        connectedName = deviceName;
        if (changed)
        {
            // AirPlayCore resets the view on every connection change.
            rotation = 0;
            videoReady = false;
            senderPaused = false;
            sessionVideoSeen = false;
            lastDropTime = default;
        }
        if (changed && connected)
        {
            disconnectTimer.Stop();
            disconnectNotice = false;
            // Track details and cover art can get here just ahead of this
            // event. Anything older was not sent for this session.
            DateTime now = DateTime.UtcNow;
            if (now - trackInfoTime > EarlyDetailsWindow)
            {
                SetTrack("", "", "");
            }
            if (now - coverArtTime > EarlyDetailsWindow)
            {
                ClearCoverArt();
            }
            InterruptUpdatePrompt();
            ShowFromTray();
        }
        else if (changed)
        {
            SetPictureInPicture(false);
            if (fullscreen)
            {
                ToggleFullscreen();
            }
            SetCapturePrivacy(false);
            perfWindow?.Close();
            // A session the user ended from this window leaves it open.
            bool endedHere = DateTime.UtcNow - sessionEndRequested < SessionEndGrace;
            sessionEndRequested = default;
            if (settings.HideToTrayOnDisconnect && !endedHere)
            {
                Hide();
            }
            RestorePreSessionSize();
            trackInfoTime = default;
            coverArtTime = default;
            SetTrack("", "", "");
            ClearCoverArt();
            volume = StartVolume;
            ShowVolume();
            PushConfig();
            disconnectNotice = true;
            disconnectTimer.Stop();
            disconnectTimer.Start();
            QueueUpdatePrompt();
        }
        UpdateView();
    }

    // The device stopped sending video but stays connected, for example while
    // it is locked or after mirroring ended with audio still playing. The
    // session goes on as it is: window, fullscreen, picture in picture and
    // volume are left alone. A resume needs nothing here; the first frame
    // after it brings the video back in OnVideoSizeChanged.
    internal void OnSenderPausedChanged(bool paused)
    {
        if (quitting || !connected || !paused || senderPaused)
        {
            return;
        }
        senderPaused = true;
        videoReady = false;
        UpdateView();
    }

    // Called once the first frame of a session, of a new video size, or after
    // a pause is on screen. Until then the home screen shows what the device
    // is doing, so the video, window size and controls all appear in one step.
    internal void OnVideoSizeChanged(int width, int height)
    {
        if (quitting || !connected)
        {
            return;
        }
        // What a session does once, it does not repeat after a pause.
        bool firstFrame = !sessionVideoSeen;
        bool sizeChanged = width != videoWidth || height != videoHeight;
        videoWidth = width;
        videoHeight = height;
        videoReady = true;
        senderPaused = false;
        sessionVideoSeen = true;

        if (firstFrame && settings.AutoFullscreenOnConnect && !fullscreen)
        {
            ToggleFullscreen();
        }
        else if (pip)
        {
            if (sizeChanged)
            {
                ResizePipToAspect();
            }
        }
        else if ((firstFrame || sizeChanged) && !fullscreen && !settings.ScreenCastEnabled)
        {
            FitWindowToVideo();
        }
        UpdateView();
    }

    internal void OnTrackInfoChanged(string title, string artist, string album)
    {
        if (quitting)
        {
            return;
        }
        trackInfoTime = DateTime.UtcNow;
        SetTrack(title, artist, album);
    }

    // The image comes from the sender. It is decoded on a pool thread, one at
    // a time; a newer one replaces whatever is still waiting.
    internal async void OnCoverArtChanged(byte[] image)
    {
        if (quitting)
        {
            return;
        }
        coverArtTime = DateTime.UtcNow;
        queuedCoverArt = image;
        if (decodingCoverArt)
        {
            return;
        }
        decodingCoverArt = true;
        try
        {
            while (queuedCoverArt is byte[] next)
            {
                queuedCoverArt = null;
                int version = coverArtVersion;
                BitmapSource? cover = await Task.Run(() => DecodeCoverArt(next));
                // Not if the track or session it was sent for is gone by now.
                if (version == coverArtVersion && !quitting)
                {
                    CoverImage.Source = cover;
                }
            }
        }
        catch (Exception e)
        {
            App.LogError("cover", e);
        }
        finally
        {
            decodingCoverArt = false;
        }
    }

    private static BitmapSource? DecodeCoverArt(byte[] image)
    {
        try
        {
            BitmapImage bitmap = new();
            bitmap.BeginInit();
            bitmap.CacheOption = BitmapCacheOption.OnLoad;
            bitmap.DecodePixelWidth = 176;
            bitmap.StreamSource = new MemoryStream(image);
            bitmap.EndInit();
            // Frozen, it can be handed to the UI thread.
            bitmap.Freeze();
            return bitmap;
        }
        catch (Exception)
        {
            // Whatever is wrong with the sender's image, there is just no cover.
            return null;
        }
    }

    private void SetTrack(string title, string artist, string album)
    {
        // A new track drops the previous cover. Senders send the new cover just
        // before or just after the track details, so a cover that arrived a
        // moment ago already belongs to this track.
        if ((title != trackTitle || artist != trackArtist || album != trackAlbum) &&
            DateTime.UtcNow - coverArtTime > CoverArtTrackWindow)
        {
            ClearCoverArt();
        }
        trackTitle = title;
        trackArtist = artist;
        trackAlbum = album;
        TrackTitleText.Text = title.Length > 0 ? title : "Unknown track";
        TrackDetailText.Text = string.Join(" · ", new[] { artist, album }.Where(s => s.Length > 0));
        TrackDetailText.Visibility = TrackDetailText.Text.Length > 0 ? Visibility.Visible : Visibility.Collapsed;
    }

    // Also drops a cover that is waiting to be decoded or being decoded.
    private void ClearCoverArt()
    {
        coverArtVersion++;
        queuedCoverArt = null;
        CoverImage.Source = null;
    }

    internal void OnPinRequest(int generation, string remoteAddress, string pin)
    {
        if (quitting)
        {
            return;
        }
        pinWindow?.Close();
        InterruptUpdatePrompt();
        ShowFromTray();
        PinWindow window = new(generation, remoteAddress, pin, settings.HidePin) { Owner = this };
        window.Closed += (_, _) =>
        {
            if (pinWindow == window)
            {
                pinWindow = null;
                QueueUpdatePrompt();
            }
        };
        pinWindow = window;
        window.Show();
    }

    internal void OnPinClosed(int generation)
    {
        if (pinWindow != null && pinWindow.Generation == generation)
        {
            pinWindow.CloseRetired();
        }
    }

    // Shortcuts act when the key goes down, so a combination does not depend
    // on which key is let go first. An Esc that closed a drop-down has been
    // handled and never gets here; one that closed a dialog went to the dialog.
    internal void HandleKeyDown(KeyEventArgs e)
    {
        if (e.IsRepeat)
        {
            return;
        }
        Key key = e.Key == Key.System ? e.SystemKey : e.Key;
        ModifierKeys modifiers = Keyboard.Modifiers;
        HandleShortcut(KeyInterop.VirtualKeyFromKey(key),
            (modifiers & ModifierKeys.Control) != 0,
            (modifiers & ModifierKeys.Shift) != 0,
            (modifiers & (ModifierKeys.Alt | ModifierKeys.Windows)) != 0);
    }

    internal void HandleShortcut(int virtualKey, bool ctrl, bool shift, bool alt)
    {
        if (quitting)
        {
            return;
        }
        bool command = ctrl || alt;
        bool plain = !command && !shift;
        switch (virtualKey)
        {
            case VkEscape:
                if (!command && fullscreen)
                {
                    ToggleFullscreen();
                }
                break;
            case 'F':
                if (plain)
                {
                    ToggleFullscreen();
                }
                break;
            case VkF1:
                if (connected && !pip)
                {
                    TogglePerfWindow();
                }
                break;
            // The keys below act on the video, so they wait for it. What is
            // already on can still be turned off while the device has paused.
            case 'P':
                if (plain && (pip || VideoShown))
                {
                    SetPictureInPicture(!pip);
                }
                break;
            case 'H':
                if (ctrl && shift)
                {
                    if (capturePrivacy || VideoShown)
                    {
                        SetCapturePrivacy(!capturePrivacy);
                    }
                }
                else if (plain && VideoShown && !pip)
                {
                    // H leaves diagnostics for the controls, then toggles the controls.
                    if (perfWindow != null)
                    {
                        perfWindow.Close();
                        SetShowControls(true);
                    }
                    else
                    {
                        SetShowControls(!ControlsWanted);
                    }
                }
                break;
            case 'R':
                if (plain && VideoShown)
                {
                    Rotate();
                }
                break;
        }
    }

    internal void ToggleFullscreen()
    {
        if (quitting)
        {
            return;
        }
        if (pip)
        {
            SetPictureInPicture(false);
        }
        if (!fullscreen)
        {
            SaveWindowState();
            fullscreen = true;
            // A borderless window only covers the taskbar when it is maximized
            // after the style change.
            WindowState = WindowState.Normal;
            WindowStyle = WindowStyle.None;
            ResizeMode = ResizeMode.NoResize;
            WindowState = WindowState.Maximized;
        }
        else
        {
            fullscreen = false;
            RestoreWindowState();
        }
        UpdateView();
    }

    // Applies changed settings to the receiver and schedules them to be saved.
    internal void ApplySettings()
    {
        PushConfig();
        UpdateCaptureExclusion();
        ScheduleSave();
        UpdateView();
    }

    private unsafe void PushConfig()
    {
        ApConfig config = settings.ToConfig(hostName, volume);
        Native.SetConfig(&config);
    }

    private void ScheduleSave()
    {
        saveTimer.Stop();
        saveTimer.Start();
    }

    private void SaveSettings()
    {
        if (settings.TrySave(out string error) || saveFailureReported)
        {
            return;
        }
        // Once is enough: later changes would fail for the same reason.
        saveFailureReported = true;
        MessageBox.Show(this,
            $"Settings could not be saved, so changes last until {App.ProductName} closes.\n\n{error}",
            App.ProductName, MessageBoxButton.OK, MessageBoxImage.Warning);
    }

    // The app icon in the size the notification area shows, instead of a
    // larger one scaled down.
    private static Drawing.Icon? LoadTrayIcon()
    {
        if (Environment.ProcessPath is not string path)
        {
            return null;
        }
        try
        {
            return Drawing.Icon.ExtractIcon(path, 0, Forms.SystemInformation.SmallIconSize.Width);
        }
        catch (Exception)
        {
            // An icon is not worth failing over; Windows' stock one is used.
            return null;
        }
    }

    private Forms.NotifyIcon CreateTray()
    {
        trayMenu.Items.Add("Open", null, (_, _) => ShowFromTray());
        trayMenu.Items.Add("Quit", null, (_, _) => Dispatcher.BeginInvoke(() => Quit()));

        Forms.NotifyIcon notifyIcon = new()
        {
            Icon = trayIcon ?? Drawing.SystemIcons.Application,
            Text = App.ProductName,
            ContextMenuStrip = trayMenu,
            Visible = true,
        };
        notifyIcon.MouseClick += (_, e) =>
        {
            if (e.Button == Forms.MouseButtons.Left)
            {
                ShowFromTray();
            }
        };
        return notifyIcon;
    }

    internal void ShowFromTray()
    {
        if (quitting)
        {
            return;
        }
        Show();
        if (WindowState == WindowState.Minimized)
        {
            Win32.ShowWindow(hwnd, Win32.SwRestore);
        }
        // Activate() alone can lose to the Windows foreground lock while another
        // app is in front; a brief topmost cycle lifts the window first.
        if (!Topmost)
        {
            Topmost = true;
            Topmost = false;
        }
        Activate();
    }

    private void OnShownOrHidden()
    {
        UpdateStatsTimer();
        QueueUpdatePrompt();
    }

    // The statistics only feed what is on screen, so they are not read while
    // the window is hidden or minimized.
    private void UpdateStatsTimer()
    {
        bool watch = videoHost != null && !quitting && IsVisible && WindowState != WindowState.Minimized;
        if (watch == statsTimer.IsEnabled)
        {
            return;
        }
        if (watch)
        {
            RefreshStats();
            statsTimer.Start();
        }
        else
        {
            statsTimer.Stop();
        }
    }

    private void UpdateView(bool animatePanel = false)
    {
        bool showVideo = VideoShown;
        if (videoHost != null)
        {
            videoHost.Visibility = showVideo ? Visibility.Visible : Visibility.Collapsed;
        }
        if (!showVideo && HomePanel.Visibility != Visibility.Visible)
        {
            HomePanel.Visibility = Visibility.Visible;
            HomePanel.BeginAnimation(OpacityProperty, new DoubleAnimation(0, 1, FadeDuration));
        }
        else if (showVideo)
        {
            HomePanel.Visibility = Visibility.Collapsed;
        }
        SetControlsPanel(showVideo && ControlsWanted && !pip, animatePanel);
        // The open button cannot float over the native video, so it gets its own
        // strip; fullscreen stays clean and uses H instead.
        ShowControlsStrip.Visibility = showVideo && !ControlsWanted && !pip && !fullscreen
            ? Visibility.Visible : Visibility.Collapsed;
        PipBar.Visibility = pip ? Visibility.Visible : Visibility.Collapsed;
        UpdateHome();
        RefreshControls();
    }

    // Slides the controls panel in or out. Its content keeps a fixed width and
    // is clipped, so nothing reflows while the panel moves.
    private void SetControlsPanel(bool show, bool animate)
    {
        if (show == controlsPanelShown)
        {
            return;
        }
        controlsPanelShown = show;
        if (!animate)
        {
            ControlsPanel.BeginAnimation(WidthProperty, null);
            ControlsPanel.Visibility = show ? Visibility.Visible : Visibility.Collapsed;
            return;
        }

        DoubleAnimation slide = new(show ? PanelWidth : 0, PanelSlideDuration)
        {
            EasingFunction = new CubicEase { EasingMode = EasingMode.EaseOut },
        };
        if (show && ControlsPanel.Visibility != Visibility.Visible)
        {
            slide.From = 0;
        }
        else if (!show)
        {
            slide.Completed += (_, _) =>
            {
                if (!controlsPanelShown)
                {
                    ControlsPanel.Visibility = Visibility.Collapsed;
                }
            };
        }
        ControlsPanel.Visibility = Visibility.Visible;
        ControlsPanel.BeginAnimation(WidthProperty, slide);
    }

    private void UpdateHome()
    {
        bool running = serverState == Native.ServerRunning;
        // Registering with Bonjour normally takes well under a second; only a
        // hung service keeps it starting longer.
        bool starting = serverState == Native.ServerStarting &&
            DateTime.UtcNow - serverStartingSince < ServerStartGrace;
        bool unavailable = !running && !starting;
        // A receiver that stays in "starting" is waiting for Bonjour.
        int error = serverState == Native.ServerStarting ? Native.ServerErrorBonjour : lastStats.ServerError;

        // Music sent to the receiver arrives without any video.
        bool audioOnly = connected && lastStats.AudioStreamRate > 0;
        if (audioOnly)
        {
            HomeTitle.Text = connectedName.Length > 0 ? $"Playing audio from {connectedName}" : "Playing audio";
            HomeDetail.Text = "Start Screen Mirroring on the device to show its screen.";
            AudioVolumeText.Text = $"{volume}%";
            RemoteControls.Visibility = lastStats.RemoteControl != 0 ? Visibility.Visible : Visibility.Collapsed;
            SenderVolumeText.Text = $"Volume on {(connectedName.Length > 0 ? connectedName : "the device")}"
                + $"  {Percent(lastStats.SenderVolume)}%";
        }
        else if (connected && senderPaused)
        {
            HomeTitle.Text = connectedName.Length > 0 ? $"{connectedName} paused mirroring" : "Mirroring paused";
            HomeDetail.Text = "The video comes back on its own when the device resumes, for example after it is unlocked.";
        }
        else if (connected)
        {
            HomeTitle.Text = connectedName.Length > 0 ? $"Connecting to {connectedName}" : "Connecting";
            HomeDetail.Text = "Waiting for the first video frame.";
        }
        else if (disconnectNotice)
        {
            HomeTitle.Text = connectedName.Length > 0 ? $"{connectedName} disconnected" : "Stream disconnected";
            HomeDetail.Text = "Waiting for another device";
        }
        else if (running)
        {
            HomeTitle.Text = "Waiting for a device";
            HomeDetail.Text = "Open Screen Mirroring on your Apple device and choose the receiver below.";
        }
        else if (starting)
        {
            HomeTitle.Text = "Starting receiver";
            HomeDetail.Text = "Registering with Bonjour.";
        }
        else
        {
            HomeTitle.Text = "Receiver unavailable";
            HomeDetail.Text = error switch
            {
                Native.ServerErrorBonjour =>
                    "Bonjour is not responding. Restart it to make the receiver available again.",
                Native.ServerErrorPortInUse =>
                    "Another app is using the AirPlay ports (5001 and 7001). The receiver starts on its own once that app is closed.",
                _ => "The receiver could not start. It keeps trying on its own.",
            };
        }
        AudioCard.Visibility = audioOnly ? Visibility.Visible : Visibility.Collapsed;
        RestartBonjourButton.Visibility =
            unavailable && error == Native.ServerErrorBonjour && !disconnectNotice && !connected
            ? Visibility.Visible : Visibility.Collapsed;

        bool firewallProblem = firewallStatus is FirewallStatus.Blocked or FirewallStatus.BlockedByRule
            or FirewallStatus.PublicNetwork;
        FirewallCard.Visibility = firewallProblem && !connected ? Visibility.Visible : Visibility.Collapsed;
        switch (firewallStatus)
        {
            case FirewallStatus.PublicNetwork:
                FirewallTitle.Text = "This network is set to Public";
                FirewallDetail.Text = "Windows Firewall blocks devices on public networks. Set this network to Private if you trust it.";
                FirewallButton.Content = "Network settings";
                break;
            case FirewallStatus.BlockedByRule:
                FirewallTitle.Text = "A Windows Firewall rule blocks the receiver";
                FirewallDetail.Text = "Devices can see this PC but cannot connect. Remove the inbound rules that block AirPlayServer.exe.";
                FirewallButton.Content = "Firewall rules";
                break;
            default:
                FirewallTitle.Text = "Windows Firewall is blocking the receiver";
                FirewallDetail.Text = "Devices can see this PC but cannot connect.";
                FirewallButton.Content = "Allow";
                break;
        }

        ReceiverNameText.Text = settings.ReceiverName(hostName);
        StatusText.Text = connected ? "Connected"
            : running ? "Ready"
            : starting ? "Starting"
            : serverState == Native.ServerStarting ? "Waiting for Bonjour" : "Offline";
        StatusDot.SetResourceReference(Shape.FillProperty,
            connected || running ? "SystemFillColorSuccessBrush"
            : starting ? "SystemFillColorCautionBrush" : "SystemFillColorCriticalBrush");
    }

    private void RefreshStats()
    {
        lastStats = Native.GetStats();
        if (lastStats.DroppedFrames > droppedFrames)
        {
            lastDropTime = DateTime.UtcNow;
        }
        droppedFrames = lastStats.DroppedFrames;

        // Until the receiver has reported for the first time the snapshot is
        // blank, which reads as offline for no reason. For the first moments
        // that still counts as starting.
        receiverReported |= lastStats.ServerState != Native.ServerOffline ||
            lastStats.ServerError != Native.ServerErrorNone ||
            DateTime.UtcNow - serverStartingSince >= ServerStartGrace;
        int state = receiverReported ? lastStats.ServerState : serverState;
        if (state != serverState)
        {
            serverState = state;
            if (serverState == Native.ServerStarting)
            {
                serverStartingSince = DateTime.UtcNow;
            }
            UpdateHome();
        }
        else if (serverState != Native.ServerRunning || (connected && !videoReady))
        {
            // Also follows the reason the receiver is offline, and audio
            // starting or stopping while no video is shown.
            UpdateHome();
        }
        if (ControlsPanel.Visibility == Visibility.Visible)
        {
            RefreshControls();
        }
    }

    private void RefreshControls()
    {
        ApStats stats = lastStats;
        DateTime now = DateTime.UtcNow;

        string sender = connectedName.Length > 0 ? connectedName : "AirPlay session";
        SessionText.Text = sender;
        SessionText.ToolTip = $"Sender: {sender}\nReceiver: {settings.ReceiverName(hostName)}";

        string resolution = stats.VideoWidth > 0 && stats.VideoHeight > 0
            ? $"{stats.VideoWidth} × {stats.VideoHeight}" : "--";
        string fps = stats.DisplayFps > 0 ? $"{stats.DisplayFps:0.0}" : "--";
        string bitrate = stats.BitrateMbps > 0 ? $"{stats.BitrateMbps:0.0} Mbps" : "--";
        StatsText.Text = $"{resolution}   {fps} fps   {bitrate}";
        // The count covers the whole session; it is only worth a caution while
        // frames are still being dropped.
        DroppedText.Text = $"{stats.DroppedFrames} of {stats.TotalFrames} frames dropped";
        DroppedText.Visibility = now - lastDropTime < RecentDropWindow ? Visibility.Visible : Visibility.Collapsed;

        ViewText.Text = $"{stats.Zoom:0.0}× / {stats.Rotation} deg";
        ResetViewButton.IsEnabled = stats.Zoom > 1.0001f || stats.Rotation != 0;
        PrivacyToggle.IsChecked = capturePrivacy;
        ExclusionWarning.Visibility = captureExclusionFailed ? Visibility.Visible : Visibility.Collapsed;

        ScreenCastOptions.Visibility = settings.ScreenCastEnabled ? Visibility.Visible : Visibility.Collapsed;
        // The clean feed starts within a frame of being switched on, before the
        // next statistics arrive. Only one that stays away is worth a warning.
        if (!controlsPanelShown || !settings.ScreenCastEnabled || stats.CleanFeedReady != 0)
        {
            cleanFeedWaitingSince = default;
        }
        else if (cleanFeedWaitingSince == default)
        {
            cleanFeedWaitingSince = now;
        }
        CleanFeedWaitingText.Visibility =
            cleanFeedWaitingSince != default && now - cleanFeedWaitingSince > CleanFeedStartGrace
            ? Visibility.Visible : Visibility.Collapsed;
        CaptureProtectionText.Visibility = settings.ScreenCastHideInterface && captureExclusionFailed
            ? Visibility.Visible : Visibility.Collapsed;

        AudioText.Text = $"Sender {Percent(stats.SenderVolume)}%  Input {Percent(stats.InputLevel)}%";
        VolumeText.Text = $"{volume}%";
    }

    internal static int Percent(float value) => (int)(Math.Clamp(value, 0f, 1f) * 100f + 0.5f);

    // The session panel and the audio card each have a slider.
    private void ShowVolume()
    {
        bool wasUpdating = updatingControls;
        updatingControls = true;
        VolumeSlider.Value = volume;
        AudioVolumeSlider.Value = volume;
        updatingControls = wasUpdating;
        VolumeText.Text = AudioVolumeText.Text = $"{volume}%";
    }

    // The user's own choice for the panel, which also ends a forced one.
    private void SetShowControls(bool show)
    {
        controlsForcedOpen = false;
        settings.ShowControls = show;
        ScheduleSave();
        UpdateView(animatePanel: true);
    }

    private void Rotate()
    {
        rotation = Native.Rotate();
        if (pip)
        {
            ResizePipToAspect();
        }
    }

    private void TogglePerfWindow()
    {
        if (perfWindow != null)
        {
            perfWindow.Close();
            return;
        }
        PerfWindow window = new() { Owner = this, MaxHeight = MaxDialogHeight };
        window.Closed += (_, _) =>
        {
            if (perfWindow == window)
            {
                perfWindow = null;
            }
        };
        perfWindow = window;
        window.Show();
    }

    private void SetCapturePrivacy(bool enabled)
    {
        if ((enabled && !connected) || capturePrivacy == enabled)
        {
            return;
        }
        capturePrivacy = enabled;
        if (!UpdateCaptureExclusion() && enabled)
        {
            capturePrivacy = false;
            UpdateCaptureExclusion();
            RefreshControls();
            return;
        }
        Native.SetCapturePrivacy(enabled ? 1 : 0);
        // While it is on, the controls open so that it can be turned off
        // again; capture software cannot see this window. The saved choice for
        // the panel is not changed and applies again afterwards.
        controlsForcedOpen = enabled;
        UpdateView(animatePanel: true);
    }

    // Privacy mode and Screen Cast's "Hide interface" both exclude this window
    // from screen capture.
    private bool UpdateCaptureExclusion()
    {
        bool exclude = capturePrivacy || (settings.ScreenCastEnabled && settings.ScreenCastHideInterface);
        if (exclude == captureExcluded)
        {
            return !exclude || !captureExclusionFailed;
        }
        if (Win32.SetWindowDisplayAffinity(hwnd, exclude ? Win32.WdaExcludeFromCapture : Win32.WdaNone))
        {
            captureExcluded = exclude;
            captureExclusionFailed = false;
            return true;
        }
        if (exclude)
        {
            captureExclusionFailed = true;
        }
        return false;
    }

    private void SaveWindowState()
    {
        savedStyle = WindowStyle;
        savedResizeMode = ResizeMode;
        savedState = WindowState == WindowState.Minimized ? WindowState.Normal : WindowState;
        savedBounds = WindowState == WindowState.Normal ? new Rect(Left, Top, Width, Height) : RestoreBounds;
        savedNormalPosition = Win32.GetNormalPosition(hwnd);
        savedMinWidth = MinWidth;
        savedMinHeight = MinHeight;
    }

    private void RestoreWindowState()
    {
        if (WindowState == WindowState.Minimized)
        {
            // It stays minimized and opens as it was when the user restores it.
            WindowStyle = savedStyle;
            ResizeMode = savedResizeMode;
            MinWidth = savedMinWidth;
            MinHeight = savedMinHeight;
            Win32.SetMinimizedRestore(hwnd, savedNormalPosition, savedState == WindowState.Maximized);
            return;
        }
        WindowState = WindowState.Normal;
        WindowStyle = savedStyle;
        ResizeMode = savedResizeMode;
        MinWidth = savedMinWidth;
        MinHeight = savedMinHeight;
        Left = savedBounds.Left;
        Top = savedBounds.Top;
        Width = savedBounds.Width;
        Height = savedBounds.Height;
        Win32.KeepOnDesktop(hwnd);
        WindowState = savedState;
    }

    private void SetPictureInPicture(bool enabled)
    {
        if (pip == enabled || (enabled && !VideoShown))
        {
            return;
        }
        if (enabled)
        {
            if (fullscreen)
            {
                ToggleFullscreen();
            }
            SaveWindowState();
            pip = true;
            perfWindow?.Close();
            WindowState = WindowState.Normal;
            WindowStyle = WindowStyle.None;
            ResizeMode = ResizeMode.CanResize;
            MinWidth = 0;
            MinHeight = 0;
            Topmost = true;
            Title = $"{App.ProductName} - Picture in picture";
            UpdateView();
            SizePip(PipLongEdge, true);
        }
        else
        {
            pip = false;
            Topmost = false;
            Title = App.ProductName;
            RestoreWindowState();
            UpdateView();
        }
    }

    private double PipAspect()
    {
        int width = videoWidth > 0 ? videoWidth : 16;
        int height = videoHeight > 0 ? videoHeight : 9;
        if (rotation == 90 || rotation == 270)
        {
            (width, height) = (height, width);
        }
        return (double)width / height;
    }

    // Sizes the picture-in-picture video area so its long edge is longEdge DIPs
    // at the video's aspect ratio. The window is either placed in the work
    // area's bottom-right corner or kept centered where it is.
    private void SizePip(double longEdge, bool placeBottomRight)
    {
        double aspect = PipAspect();
        double scale = DpiScale;
        double videoWidthDips = aspect >= 1 ? longEdge : longEdge * aspect;
        double videoHeightDips = aspect >= 1 ? longEdge / aspect : longEdge;
        Win32.Rect window = Win32.GetWindowRect(hwnd);
        Win32.Rect client = Win32.GetClientRect(hwnd);
        int outerWidth = (int)Math.Round(videoWidthDips * scale) + window.Width - client.Width;
        int outerHeight = (int)Math.Round((videoHeightDips + PipBar.Height) * scale) + window.Height - client.Height;

        int x;
        int y;
        if (placeBottomRight)
        {
            Win32.Rect work = Win32.GetWorkArea(hwnd);
            int margin = (int)Math.Round(PipEdgeMargin * scale);
            x = Math.Max(work.Left, work.Right - outerWidth - margin);
            y = Math.Max(work.Top, work.Bottom - outerHeight - margin);
        }
        else
        {
            x = window.Left + (window.Width - outerWidth) / 2;
            y = window.Top + (window.Height - outerHeight) / 2;
        }
        Win32.SetWindowPos(hwnd, 0, x, y, outerWidth, outerHeight, Win32.SwpNoZOrder | Win32.SwpNoActivate);
    }

    private void ResizePipToAspect()
    {
        double scale = DpiScale;
        Win32.Rect client = Win32.GetClientRect(hwnd);
        double longEdge = Math.Max(client.Width / scale, client.Height / scale - PipBar.Height);
        SizePip(Math.Max(longEdge, PipMinLongEdge), false);
    }

    // Fits the window to the video within 95% x 80% of the monitor's work area,
    // keeping the window's center where the user left it.
    private void FitWindowToVideo()
    {
        if (videoWidth <= 0 || videoHeight <= 0 || WindowState != WindowState.Normal)
        {
            return;
        }
        double scale = DpiScale;
        Win32.Rect work = Win32.GetWorkArea(hwnd);
        Win32.Rect window = Win32.GetWindowRect(hwnd);
        Win32.Rect client = Win32.GetClientRect(hwnd);
        // Beside the video sits the controls panel or the strip that opens it.
        // Neither is laid out yet when a session's first frame arrives, so the
        // width comes from what the view is about to show.
        double sideWidth = ControlsWanted ? PanelWidth : ShowControlsStrip.Width;
        int chromeWidth = window.Width - client.Width + (int)Math.Round(sideWidth * scale);
        int chromeHeight = window.Height - client.Height;
        (int shownWidth, int shownHeight) = rotation is 90 or 270
            ? (videoHeight, videoWidth) : (videoWidth, videoHeight);

        int maxWidth = Math.Max(1, work.Width * 95 / 100 - chromeWidth);
        int maxHeight = Math.Max(1, work.Height * 80 / 100 - chromeHeight);
        int targetWidth = maxWidth;
        int targetHeight = (int)((long)targetWidth * shownHeight / shownWidth);
        if (targetHeight > maxHeight)
        {
            targetHeight = maxHeight;
            targetWidth = (int)((long)targetHeight * shownWidth / shownHeight);
        }

        int outerWidth = Math.Clamp(targetWidth + chromeWidth, Math.Min((int)Math.Round(MinWidth * scale), work.Width), work.Width);
        int outerHeight = Math.Clamp(targetHeight + chromeHeight, Math.Min((int)Math.Round(MinHeight * scale), work.Height), work.Height);
        int x = Math.Clamp((window.Left + window.Right - outerWidth) / 2, work.Left, work.Right - outerWidth);
        int y = Math.Clamp((window.Top + window.Bottom - outerHeight) / 2, work.Top, work.Bottom - outerHeight);
        if (preSessionRect == null)
        {
            preSessionRect = window;
            preSessionScale = scale;
            fitsUntouched = true;
        }
        else if (!window.Matches(fittedRect))
        {
            fitsUntouched = false;
        }
        Win32.SetWindowPos(hwnd, 0, x, y, outerWidth, outerHeight, Win32.SwpNoZOrder | Win32.SwpNoActivate);
        fittedRect = Win32.GetWindowRect(hwnd);
    }

    // Undoes FitWindowToVideo when the session ends. A window that is still
    // where the fits left it goes back to exactly where it was; one the user
    // has moved or resized since gets its old size around its center.
    private void RestorePreSessionSize()
    {
        if (preSessionRect is not Win32.Rect before)
        {
            return;
        }
        preSessionRect = null;
        if (WindowState != WindowState.Normal)
        {
            return;
        }
        Win32.Rect now = Win32.GetWindowRect(hwnd);
        // It may be on a monitor with a different scale by now.
        double rescale = DpiScale / preSessionScale;
        int width = (int)Math.Round(before.Width * rescale);
        int height = (int)Math.Round(before.Height * rescale);
        bool untouched = fitsUntouched && rescale == 1 && now.Matches(fittedRect);
        int x = untouched ? before.Left : now.Left + (now.Width - width) / 2;
        int y = untouched ? before.Top : now.Top + (now.Height - height) / 2;
        Win32.SetWindowPos(hwnd, 0, x, y, width, height, Win32.SwpNoZOrder | Win32.SwpNoActivate);
        Win32.KeepOnDesktop(hwnd);
    }

    private unsafe nint WndProc(nint window, int message, nint wParam, nint lParam, ref bool handled)
    {
        if (message == Win32.WmSizing && pip)
        {
            ConstrainPipRect((int)wParam, (Win32.Rect*)lParam);
            handled = true;
            return 1;
        }
        return 0;
    }

    // Keeps the picture-in-picture video area at the video's aspect ratio while
    // the user drags an edge or corner.
    private unsafe void ConstrainPipRect(int edge, Win32.Rect* rect)
    {
        double aspect = PipAspect();
        double scale = DpiScale;
        Win32.Rect window = Win32.GetWindowRect(hwnd);
        Win32.Rect client = Win32.GetClientRect(hwnd);
        int chromeWidth = window.Width - client.Width;
        int chromeHeight = window.Height - client.Height + (int)Math.Round(PipBar.Height * scale);
        int width = rect->Width - chromeWidth;
        int height = rect->Height - chromeHeight;
        if (width <= 0 || height <= 0)
        {
            return;
        }

        bool left = edge is Win32.WmszLeft or Win32.WmszTopLeft or Win32.WmszBottomLeft;
        bool right = edge is Win32.WmszRight or Win32.WmszTopRight or Win32.WmszBottomRight;
        bool top = edge is Win32.WmszTop or Win32.WmszTopLeft or Win32.WmszTopRight;
        bool bottom = edge is Win32.WmszBottom or Win32.WmszBottomLeft or Win32.WmszBottomRight;

        int widthFromHeight = (int)(height * aspect + 0.5);
        int heightFromWidth = (int)(width / aspect + 0.5);
        bool driveFromWidth = !top && !bottom;
        if ((left || right) && (top || bottom))
        {
            driveFromWidth = Math.Abs(heightFromWidth - height) <= Math.Abs(widthFromHeight - width);
        }
        int adjustedWidth = driveFromWidth ? width : widthFromHeight;
        int adjustedHeight = driveFromWidth ? heightFromWidth : height;
        int minimumLongEdge = (int)Math.Round(PipMinLongEdge * scale);
        int minimumWidth = aspect >= 1 ? minimumLongEdge : (int)(minimumLongEdge * aspect + 0.5);
        int minimumHeight = aspect >= 1 ? (int)(minimumLongEdge / aspect + 0.5) : minimumLongEdge;
        if (adjustedWidth < minimumWidth || adjustedHeight < minimumHeight)
        {
            adjustedWidth = minimumWidth;
            adjustedHeight = minimumHeight;
        }
        adjustedWidth += chromeWidth;
        adjustedHeight += chromeHeight;

        if (left)
        {
            rect->Left = rect->Right - adjustedWidth;
        }
        else if (right)
        {
            rect->Right = rect->Left + adjustedWidth;
        }
        else
        {
            int centerX = (rect->Left + rect->Right) / 2;
            rect->Left = centerX - adjustedWidth / 2;
            rect->Right = rect->Left + adjustedWidth;
        }
        if (top)
        {
            rect->Top = rect->Bottom - adjustedHeight;
        }
        else if (bottom)
        {
            rect->Bottom = rect->Top + adjustedHeight;
        }
        else
        {
            int centerY = (rect->Top + rect->Bottom) / 2;
            rect->Top = centerY - adjustedHeight / 2;
            rect->Bottom = rect->Top + adjustedHeight;
        }
    }

    private void Window_Closing(object? sender, CancelEventArgs e)
    {
        if (quitting)
        {
            return;
        }
        e.Cancel = true;
        if (connected)
        {
            // Closing during a session ends it and returns to the home screen.
            EndSession();
        }
        else if (settings.MinimizeOnClose)
        {
            Hide();
        }
        else
        {
            Dispatcher.BeginInvoke(() => Quit());
        }
    }

    // The window stays open when the session then ends, also with "Hide to
    // system tray after disconnecting"; the user is right here. The request is
    // only remembered for a moment, so one that came to nothing cannot keep a
    // later session's end from hiding the window.
    private void EndSession()
    {
        sessionEndRequested = DateTime.UtcNow;
        Native.Disconnect();
    }

    private void Window_KeyDown(object sender, KeyEventArgs e)
    {
        HandleKeyDown(e);
    }

    private void PipBar_MouseLeftButtonDown(object sender, MouseButtonEventArgs e)
    {
        // DragMove throws if the button has been let go again by now.
        if (Mouse.LeftButton == MouseButtonState.Pressed)
        {
            DragMove();
        }
    }

    private void HideControls_Click(object sender, RoutedEventArgs e)
    {
        SetShowControls(false);
    }

    private void ShowControls_Click(object sender, RoutedEventArgs e)
    {
        SetShowControls(true);
    }

    private void ExitPip_Click(object sender, RoutedEventArgs e)
    {
        SetPictureInPicture(false);
    }

    private void Rotate_Click(object sender, RoutedEventArgs e)
    {
        Rotate();
    }

    private void ResetView_Click(object sender, RoutedEventArgs e)
    {
        Native.ResetView();
        rotation = 0;
    }

    private void Pip_Click(object sender, RoutedEventArgs e)
    {
        SetPictureInPicture(!pip);
    }

    private void Privacy_Click(object sender, RoutedEventArgs e)
    {
        SetCapturePrivacy(PrivacyToggle.IsChecked == true);
        // Shows the actual state if privacy could not be turned on.
        RefreshControls();
    }

    private void ScreenCast_Click(object sender, RoutedEventArgs e)
    {
        settings.ScreenCastEnabled = ScreenCastCheck.IsChecked == true;
        settings.ScreenCastHideInterface = HideInterfaceCheck.IsChecked == true;
        settings.ScreenCastCropToVideo = CropCheck.IsChecked == true;
        ApplySettings();
    }

    private void Quality_SelectionChanged(object sender, SelectionChangedEventArgs e)
    {
        if (updatingControls || QualityCombo.SelectedIndex < 0)
        {
            return;
        }
        settings.QualityPreset = QualityCombo.SelectedIndex;
        ApplySettings();
    }

    // Moving a slider is the only thing that changes the saved volume.
    private void Volume_ValueChanged(object sender, RoutedPropertyChangedEventArgs<double> e)
    {
        if (updatingControls)
        {
            return;
        }
        volume = (int)Math.Round(((Slider)sender).Value);
        settings.LocalVolume = volume;
        ShowVolume();
        ApplySettings();
    }

    // Play/pause, track and sender volume buttons; each carries its DACP
    // command in Tag.
    private void RemoteCommand_Click(object sender, RoutedEventArgs e)
    {
        if (connected && sender is FrameworkElement { Tag: string command })
        {
            Native.RemoteCommand(command);
        }
    }

    private void Disconnect_Click(object sender, RoutedEventArgs e)
    {
        if (connected)
        {
            EndSession();
        }
    }

    private async void RestartBonjour_Click(object sender, RoutedEventArgs e)
    {
        try
        {
            RestartBonjourButton.IsEnabled = false;
            BonjourRestartResult result;
            try
            {
                result = await Task.Run(BonjourService.Restart);
            }
            finally
            {
                RestartBonjourButton.IsEnabled = true;
            }
            if (quitting)
            {
                return;
            }
            if (result == BonjourRestartResult.Restarted)
            {
                Native.RestartReceiver();
            }
            else if (result == BonjourRestartResult.Failed)
            {
                MessageBox.Show(this, "The Bonjour service could not be restarted.\n\nRestart it in services.msc.",
                    App.ProductName, MessageBoxButton.OK, MessageBoxImage.Error);
            }
        }
        catch (Exception error)
        {
            App.LogError("bonjour", error);
        }
    }

    private async void Firewall_Click(object sender, RoutedEventArgs e)
    {
        try
        {
            if (firewallStatus == FirewallStatus.PublicNetwork)
            {
                App.OpenExternal("ms-settings:network-status");
                return;
            }
            if (firewallStatus == FirewallStatus.BlockedByRule)
            {
                App.OpenExternal(Firewall.RulesConsole);
                return;
            }
            if (Environment.ProcessPath is not string program)
            {
                return;
            }
            FirewallButton.IsEnabled = false;
            FirewallChange change;
            try
            {
                change = await Task.Run(() => Firewall.AllowProgram(program));
            }
            finally
            {
                FirewallButton.IsEnabled = true;
            }
            if (quitting || change == FirewallChange.Declined)
            {
                return;
            }
            // The rule only counts once the firewall is seen to let devices in.
            await RefreshFirewallStatus();
            if (!quitting && (change == FirewallChange.Failed ||
                firewallStatus is FirewallStatus.Blocked or FirewallStatus.BlockedByRule))
            {
                MessageBox.Show(this,
                    "The receiver is still blocked by Windows Firewall.\n\n" +
                    "Allow AirPlayServer.exe on private networks in the Windows Firewall settings.",
                    App.ProductName, MessageBoxButton.OK, MessageBoxImage.Warning);
            }
        }
        catch (Exception error)
        {
            App.LogError("firewall", error);
        }
    }

    private void Settings_Click(object sender, RoutedEventArgs e)
    {
        SettingsWindow dialog = new(settings, hostName, hwnd, ApplySettings)
        {
            Owner = this,
            MaxHeight = MaxDialogHeight,
        };
        dialog.ShowDialog();
        if (dialog.QuitRequested)
        {
            Quit();
        }
    }
}

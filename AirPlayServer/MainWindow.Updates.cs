using System;
using System.IO;
using System.Threading;
using System.Threading.Tasks;
using System.Windows;
using System.Windows.Threading;

namespace AirPlayServer;

public partial class MainWindow
{
    private static readonly TimeSpan UpdateCheckInterval = TimeSpan.FromDays(1);
    private static readonly TimeSpan UpdateRetryInterval = TimeSpan.FromHours(1);
    private const uint ReconnectGraceMs = 3 * 60 * 1000;

    private readonly DispatcherTimer updateTimer = new();
    private SettingsWindow? settingsDialog;
    private UpdateWindow? updatePrompt;
    private (UpdateInfo Info, bool Manual)? pendingUpdate;
    private bool updatePromptQueued;
    private bool updatePromptInterrupted;
    private CancellationTokenSource? updateWork;
    private bool backgroundWork;
    private string updateStatus = "";

    private void ScheduleUpdateCheck(TimeSpan interval)
    {
        updateTimer.Stop();
        if (!quitting && settings.CheckForUpdates && UpdateChecker.IsReleaseBuild)
        {
            updateTimer.Interval = interval;
            updateTimer.Start();
        }
    }

    private void UpdateOptionsChanged()
    {
        if (!settings.CheckForUpdates || (backgroundWork && !settings.AutoUpdate))
        {
            updateWork?.Cancel();
            pendingUpdate = null;
            updateStatus = "";
        }
        ScheduleUpdateCheck(TimeSpan.FromSeconds(10));
        RefreshUpdateStatus();
    }

    private void RefreshUpdateStatus()
    {
        settingsDialog?.ShowUpdateStatus(updateStatus, updateWork != null && !backgroundWork);
    }

    private async void CheckForUpdates(bool manual = false)
    {
        if (quitting || !settings.CheckForUpdates || !UpdateChecker.IsReleaseBuild || updatePrompt != null ||
            (updateWork != null && !(manual && backgroundWork)))
        {
            return;
        }

        // An explicit check replaces even a background download waiting to install.
        updateWork?.Cancel();
        using CancellationTokenSource work = new();
        updateWork = work;
        backgroundWork = !manual;
        updateStatus = "Checking for updates…";
        RefreshUpdateStatus();
        TimeSpan next = UpdateCheckInterval;
        try
        {
            UpdateInfo? update = await UpdateChecker.CheckAsync(work.Token);
            work.Token.ThrowIfCancellationRequested();
            pendingUpdate = null;
            updateStatus = update == null ? "You’re up to date." : "";
            if (update != null && (manual || update.Tag != settings.IgnoredVersion))
            {
                updateStatus = $"{update.Tag} is available.";
                pendingUpdate = (update, manual);
                QueueUpdatePrompt();
            }
        }
        catch (Exception e)
        {
            if (!work.IsCancellationRequested)
            {
                App.LogError("update", e);
                updateStatus = "Couldn’t check for updates. Try again later.";
                next = UpdateRetryInterval;
            }
        }
        finally
        {
            if (updateWork == work)
            {
                updateWork = null;
                if (!quitting && !work.IsCancellationRequested)
                {
                    settings.LastUpdateCheck = DateTimeOffset.UtcNow;
                    ScheduleSave();
                    ScheduleUpdateCheck(next);
                }
                RefreshUpdateStatus();
            }
        }
    }

    // Let activation, the end of a session or closing a dialog finish before
    // choosing an owner. An automatic install also works while hidden in the tray.
    private void QueueUpdatePrompt()
    {
        if ((pendingUpdate == null && settings.UpdatedVersion == "") || updatePromptQueued || quitting)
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

    private void ShowPendingUpdate()
    {
        if (quitting || updatePrompt != null || pinWindow != null)
        {
            return;
        }
        bool home = !connected && !streaming && !fullscreen && !pip && IsVisible && WindowState != WindowState.Minimized &&
            Win32.IsWindowEnabled(hwnd);
        if (home && settings.UpdatedVersion != "")
        {
            ShowUpdatedNotice();
        }
        if (pendingUpdate is not { } pending || updateWork != null || !settings.CheckForUpdates)
        {
            return;
        }
        (UpdateInfo update, bool manual) = pending;
        bool failed = update.Tag == settings.FailedVersion;
        bool approval = UpdateInstaller.NeedsApproval();
        if (!manual && !failed && settings.AutoUpdate && !approval)
        {
            pendingUpdate = null;
            InstallUpdate(update, background: true);
            return;
        }

        // A manual check can show the prompt over Settings during audio playback.
        Window? owner = manual ? settingsDialog : null;
        if (owner == null && !home)
        {
            return;
        }
        pendingUpdate = null;
        UpdateWindow prompt = new(update, approval, failed) { Owner = owner ?? this, MaxHeight = MaxDialogHeight };
        updatePrompt = prompt;
        updatePromptInterrupted = false;
        prompt.ShowDialog();
        updatePrompt = null;
        if (quitting || !settings.CheckForUpdates)
        {
            return;
        }
        if (prompt.Skipped)
        {
            settings.IgnoredVersion = update.Tag;
            ScheduleSave();
        }
        else if (prompt.Install)
        {
            settingsDialog?.Close();
            InstallUpdate(update, background: false);
            return;
        }
        else if (updatePromptInterrupted)
        {
            pendingUpdate = pending;
            QueueUpdatePrompt();
        }
        updateStatus = "";
        RefreshUpdateStatus();
    }

    private void InterruptUpdatePrompt()
    {
        if (updatePrompt != null)
        {
            updatePromptInterrupted = true;
            updatePrompt.Close();
        }
    }

    private void InstallStatus(string status)
    {
        updateStatus = status;
        RefreshUpdateStatus();
        if (!backgroundWork)
        {
            UpdateNotice.Text = status;
            UpdateNotice.Visibility = status.Length == 0 ? Visibility.Collapsed : Visibility.Visible;
        }
    }

    private async void InstallUpdate(UpdateInfo update, bool background)
    {
        using CancellationTokenSource work = new();
        updateWork = work;
        backgroundWork = background;
        uint grace = background ? ReconnectGraceMs : 0;
        try
        {
            InstallStatus($"Waiting for the receiver to be idle before updating to {update.Tag}…");
            await WaitForIdle(grace, work.Token);
            InstallStatus($"Downloading and verifying {update.Tag}…");
            using UpdateInstaller installer = new();
            await installer.PrepareAsync(update, work.Token);
            InstallStatus($"Ready to install {update.Tag} when the receiver is idle.");
            do
            {
                await WaitForIdle(grace, work.Token);
                if (!settings.TrySave(out string error))
                {
                    throw new IOException(error);
                }
            }
            while (!installer.TryCommit(grace));

            // No dispatch or asynchronous work between committing shutdown and Quit.
            UpdateInstaller.Restart mode = !IsVisible ? UpdateInstaller.Restart.Tray
                : WindowState == WindowState.Minimized ? UpdateInstaller.Restart.Minimized
                : WindowState == WindowState.Maximized ? UpdateInstaller.Restart.Maximized
                : UpdateInstaller.Restart.Normal;
            Quit((int)mode);
        }
        catch (Exception e)
        {
            if (!quitting && !work.IsCancellationRequested)
            {
                App.LogError("update", e);
                OfferRetry(update);
            }
        }
        finally
        {
            if (updateWork == work)
            {
                updateWork = null;
                if (!quitting)
                {
                    InstallStatus("");
                }
            }
        }
    }

    // A receiver left in the tray must not repeatedly restart for the same failed release.
    private void OfferRetry(UpdateInfo update)
    {
        settings.FailedVersion = update.Tag;
        ScheduleSave();
        pendingUpdate = (update, false);
        QueueUpdatePrompt();
    }

    private async Task WaitForIdle(uint grace, CancellationToken cancellation)
    {
        cancellation.ThrowIfCancellationRequested();
        while (connected || streaming || pinWindow != null || settingsDialog != null || !Win32.IsWindowEnabled(hwnd) ||
            Native.UpdateIfIdle(grace, beginShutdown: 0) == 0)
        {
            await Task.Delay(TimeSpan.FromSeconds(2), cancellation);
            cancellation.ThrowIfCancellationRequested();
        }
    }

    internal void FinishUpdate(UpdateInfo? attempted, bool failed)
    {
        if (attempted == null || !UpdateChecker.IsReleaseBuild)
        {
            return;
        }
        ScheduleUpdateCheck(UpdateCheckInterval);
        if (!failed && attempted.Version == UpdateChecker.CurrentVersion)
        {
            settings.FailedVersion = "";
            settings.UpdatedVersion = attempted.Tag;
            ScheduleSave();
            QueueUpdatePrompt();
        }
        else if (attempted.Version > UpdateChecker.CurrentVersion && settings.CheckForUpdates)
        {
            OfferRetry(attempted);
        }
    }

    private async void ShowUpdatedNotice()
    {
        string notice = $"Updated to {settings.UpdatedVersion}";
        settings.UpdatedVersion = "";
        ScheduleSave();
        UpdateNotice.Text = notice;
        UpdateNotice.Visibility = Visibility.Visible;
        await Task.Delay(TimeSpan.FromSeconds(8));
        if (UpdateNotice.Text == notice)
        {
            UpdateNotice.Visibility = Visibility.Collapsed;
        }
    }
}

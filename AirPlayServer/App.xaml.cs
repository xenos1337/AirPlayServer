using System;
using System.ComponentModel;
using System.Diagnostics;
using System.Globalization;
using System.Net;
using System.Net.Sockets;
using System.Runtime.InteropServices;
using System.Threading;
using System.Threading.Tasks;
using System.Windows;

namespace AirPlayServer;

public partial class App : Application
{
    // The name in window titles, message boxes and the notification area.
    internal const string ProductName = "AirPlay Server";

    private const string InstanceMutexName = @"Local\AirPlayServer.Instance";
    private const string ActivateEventName = @"Local\AirPlayServer.Activate";
    private const string ActivatedEventName = @"Local\AirPlayServer.Activated";
    private const string BonjourDownloadUrl = "https://support.apple.com/kb/DL999";
    private const int LogPathBytes = 1024;
    private static readonly TimeSpan ActivationTimeout = TimeSpan.FromSeconds(10);
    private static readonly TimeSpan FatalQuitTimeout = TimeSpan.FromSeconds(10);

    private static bool debugLogging;

    // Held for the life of the process; both receivers would need ports 5001/7001.
    private Mutex? instanceMutex;
    private EventWaitHandle? activateEvent;
    // Set once the window has been shown for another start of the app.
    private EventWaitHandle? activatedEvent;
    // Must stay referenced: a collected registration stops listening.
    private RegisteredWaitHandle? activateWait;
    private int fatalErrorShown;

    // Opens a web page, a settings page or a document with whatever Windows
    // uses for it. False if that did not work.
    internal static bool OpenExternal(string target)
    {
        try
        {
            Process.Start(new ProcessStartInfo(target) { UseShellExecute = true })?.Dispose();
            return true;
        }
        catch (Exception e) when (e is Win32Exception or InvalidOperationException)
        {
            return false;
        }
    }

    // Unexpected errors go to the debug log, if there is one (see --debug).
    internal static void LogError(string category, object error)
    {
        if (debugLogging)
        {
            Native.DebugWrite(category, error.ToString() ?? "");
        }
    }

    protected override void OnStartup(StartupEventArgs e)
    {
        base.OnStartup(e);

        // The interface is in English only, so numbers are written the same
        // way on every PC, whichever thread formats them.
        CultureInfo.DefaultThreadCurrentCulture = CultureInfo.InvariantCulture;
        CultureInfo.CurrentCulture = CultureInfo.InvariantCulture;
        if (e.Args is ["--apply-update", ..])
        {
            try
            {
                UpdateInstaller.RunHelper(e.Args);
                Shutdown();
            }
            catch (Exception)
            {
                // The receiver waits for a ready signal and stays running on failure.
                Shutdown(1);
            }
            return;
        }
        InstallExceptionHandlers();
        Start(e.Args);
    }

    protected override void OnExit(ExitEventArgs e)
    {
        activateWait?.Unregister(null);
        activateEvent?.Dispose();
        activatedEvent?.Dispose();
        instanceMutex?.Dispose();
        base.OnExit(e);
    }

    protected override void OnSessionEnding(SessionEndingCancelEventArgs e)
    {
        base.OnSessionEnding(e);
        // Unless a handler cancelled, WPF shuts the app down as soon as this
        // returns. The receiver has to be stopped first, and in order.
        if (!e.Cancel)
        {
            (MainWindow as MainWindow)?.Quit();
        }
    }

    // An exception in here ends up in Fail like any other on this thread.
    private async void Start(string[] args)
    {
        bool tray = HasFlag(args, "--tray");
        if (!ClaimInstance(quiet: tray))
        {
            Shutdown();
            return;
        }
        if (!StartDebugLog(args) || !await EnsureBonjour())
        {
            Shutdown(1);
            return;
        }

        MainWindow window = new(Settings.Load(), GetHostName());
        MainWindow = window;
        if (!window.StartReceiver())
        {
            MessageBox.Show("The AirPlay receiver could not be started.", ProductName,
                MessageBoxButton.OK, MessageBoxImage.Error);
            window.Quit(1);
            return;
        }

        EventWaitHandle shown = activatedEvent!;
        activateWait = ThreadPool.RegisterWaitForSingleObject(activateEvent!,
            (_, _) => window.Dispatcher.BeginInvoke(() =>
            {
                if (!window.IsQuitting)
                {
                    window.ShowFromTray();
                    shown.Set();
                }
            }), null, Timeout.Infinite, false);

        if (HasFlag(args, "--minimized"))
        {
            window.WindowState = WindowState.Minimized;
        }
        else if (HasFlag(args, "--maximized"))
        {
            window.WindowState = WindowState.Maximized;
        }
        // --tray (used by the sign-in entry) stays in the notification area
        // until a device connects.
        if (!tray)
        {
            window.Show();
        }
        window.FinishUpdate(UpdateInstaller.Finish(args), HasFlag(args, "--update-failed"));
    }

    // Flags are whole arguments: "--trayicon" or a path that contains "/debug"
    // is not one.
    private static bool HasFlag(string[] args, string flag)
    {
        return Array.IndexOf(args, flag) >= 0;
    }

    // False if AirPlay Server already runs for this user. Unless this is the
    // quiet start at sign-in, the running one is asked to show its window and
    // the user is told if it does not.
    private bool ClaimInstance(bool quiet)
    {
        string problem;
        try
        {
            instanceMutex = new Mutex(true, InstanceMutexName, out bool first);
            if (first)
            {
                activateEvent = new EventWaitHandle(false, EventResetMode.AutoReset, ActivateEventName);
                activatedEvent = new EventWaitHandle(false, EventResetMode.AutoReset, ActivatedEventName);
                return true;
            }
            if (quiet || ActivateRunningInstance())
            {
                return false;
            }
            problem = "AirPlay Server is already running but does not respond.\n\n" +
                "End AirPlayServer.exe in Task Manager, then start it again.";
        }
        catch (UnauthorizedAccessException)
        {
            // The running one was started as administrator, which puts its
            // mutex and events out of reach.
            if (quiet)
            {
                return false;
            }
            problem = "AirPlay Server is already running as administrator, so it cannot be brought to the front from here.\n\n" +
                "Open it from its icon in the notification area.";
        }
        MessageBox.Show(problem, ProductName, MessageBoxButton.OK, MessageBoxImage.Information);
        return false;
    }

    // Asks the running instance to show its window. False if it has not done
    // so in time, for example because it hangs.
    private static bool ActivateRunningInstance()
    {
        if (!EventWaitHandle.TryOpenExisting(ActivateEventName, out EventWaitHandle? activate))
        {
            return false;
        }
        using (activate)
        {
            // A version from before the answer existed is taken at its word.
            if (!EventWaitHandle.TryOpenExisting(ActivatedEventName, out EventWaitHandle? activated))
            {
                activate.Set();
                return true;
            }
            using (activated)
            {
                activated.Reset();
                activate.Set();
                return activated.WaitOne(ActivationTimeout);
            }
        }
    }

    // Makes the first call into AirPlayCore.dll, so this is where a broken
    // installation shows. False if the app cannot go on.
    private static bool StartDebugLog(string[] args)
    {
        bool requested = HasFlag(args, "--debug") || HasFlag(args, "/debug");
        string? logPath;
        try
        {
            // AirPlayCore looks for the flag anywhere in the text it is given.
            logPath = StartNativeLog(requested ? string.Join(" ", args) : "");
        }
        catch (Exception e) when (e is DllNotFoundException or BadImageFormatException or EntryPointNotFoundException)
        {
            string architecture = RuntimeInformation.ProcessArchitecture.ToString().ToLowerInvariant();
            MessageBox.Show(
                "AirPlay Server cannot start because AirPlayCore.dll, or a file it needs, could not be loaded.\n\n" +
                "Install AirPlay Server again. If that does not help, install the Microsoft Visual C++ " +
                $"Redistributable ({architecture}).\n\n{e.Message}",
                ProductName, MessageBoxButton.OK, MessageBoxImage.Error);
            return false;
        }

        if (logPath != null)
        {
            debugLogging = true;
            MessageBox.Show("Debug logging is enabled.\n\nLog file:\n" + logPath,
                ProductName, MessageBoxButton.OK, MessageBoxImage.Information);
        }
        else if (requested)
        {
            MessageBox.Show("Debug logging was requested, but the log file could not be created.\n\n" +
                "Check that %LOCALAPPDATA% is writable and try again.",
                ProductName, MessageBoxButton.OK, MessageBoxImage.Error);
        }
        return true;
    }

    private static unsafe string? StartNativeLog(string commandLine)
    {
        byte* path = stackalloc byte[LogPathBytes];
        return Native.DebugStart(commandLine, path, LogPathBytes) != 0 ? Marshal.PtrToStringUTF8((nint)path) : null;
    }

    // False if the receiver cannot run because Bonjour is missing or stopped;
    // the user has been told why.
    private static async Task<bool> EnsureBonjour()
    {
        (int status, uint error) = QueryBonjour();
        switch (status)
        {
            case Native.BonjourMissing:
                MessageBoxResult download = MessageBox.Show(
                    "Bonjour is not installed.\n\n" +
                    "AirPlay Server needs Apple's Bonjour so that devices can find this PC. " +
                    "Install it, then start AirPlay Server again.\n\n" +
                    "Open the Bonjour download page now?",
                    ProductName, MessageBoxButton.YesNo, MessageBoxImage.Warning);
                if (download == MessageBoxResult.Yes && !OpenExternal(BonjourDownloadUrl))
                {
                    MessageBox.Show($"The download page could not be opened. Get Bonjour from:\n\n{BonjourDownloadUrl}",
                        ProductName, MessageBoxButton.OK, MessageBoxImage.Warning);
                }
                return false;
            case Native.BonjourStopped:
            case Native.BonjourStartFailed:
                string problem = status == Native.BonjourStopped
                    ? "The Bonjour service is not running."
                    : $"The Bonjour service could not be started (error {error}).";
                MessageBoxResult start = MessageBox.Show(problem + "\n\n" +
                    "AirPlay Server cannot run without it. Start the service now? " +
                    "Windows will ask for administrator permission.",
                    ProductName, MessageBoxButton.YesNo, MessageBoxImage.Warning);
                if (start != MessageBoxResult.Yes)
                {
                    return false;
                }
                switch (await Task.Run(BonjourService.Restart))
                {
                    case BonjourRestartResult.Restarted:
                        return true;
                    case BonjourRestartResult.Declined:
                        MessageBox.Show("The Bonjour service was not started, so AirPlay Server will close.",
                            ProductName, MessageBoxButton.OK, MessageBoxImage.Warning);
                        return false;
                    default:
                        MessageBox.Show("The Bonjour service could not be started.\n\n" +
                            "Start it in services.msc, then start AirPlay Server again.",
                            ProductName, MessageBoxButton.OK, MessageBoxImage.Error);
                        return false;
                }
            default:
                return true;
        }
    }

    private static unsafe (int Status, uint Error) QueryBonjour()
    {
        uint error = 0;
        int status = Native.CheckBonjour(&error);
        return (status, error);
    }

    private void InstallExceptionHandlers()
    {
        DispatcherUnhandledException += (_, args) =>
        {
            // Handled, so that the app can leave in order rather than crash.
            args.Handled = true;
            Fail(args.Exception);
        };
        AppDomain.CurrentDomain.UnhandledException += (_, args) => FailOffDispatcher(args.ExceptionObject);
        TaskScheduler.UnobservedTaskException += (_, args) =>
        {
            // Nobody waited for that task, so nothing depends on its result.
            LogError("task", args.Exception);
            args.SetObserved();
        };
    }

    // On the UI thread. Tells the user once, whatever else goes wrong while
    // the message is open, then quits the normal way so that the receiver is
    // stopped in order.
    private void Fail(object error)
    {
        LogError("crash", error);
        if (MainWindow is MainWindow { IsQuitting: true } || Interlocked.Exchange(ref fatalErrorShown, 1) != 0)
        {
            return;
        }
        MessageBox.Show(FatalMessage(error), ProductName, MessageBoxButton.OK, MessageBoxImage.Error);
        if (MainWindow is MainWindow window)
        {
            window.Quit(1);
        }
        else
        {
            Shutdown(1);
        }
    }

    // On the thread that failed; the runtime ends the process when this returns.
    private void FailOffDispatcher(object error)
    {
        if (Dispatcher.CheckAccess())
        {
            Fail(error);
            return;
        }
        LogError("crash", error);
        if (Interlocked.Exchange(ref fatalErrorShown, 1) != 0)
        {
            return;
        }
        MessageBox.Show(FatalMessage(error), ProductName, MessageBoxButton.OK, MessageBoxImage.Error);
        // The receiver is still stopped on the UI thread. That thread may be
        // waiting for this one, so it is not waited for without limit.
        Dispatcher.BeginInvoke(() => (MainWindow as MainWindow)?.Quit(1)).Wait(FatalQuitTimeout);
    }

    private static string FatalMessage(object error)
    {
        string detail = error is Exception exception
            ? $"{exception.GetType().Name}: {exception.Message}" : error.ToString() ?? "";
        return $"AirPlay Server ran into a problem and has to close.\n\n{detail}";
    }

    private static string GetHostName()
    {
        string name = "";
        try
        {
            name = Dns.GetHostName();
        }
        catch (SocketException)
        {
        }
        if (name.Length == 0)
        {
            name = Environment.MachineName;
        }
        return name.Length > 0 ? name : Settings.FallbackReceiverName;
    }
}

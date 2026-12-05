using System;
using System.ComponentModel;
using System.Diagnostics;
using System.IO;

namespace AirPlayServer;

internal enum BonjourRestartResult
{
    Restarted,
    Declined,
    Failed,
}

internal static class BonjourService
{
    private const int ErrorCancelled = 1223;
    private const int TimeoutMs = 60000;

    // Stops and starts the Bonjour service. Controlling a service needs
    // administrator rights, so Windows shows a UAC prompt. Blocks until done,
    // for a minute at most; call it off the UI thread.
    public static BonjourRestartResult Restart()
    {
        // One elevated command prompt runs both steps, so Windows asks only
        // once. Both programs are started by their full paths, and nothing in
        // the command line comes from outside this method.
        string net = Path.Combine(Environment.SystemDirectory, "net.exe");
        ProcessStartInfo info = new(Path.Combine(Environment.SystemDirectory, "cmd.exe"),
            $"/d /c \"\"{net}\" stop \"Bonjour Service\" /y & \"{net}\" start \"Bonjour Service\"\"")
        {
            UseShellExecute = true,
            Verb = "runas",
            WindowStyle = ProcessWindowStyle.Hidden,
            WorkingDirectory = Environment.SystemDirectory,
        };
        try
        {
            using Process? process = Process.Start(info);
            if (process == null || !process.WaitForExit(TimeoutMs))
            {
                return BonjourRestartResult.Failed;
            }
            return process.ExitCode == 0 ? BonjourRestartResult.Restarted : BonjourRestartResult.Failed;
        }
        catch (Win32Exception e) when (e.NativeErrorCode == ErrorCancelled)
        {
            return BonjourRestartResult.Declined;
        }
        catch (Exception e) when (e is Win32Exception or InvalidOperationException)
        {
            return BonjourRestartResult.Failed;
        }
    }
}

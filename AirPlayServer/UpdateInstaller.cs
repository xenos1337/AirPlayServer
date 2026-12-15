using System;
using System.Diagnostics;
using System.IO;
using System.Security;
using System.Security.Cryptography;
using System.Security.Principal;
using System.Threading;
using System.Threading.Tasks;
using Microsoft.Win32;

namespace AirPlayServer;

// A copy of the managed app runs from the download directory, without loading
// AirPlayCore or claiming the receiver mutex. Only an explicit update exit code
// lets it touch the installation. Closing the app normally cancels the update.
internal sealed class UpdateInstaller : IDisposable
{
    internal enum Restart { Normal = 0x4150, Minimized, Maximized, Tray }

    internal static readonly string[] HostFiles =
        ["AirPlayServer.exe", "AirPlayServer.dll", "AirPlayServer.deps.json", "AirPlayServer.runtimeconfig.json"];
    private const string UninstallKey =
        @"HKEY_LOCAL_MACHINE\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\{0EEFE65C-D34E-468F-B0B0-3D05190DB85B}_is1";
    private const string Setup = "AirPlayServer-Setup-x64.exe";
    private const string Portable = "AirPlayServer-Portable-x64.zip";
    private const string Ready = "ready";
    private readonly string directory = Directory.CreateDirectory(WorkDirectory(Guid.NewGuid())).FullName;
    private Process? helper;
    private bool committed;

    private static string WorkDirectory(Guid id) => Path.Combine(Path.GetTempPath(), $"AirPlayServer-{id:N}");

    private static bool IsInstalled(string folder)
    {
        return Registry.GetValue(UninstallKey, "InstallLocation", null) is string location &&
            string.Equals(Path.TrimEndingDirectorySeparator(location), Path.TrimEndingDirectorySeparator(folder),
                StringComparison.OrdinalIgnoreCase);
    }

    public static bool NeedsApproval()
    {
        try
        {
            if (!IsInstalled(AppContext.BaseDirectory))
            {
                return false;
            }
            using WindowsIdentity identity = WindowsIdentity.GetCurrent();
            return !new WindowsPrincipal(identity).IsInRole(WindowsBuiltInRole.Administrator);
        }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException or SecurityException)
        {
            App.LogError("update", e);
            return true;
        }
    }

    public async Task PrepareAsync(UpdateInfo update, CancellationToken cancellation)
    {
        string package = IsInstalled(AppContext.BaseDirectory) ? Setup : Portable;
        string hash = await UpdateChecker.DownloadAsync(update, Path.Combine(directory, package), cancellation);
        cancellation.ThrowIfCancellationRequested();
        File.WriteAllText(Path.Combine(directory, "notes.txt"), update.Notes);
        foreach (string file in HostFiles)
        {
            File.Copy(Path.Combine(AppContext.BaseDirectory, file), Path.Combine(directory, file));
        }

        helper = Process.Start(new ProcessStartInfo(Path.Combine(directory, "AirPlayServer.exe"))
        {
            WorkingDirectory = directory,
            ArgumentList = { "--apply-update", Environment.ProcessId.ToString(), update.Version.ToString(), hash },
            RedirectStandardInput = true,
            RedirectStandardOutput = true,
            CreateNoWindow = true,
        }) ?? throw new IOException("Could not start the updater.");
        if (await helper.StandardOutput.ReadLineAsync().WaitAsync(TimeSpan.FromMinutes(2), cancellation) != Ready)
        {
            throw new InvalidDataException("Could not verify or prepare the update.");
        }
    }

    public bool TryCommit(uint idleMs)
    {
        if (helper == null || helper.HasExited)
        {
            throw new IOException("The updater stopped unexpectedly.");
        }
        committed = Native.UpdateIfIdle(idleMs, beginShutdown: 1) != 0;
        return committed;
    }

    public void Dispose()
    {
        if (!committed)
        {
            if (helper != null)
            {
                try
                {
                    helper.StandardInput.WriteLine("cancel");
                }
                catch (IOException)
                {
                    // The helper has already exited.
                }
                // On Quit the dispatcher won't run a delayed cleanup after the files unlock.
                helper.WaitForExit(1000);
            }
            _ = CleanupAsync(directory);
        }
        helper?.Dispose();
    }

    // Keep the notes for a retry even if the restarted copy is now offline.
    public static UpdateInfo? Finish(string[] args)
    {
        if (args is not ["--after-update", var token, var target, ..] || !Guid.TryParseExact(token, "N", out Guid id) ||
            !Version.TryParse(target, out Version? version) || version.Build < 0 || version.Revision >= 0)
        {
            return null;
        }
        string directory = WorkDirectory(id);
        string notes = "";
        try
        {
            // The receiver and window are ready. The portable helper can discard its backups.
            if (Console.IsOutputRedirected)
            {
                Console.WriteLine(Ready);
            }
            notes = File.ReadAllText(Path.Combine(directory, "notes.txt"));
        }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException)
        {
            App.LogError("update", e);
        }
        _ = CleanupAsync(directory);
        return new UpdateInfo(version, notes);
    }

    // The restarted app removes the temporary copy once its process has exited.
    private static async Task CleanupAsync(string directory)
    {
        for (int i = 0; i < 10 && !DeleteDirectory(directory); i++)
        {
            await Task.Delay(500);
        }
    }

    internal static bool DeleteDirectory(string directory)
    {
        try
        {
            Directory.Delete(directory, recursive: true);
            return true;
        }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException)
        {
            return !Directory.Exists(directory);
        }
    }

    // The destination is the running parent's own folder, never a command-line path.
    public static void RunHelper(string[] args)
    {
        if (args is not ["--apply-update", var pid, var target, var hash] || !Console.IsInputRedirected ||
            !Console.IsOutputRedirected || !int.TryParse(pid, out int id) ||
            !Version.TryParse(target, out Version? version) || version.Build < 0 ||
            version.Revision >= 0 || version <= UpdateChecker.CurrentVersion)
        {
            return;
        }
        string name = new DirectoryInfo(AppContext.BaseDirectory).Name;
        if (!name.StartsWith("AirPlayServer-", StringComparison.Ordinal) ||
            !Guid.TryParseExact(name.AsSpan("AirPlayServer-".Length), "N", out Guid token) ||
            !string.Equals(WorkDirectory(token), Path.TrimEndingDirectorySeparator(AppContext.BaseDirectory),
                StringComparison.OrdinalIgnoreCase))
        {
            return;
        }
        using Process parent = Process.GetProcessById(id);
        _ = parent.SafeHandle; // Keep the exit code available after the receiver process is gone.
        string program = parent.MainModule!.FileName;
        if (!string.Equals(Path.GetFileName(program), "AirPlayServer.exe", StringComparison.OrdinalIgnoreCase))
        {
            return;
        }
        string folder = Path.GetDirectoryName(program)!;
        bool installed = IsInstalled(folder);
        string path = Path.Combine(AppContext.BaseDirectory, installed ? Setup : Portable);
        using FileStream package = File.OpenRead(path);
        Verify(package, hash);
        using PortableUpdate? portable = installed ? null : new PortableUpdate(folder);
        portable?.Prepare(package, version);

        Console.WriteLine(Ready);
        if (Console.ReadLine() != null || !parent.WaitForExit(30000) ||
            !Enum.IsDefined((Restart)parent.ExitCode))
        {
            return;
        }

        ProcessStartInfo start = new(program) { WorkingDirectory = folder };
        start.ArgumentList.Add("--after-update");
        start.ArgumentList.Add(token.ToString("N"));
        start.ArgumentList.Add(target);
        switch ((Restart)parent.ExitCode)
        {
            case Restart.Minimized: start.ArgumentList.Add("--minimized"); break;
            case Restart.Maximized: start.ArgumentList.Add("--maximized"); break;
            case Restart.Tray: start.ArgumentList.Add("--tray"); break;
        }
        try
        {
            if (portable != null)
            {
                portable.Install(() => StartPortable(start));
                return;
            }
            using Process setup = Process.Start(SetupCommand(path, folder))!;
            setup.WaitForExit();
            if (setup.ExitCode != 0)
            {
                throw new IOException($"Setup returned {setup.ExitCode}.");
            }
        }
        catch (Exception)
        {
            // A declined UAC prompt or a failed replacement restarts the old copy.
            start.RedirectStandardOutput = false;
            start.ArgumentList.Add("--update-failed");
        }
        Process.Start(start)!.Dispose();
    }

    private static void StartPortable(ProcessStartInfo start)
    {
        start.RedirectStandardOutput = true;
        using Process app = Process.Start(start)!;
        // A slow startup or a dialog is not a successful launch. Keep the originals
        // until the new receiver confirms startup or exits.
        try
        {
            while (app.StandardOutput.ReadLine() is string line)
            {
                if (line == Ready)
                {
                    return;
                }
            }
        }
        catch (IOException)
        {
        }
        app.WaitForExit();
        if (app.ExitCode != 0)
        {
            throw new IOException("The new receiver could not start.");
        }
    }

    internal static void Verify(Stream package, string hash)
    {
        if (!SHA256.HashData(package).AsSpan().SequenceEqual(Convert.FromHexString(hash)))
        {
            throw new InvalidDataException("The update checksum did not match.");
        }
        package.Position = 0;
    }

    internal static ProcessStartInfo SetupCommand(string path, string folder) => new(path)
    {
        WorkingDirectory = Path.GetDirectoryName(path)!,
        UseShellExecute = true,
        Verb = "runas",
        ArgumentList =
        {
            "/SP-", "/VERYSILENT", "/SUPPRESSMSGBOXES", "/NORESTART", "/NOCLOSEAPPLICATIONS",
            "/NORESTARTAPPLICATIONS", $"/DIR={folder}",
        },
    };
}

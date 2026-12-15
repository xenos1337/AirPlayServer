using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.IO.Compression;
using System.Linq;
using System.Reflection;

namespace AirPlayServer;

// Stage beside the running files so replacement and rollback are same-volume moves.
// Only files shipped in the archive are touched. A portable folder can contain user data.
internal sealed class PortableUpdate(string destination) : IDisposable
{
    private readonly string work = Path.Combine(destination, $".airplay-update-{Guid.NewGuid():N}");
    private string Staged => Path.Combine(work, "new");
    private bool keepBackups;

    public void Prepare(Stream package, Version expected)
    {
        using ZipArchive archive = new(package, ZipArchiveMode.Read, leaveOpen: true);
        if (archive.Entries.Any(entry => entry.FullName.Contains(':')) ||
            archive.Entries.Sum(entry => entry.Length) > 512L * 1024 * 1024)
        {
            throw new InvalidDataException("Unexpected portable archive contents.");
        }
        archive.ExtractToDirectory(Staged);
        foreach (string name in UpdateInstaller.HostFiles.Concat(["AirPlayCore.dll", "airplay2dll.dll", "dnssd.dll"]))
        {
            if (!File.Exists(Path.Combine(Staged, name)))
            {
                throw new InvalidDataException("The portable update is incomplete.");
            }
        }
        AssemblyName assembly = AssemblyName.GetAssemblyName(Path.Combine(Staged, "AirPlayServer.dll"));
        string? executable = FileVersionInfo.GetVersionInfo(Path.Combine(Staged, "AirPlayServer.exe")).FileVersion;
        if (assembly.Name != "AirPlayServer" || assembly.Version?.ToString(3) != expected.ToString() ||
            executable != assembly.Version.ToString())
        {
            throw new InvalidDataException("The portable update has the wrong version.");
        }
    }

    public void Install(Action restart)
    {
        Stack<(string Target, string? Backup)> replaced = new();
        try
        {
            foreach (string file in Directory.EnumerateFiles(Staged, "*", SearchOption.AllDirectories))
            {
                string relative = Path.GetRelativePath(Staged, file);
                string target = Path.Combine(destination, relative);
                string directory = Path.GetDirectoryName(target)!;
                // Never follow a junction in an existing licenses subfolder.
                for (string parent = directory; parent != destination; parent = Path.GetDirectoryName(parent)!)
                {
                    if (Directory.Exists(parent) && File.GetAttributes(parent).HasFlag(FileAttributes.ReparsePoint))
                    {
                        throw new IOException("An update folder is a link.");
                    }
                }
                Directory.CreateDirectory(directory);
                string? backup = null;
                if (File.Exists(target))
                {
                    backup = Path.Combine(work, "old", relative);
                    Directory.CreateDirectory(Path.GetDirectoryName(backup)!);
                    File.Move(target, backup);
                    replaced.Push((target, backup));
                }
                File.Move(file, target);
                if (backup == null)
                {
                    replaced.Push((target, null));
                }
            }
            restart();
        }
        catch
        {
            foreach ((string target, string? backup) in replaced)
            {
                try
                {
                    if (backup == null)
                    {
                        File.Delete(target);
                    }
                    else
                    {
                        File.Move(backup, target, overwrite: true);
                    }
                }
                catch (Exception e) when (e is IOException or UnauthorizedAccessException)
                {
                    // Preserve any originals that could not be put back.
                    keepBackups = true;
                }
            }
            throw;
        }
    }

    public void Dispose()
    {
        if (!keepBackups)
        {
            UpdateInstaller.DeleteDirectory(work);
        }
    }
}

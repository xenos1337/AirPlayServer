using System;
using System.IO;
using System.Net.Http;
using System.Reflection;
using System.Runtime.InteropServices;
using System.Text.Json;
using System.Threading;
using System.Threading.Tasks;

namespace AirPlayServer;

internal sealed record UpdateInfo(Version Version, string Notes)
{
    public string Tag => $"v{Version}";
    public string PageUrl => $"{UpdateChecker.Releases}/tag/{Tag}";
}

internal static class UpdateChecker
{
    private const string Repository = "xenos1337/AirPlayServer";
    private const string LatestReleaseUrl = "https://api.github.com/repos/" + Repository + "/releases/latest";
    internal const string Releases = "https://github.com/" + Repository + "/releases";
    private static readonly HttpClient Client = new() { MaxResponseContentBufferSize = 1024 * 1024 };

    // CI only publishes x64 packages. Local builds stay at 0.0.0.
    public static Version CurrentVersion { get; } = new(
        Assembly.GetExecutingAssembly().GetName().Version!.ToString(3));

    public static bool IsReleaseBuild => CurrentVersion > new Version(0, 0, 0) &&
        RuntimeInformation.ProcessArchitecture == Architecture.X64;

    static UpdateChecker()
    {
        Client.DefaultRequestHeaders.UserAgent.ParseAdd($"AirPlayServer/{CurrentVersion}");
    }

    public static async Task<UpdateInfo?> CheckAsync(CancellationToken cancellation)
    {
        using var timeout = CancellationTokenSource.CreateLinkedTokenSource(cancellation);
        timeout.CancelAfter(TimeSpan.FromSeconds(15));
        return ParseRelease(await Client.GetStringAsync(LatestReleaseUrl, timeout.Token));
    }

    // Only the vX.Y.Z tags stamped by the release workflow can name a download.
    // Never use a URL or a file name supplied by the release body.
    internal static UpdateInfo? ParseRelease(string json)
    {
        using JsonDocument document = JsonDocument.Parse(json);
        JsonElement release = document.RootElement;
        string tag = release.GetProperty("tag_name").GetString() ?? "";
        if (release.GetProperty("draft").GetBoolean() || release.GetProperty("prerelease").GetBoolean() ||
            tag.Length == 0 || !Version.TryParse(tag.AsSpan(1), out Version? version) || version.Build < 0 ||
            version.Revision >= 0 || tag != $"v{version}" ||
            release.GetProperty("html_url").GetString() != $"{Releases}/tag/{tag}")
        {
            throw new InvalidDataException("Unexpected release on GitHub.");
        }
        if (version <= CurrentVersion)
        {
            return null;
        }
        string notes = release.TryGetProperty("body", out JsonElement body) ? body.GetString()?.Trim() ?? "" : "";
        // The workflow puts the setup instructions and license links before GitHub's changelog.
        const string changes = "## What's Changed";
        int heading = notes.IndexOf(changes, StringComparison.Ordinal);
        if (heading >= 0 && (heading == 0 || notes.StartsWith("**Installer:**", StringComparison.Ordinal)))
        {
            notes = notes[(heading + changes.Length)..].Trim();
            int link = notes.IndexOf("**Full Changelog**:", StringComparison.Ordinal);
            if (link > 0)
            {
                notes = notes[..link].TrimEnd();
            }
            notes = notes.Replace(" in https://github.com/" + Repository + "/pull/", " #")
                .ReplaceLineEndings("\n").Replace("\n* ", "\n\n• ");
            if (notes.StartsWith("* ", StringComparison.Ordinal))
            {
                notes = "• " + notes[2..];
            }
        }
        return new UpdateInfo(version, notes);
    }

    public static async Task<string> DownloadAsync(UpdateInfo update, string path, CancellationToken cancellation)
    {
        using var timeout = CancellationTokenSource.CreateLinkedTokenSource(cancellation);
        timeout.CancelAfter(TimeSpan.FromMinutes(10));
        string name = Path.GetFileName(path);
        string url = $"{Releases}/download/{update.Tag}/";
        string checksum = await Client.GetStringAsync(url + Path.ChangeExtension(name, ".sha256"), timeout.Token);
        string hash = ParseChecksum(checksum, name);

        using Stream source = await Client.GetStreamAsync(url + name, timeout.Token);
        await using FileStream file = new(path, FileMode.CreateNew, FileAccess.Write, FileShare.None,
            81920, FileOptions.Asynchronous);
        await source.CopyToAsync(file, timeout.Token);
        // The helper verifies the hash on the same open file it installs.
        return hash;
    }

    internal static string ParseChecksum(string checksum, string name)
    {
        string line = checksum.TrimEnd('\r', '\n');
        if (line.Length != 66 + name.Length || !line.EndsWith("  " + name, StringComparison.Ordinal) ||
            line.AsSpan(0, 64).ContainsAnyExcept("0123456789abcdefABCDEF"))
        {
            throw new InvalidDataException("The release checksum is missing or invalid.");
        }
        return line[..64];
    }
}

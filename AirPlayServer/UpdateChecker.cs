using System;
using System.Collections.Generic;
using System.Net.Http;
using System.Net.Http.Headers;
using System.Reflection;
using System.Text.Json;
using System.Threading.Tasks;

namespace AirPlayServer;

internal sealed record UpdateInfo(Version Version, string Tag, string PageUrl);

// Reached is false when GitHub could not be asked. Update is the newer
// release, if there is one.
internal readonly record struct UpdateCheck(bool Reached, UpdateInfo? Update);

// Asks GitHub for the newest published release. Drafts and pre-releases are
// excluded by the "latest" endpoint.
internal static class UpdateChecker
{
    private const string Repository = "xenos1337/AirPlayServer";
    private const string LatestReleaseUrl = "https://api.github.com/repos/" + Repository + "/releases/latest";
    private const string ReleasePagePath = "/" + Repository + "/releases/tag/";

    // Release builds are stamped with the tag's version by CI. Local builds
    // stay at 0.0.0 and are never offered an update.
    public static Version CurrentVersion { get; } = Trim(Assembly.GetEntryAssembly()?.GetName().Version);

    public static bool IsReleaseBuild => CurrentVersion > new Version(0, 0, 0);

    // Update checks are never worth an error message; a check that did not
    // get through is reported so that it can be repeated sooner.
    public static async Task<UpdateCheck> CheckAsync()
    {
        try
        {
            using HttpClient client = new() { Timeout = TimeSpan.FromSeconds(15) };
            client.DefaultRequestHeaders.UserAgent.Add(
                new ProductInfoHeaderValue("AirPlayServer", CurrentVersion.ToString()));
            client.DefaultRequestHeaders.Accept.Add(new MediaTypeWithQualityHeaderValue("application/vnd.github+json"));

            using JsonDocument release = JsonDocument.Parse(await client.GetStringAsync(LatestReleaseUrl));
            string tag = release.RootElement.GetProperty("tag_name").GetString() ?? "";
            string page = release.RootElement.GetProperty("html_url").GetString() ?? "";
            if (!Version.TryParse(tag.TrimStart('v', 'V'), out Version? latest) ||
                !TryGetReleasePage(page, out string pageUrl))
            {
                return new UpdateCheck(true, null);
            }
            latest = Trim(latest);
            return new UpdateCheck(true, latest > CurrentVersion ? new UpdateInfo(latest, tag, pageUrl) : null);
        }
        catch (Exception e) when (e is HttpRequestException or TaskCanceledException or JsonException
            or InvalidOperationException or KeyNotFoundException)
        {
            return new UpdateCheck(false, null);
        }
    }

    // The page is opened in the browser later, so it has to be a release page
    // of this repository on github.com and nothing else.
    private static bool TryGetReleasePage(string page, out string pageUrl)
    {
        pageUrl = "";
        if (!Uri.TryCreate(page, UriKind.Absolute, out Uri? uri) || uri.Scheme != Uri.UriSchemeHttps ||
            !uri.IsDefaultPort || uri.UserInfo.Length > 0 || uri.Query.Length > 0 || uri.Fragment.Length > 0 ||
            !string.Equals(uri.Host, "github.com", StringComparison.OrdinalIgnoreCase) ||
            !uri.AbsolutePath.StartsWith(ReleasePagePath, StringComparison.OrdinalIgnoreCase))
        {
            return false;
        }
        string tag = uri.AbsolutePath[ReleasePagePath.Length..];
        if (tag.Length == 0)
        {
            return false;
        }
        foreach (char c in tag)
        {
            if (!char.IsAsciiLetterOrDigit(c) && c is not ('.' or '-' or '_' or '+'))
            {
                return false;
            }
        }
        pageUrl = uri.AbsoluteUri;
        return true;
    }

    // Compares major.minor.patch only; assembly versions carry a fourth part.
    private static Version Trim(Version? version)
    {
        return version == null ? new Version(0, 0, 0)
            : new Version(version.Major, version.Minor, Math.Max(version.Build, 0));
    }
}

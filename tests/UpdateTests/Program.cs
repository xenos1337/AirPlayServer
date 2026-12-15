using System.Diagnostics;
using System.IO.Compression;
using System.Security.Cryptography;
using System.Text.Json;
using AirPlayServer;

if (args is ["--receiver"])
{
    return int.TryParse(Console.ReadLine(), out int code) ? code : 0;
}
if (args is ["--after-update", ..])
{
    if (File.Exists(Path.Combine(AppContext.BaseDirectory, "fail-start")))
    {
        Console.WriteLine("Receiver starting");
        return 1;
    }
    string marker = Path.Combine(AppContext.BaseDirectory, "restarted.txt");
    File.WriteAllLines(marker + ".tmp", args);
    File.Move(marker + ".tmp", marker);
    if (Console.IsOutputRedirected)
    {
        Console.WriteLine("ready");
    }
    return 0;
}

static void Check(bool condition, string message)
{
    if (!condition)
    {
        throw new Exception(message);
    }
}

static void Reject(Action parse)
{
    try { parse(); }
    catch (InvalidDataException) { return; }
    throw new Exception("Invalid release data was accepted.");
}

static UpdateInfo? Release(string tag, bool prerelease = false, string? page = null, string body = "Test notes") =>
    UpdateChecker.ParseRelease(JsonSerializer.Serialize(new
    {
        tag_name = tag, draft = false, prerelease, body,
        html_url = page ?? $"https://github.com/xenos1337/AirPlayServer/releases/tag/{tag}",
    }));

Check(Release("v60000.0.1") is { Tag: "v60000.0.1", Notes: "Test notes" }, "Missing update.");
Check(UpdateChecker.ParseRelease("""
    {"tag_name":"v60000.0.1","draft":false,"prerelease":false,
     "html_url":"https://github.com/xenos1337/AirPlayServer/releases/tag/v60000.0.1"}
    """) is { Notes: "" }, "A release without notes should still be installable.");
const string generated = "**Installer:** details\n## What's Changed\r\n" +
    "* Fix audio in https://github.com/xenos1337/AirPlayServer/pull/42\n**Full Changelog**: url";
Check(Release("v60000.0.1", body: generated)?.Notes == "• Fix audio #42", "Changelog hidden by setup instructions.");
Check(Release("v60000.0.0") == null && Release("v1.0.0") == null, "Offered a downgrade.");
Reject(() => Release("v60000.0.1", prerelease: true));
Reject(() => Release("v60000.0.1", page: "https://example.org/releases/tag/v60000.0.1"));
Reject(() => Release("v60000.0.1/../other"));
Reject(() => Release("v60000.0.1.1"));
const string archive = "AirPlayServer-Portable-x64.zip";
string digest = new('a', 64);
Check(UpdateChecker.ParseChecksum($"{digest}  {archive}", archive) == digest, "Checksum rejected.");
Reject(() => UpdateChecker.ParseChecksum($"{digest}  Other.zip", archive));
Reject(() => UpdateChecker.ParseChecksum($"{digest[..63]}x  {archive}", archive));

string build = Path.GetFullPath(args.Single());
string[] host = ["AirPlayServer.exe", "AirPlayServer.dll", "AirPlayServer.runtimeconfig.json", "AirPlayServer.deps.json"];
string[] scenarios = ["bad hash", "wrong version", "invalid path", "cancel", "ordinary quit",
    "locked file", "failed start", "success"];
foreach (string scenario in scenarios)
{
    string root = Directory.CreateTempSubdirectory("AirPlay test & ").FullName;
    string receiver = Path.Combine(root, "portable");
    string helper = Path.Combine(root, $"AirPlayServer-{Guid.NewGuid():N}");
    Directory.CreateDirectory(receiver);
    Directory.CreateDirectory(helper);
    try
    {
        foreach (string file in host)
        {
            File.Copy(Path.Combine(build, file), Path.Combine(helper, file));
            File.Copy(Path.Combine(AppContext.BaseDirectory, file), Path.Combine(receiver, file));
        }
        string data = Path.Combine(receiver, "airplay_settings.ini");
        string first = Path.Combine(receiver, "a.dll");
        string last = Path.Combine(receiver, "z.dll");
        File.WriteAllText(data, "user settings");
        File.WriteAllText(first, "old");
        File.WriteAllText(last, "old");

        string package = Path.Combine(helper, archive);
        using (ZipArchive zip = ZipFile.Open(package, ZipArchiveMode.Create))
        {
            foreach (string file in host)
            {
                zip.CreateEntryFromFile(Path.Combine(receiver, file), file);
            }
            if (scenario == "failed start")
            {
                zip.CreateEntry("fail-start");
            }
            if (scenario == "invalid path")
            {
                zip.CreateEntry("../../unexpected.txt");
            }
            foreach (string file in new[] { "a.dll", "AirPlayCore.dll", "airplay2dll.dll", "dnssd.dll", "licenses/test.txt", "z.dll" })
            {
                using StreamWriter writer = new(zip.CreateEntry(file).Open());
                writer.Write("new");
            }
        }

        ProcessStartInfo Start(string folder) => new(Path.Combine(folder, host[0]))
        {
            WorkingDirectory = folder,
            RedirectStandardInput = true,
            RedirectStandardOutput = true,
            CreateNoWindow = true,
            Environment = { ["TMP"] = root, ["TEMP"] = root },
        };
        var app = Start(receiver);
        app.ArgumentList.Add("--receiver");
        using Process parent = Process.Start(app)!;
        using var input = parent.StandardInput;
        string hash = scenario == "bad hash" ? digest : Convert.ToHexString(SHA256.HashData(File.ReadAllBytes(package)));
        var apply = Start(helper);
        string version = scenario == "wrong version" ? "60000.0.1" : "60000.0.0";
        foreach (string arg in new[] { "--apply-update", parent.Id.ToString(), version, hash })
        {
            apply.ArgumentList.Add(arg);
        }
        using Process updater = Process.Start(apply)!;
        using var signal = updater.StandardInput;
        string? status = await updater.StandardOutput.ReadLineAsync().WaitAsync(TimeSpan.FromSeconds(15));
        bool rejected = scenario is "bad hash" or "wrong version" or "invalid path";
        Check(rejected ? status == null : status == "ready", $"{scenario} readiness: {status}");
        Check(!File.Exists(Path.Combine(receiver, "unexpected.txt")), "Extracted outside the staging folder.");
        Check(File.ReadAllText(first) == "old", "Replaced files before the receiver quit.");

        using FileStream? locked = scenario == "locked file" ? File.OpenRead(last) : null;
        if (scenario == "cancel")
        {
            signal.WriteLine("cancel");
            Check(updater.WaitForExit(5000) && !parent.HasExited, "Could not cancel while still running.");
        }
        input.WriteLine(scenario == "ordinary quit" ? 0 : 0x4153); // Tray restart
        Check(parent.WaitForExit(5000), "Receiver did not exit.");
        signal.Close();
        Check(updater.WaitForExit(10000), "Helper did not exit.");
        Check(File.ReadAllText(data) == "user settings", "User settings changed.");
        Check(File.ReadAllText(first) == (scenario == "success" ? "new" : "old"), $"{scenario} replacement failed.");
        Check(File.Exists(Path.Combine(receiver, "licenses", "test.txt")) == (scenario == "success"),
            "Nested files were not installed or rolled back.");
        string marker = Path.Combine(receiver, "restarted.txt");
        if (scenario is "success" or "locked file" or "failed start")
        {
            Check(SpinWait.SpinUntil(() => File.Exists(marker), 5000), $"{scenario} missing restart.");
            string[] flags = File.ReadAllLines(marker);
            Check(flags.Contains("--tray") && flags.Contains("--update-failed") == (scenario != "success"),
                "Incorrect restart flags.");
        }
        else
        {
            Check(!File.Exists(marker), "Unexpected restart.");
        }
        Check(!Directory.EnumerateDirectories(receiver, ".airplay-update-*").Any(), "Staging directory left behind.");
        Console.WriteLine($"Passed {scenario}");
    }
    finally
    {
        // The relaunched receiver can still have its executable mapped.
        Check(SpinWait.SpinUntil(() =>
        {
            try { Directory.Delete(root, recursive: true); return true; }
            catch (Exception e) when (e is IOException or UnauthorizedAccessException) { return false; }
        }, 5000), $"Could not remove {root}.");
    }
}
return 0;

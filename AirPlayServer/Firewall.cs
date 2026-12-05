using System;
using System.ComponentModel;
using System.Diagnostics;
using System.IO;

namespace AirPlayServer;

internal enum FirewallStatus
{
    // Not checked yet, or the firewall could not be read. No warning is shown.
    Unknown,
    Allowed,
    // Nothing lets this exe in on the connected private or domain network;
    // an allow rule fixes that.
    Blocked,
    // A rule blocks this exe there, and block rules win over allow rules.
    BlockedByRule,
    PublicNetwork,
}

internal enum FirewallChange
{
    Added,
    Declined,
    Failed,
}

// Windows Firewall blocks the receiver's ports unless an inbound rule allows
// this exe. Dismissing Windows' first-run prompt leaves a block rule behind and
// the prompt never returns, so devices see the receiver but cannot connect.
internal static class Firewall
{
    private const int ProfileDomain = 1;
    private const int ProfilePrivate = 2;
    private const int ProfilePublic = 4;
    private const int DirectionInbound = 1;
    private const int ActionBlock = 0;
    private const string RuleName = "AirPlay Server";
    private const int ErrorCancelled = 1223;
    private const int TimeoutMs = 30000;

    // Windows Defender Firewall with Advanced Security, where a rule that
    // blocks this exe can be found and removed.
    public static string RulesConsole => Path.Combine(Environment.SystemDirectory, "wf.msc");

    // Reading the rules does not need administrator rights, but it takes a
    // moment; call it off the UI thread.
    public static FirewallStatus Check(string program)
    {
        try
        {
            Type? policyType = Type.GetTypeFromProgID("HNetCfg.FwPolicy2");
            if (policyType == null)
            {
                return FirewallStatus.Unknown;
            }
            dynamic policy = Activator.CreateInstance(policyType)!;
            int activeProfiles = policy.CurrentProfileTypes;

            // The profiles on which a rule for this exe allows or blocks it.
            int allowed = 0;
            int blocked = 0;
            foreach (dynamic rule in policy.Rules)
            {
                if (rule.Direction != DirectionInbound || !rule.Enabled ||
                    !IsProgram((string?)rule.ApplicationName, program))
                {
                    continue;
                }
                if (rule.Action == ActionBlock)
                {
                    blocked |= (int)rule.Profiles;
                }
                else
                {
                    allowed |= (int)rule.Profiles;
                }
            }

            // Every connected network has one profile, and devices on it can
            // connect if that profile lets them in. Several can be active at
            // once, so a rule for one of them says nothing about the others.
            bool ruleMissing = false;
            bool ruleBlocks = false;
            bool anyProfile = false;
            foreach (int profile in new[] { ProfileDomain, ProfilePrivate, ProfilePublic })
            {
                if ((activeProfiles & profile) == 0)
                {
                    continue;
                }
                anyProfile = true;
                bool firewallOn = policy.FirewallEnabled[profile];
                bool blockedHere = (blocked & profile) != 0;
                bool allowedHere = (allowed & profile) != 0 || policy.DefaultInboundAction[profile] != ActionBlock;
                if (!firewallOn || (allowedHere && !blockedHere))
                {
                    return FirewallStatus.Allowed;
                }
                // The rule AllowProgram adds covers private and domain networks.
                if (profile != ProfilePublic)
                {
                    ruleBlocks |= blockedHere;
                    ruleMissing |= !blockedHere;
                }
            }
            return !anyProfile ? FirewallStatus.Unknown
                : ruleMissing ? FirewallStatus.Blocked
                : ruleBlocks ? FirewallStatus.BlockedByRule
                : FirewallStatus.PublicNetwork;
        }
        catch (Exception)
        {
            // The firewall is read through late-bound COM, which fails in many
            // ways. None of them is worth more than not showing a warning.
            return FirewallStatus.Unknown;
        }
    }

    // Adds a rule that allows this exe on private and domain networks. Rules
    // that already exist are left alone. Needs administrator rights, so
    // Windows shows a UAC prompt. Blocks until netsh is done, for half a
    // minute at most; call it off the UI thread.
    public static FirewallChange AllowProgram(string program)
    {
        // netsh is started directly and by its full path, so no command
        // interpreter gets to expand anything in the path of this exe.
        ProcessStartInfo info = new(Path.Combine(Environment.SystemDirectory, "netsh.exe"))
        {
            ArgumentList =
            {
                "advfirewall", "firewall", "add", "rule", $"name={RuleName}", "dir=in", "action=allow",
                $"program={program}", "enable=yes", "profile=private,domain",
            },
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
                return FirewallChange.Failed;
            }
            return process.ExitCode == 0 ? FirewallChange.Added : FirewallChange.Failed;
        }
        catch (Win32Exception e) when (e.NativeErrorCode == ErrorCancelled)
        {
            return FirewallChange.Declined;
        }
        catch (Exception e) when (e is Win32Exception or InvalidOperationException)
        {
            return FirewallChange.Failed;
        }
    }

    // Rules made in the Windows Firewall console store paths with environment
    // variables in them.
    private static bool IsProgram(string? ruleProgram, string program)
    {
        return ruleProgram != null && string.Equals(Environment.ExpandEnvironmentVariables(ruleProgram), program,
            StringComparison.OrdinalIgnoreCase);
    }
}

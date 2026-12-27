// SPDX-License-Identifier: LGPL-3.0-or-later
using System.Text;
using System.Text.Json;
using System.Text.RegularExpressions;

namespace Satellite.HmHelper.Core;

public sealed record DriverInstallResult(
    bool Ok,
    string Outcome,
    string PreviousVersion,
    string InstalledVersion,
    string BundledVersion,
    bool InstalledBesideRunning,
    bool RestartRequired,
    string ErrorCode,
    string Error);

// Pure DriverStore hidmaestro.inf DriverVer parsing, version comparison, and
// structured JSON formatting for `install-driver --result-file <path>`.
public static partial class DriverInstallReport
{
    public const string InfFileName = "hidmaestro.inf";

    [GeneratedRegex(@"^[ \t]*DriverVer[ \t]*=[ \t]*[0-9/]+[ \t]*,[ \t]*(?<ver>[0-9]+(?:\.[0-9]+)*)",
                    RegexOptions.Multiline | RegexOptions.IgnoreCase | RegexOptions.CultureInvariant)]
    private static partial Regex DriverVerLine();

    public static string? ParseDriverVer(string infText)
    {
        Match match = DriverVerLine().Match(infText);
        return match.Success ? match.Groups["ver"].Value : null;
    }

    public static IReadOnlyList<string> ReadStoreVersions(string fileRepositoryDir)
    {
        var versions = new List<string>();
        if (string.IsNullOrEmpty(fileRepositoryDir) || !Directory.Exists(fileRepositoryDir))
            return versions;
        try
        {
            foreach (string dir in Directory.EnumerateDirectories(fileRepositoryDir, InfFileName + "_*"))
            {
                string infPath = Path.Combine(dir, InfFileName);
                if (!File.Exists(infPath)) continue;
                try
                {
                    if (ParseDriverVer(File.ReadAllText(infPath)) is string version)
                        versions.Add(version);
                }
                catch (IOException) { }
                catch (UnauthorizedAccessException) { }
            }
        }
        catch (IOException) { }
        catch (UnauthorizedAccessException) { }
        return versions;
    }

    public static bool TryNormalizeVersion(string? text, out Version normalized)
    {
        if (!string.IsNullOrWhiteSpace(text) && Version.TryParse(text.Trim(), out Version? parsed))
        {
            normalized = new Version(
                parsed.Major,
                parsed.Minor,
                Math.Max(0, parsed.Build),
                Math.Max(0, parsed.Revision));
            return true;
        }
        normalized = new Version(0, 0, 0, 0);
        return false;
    }

    public static string MaxVersion(IEnumerable<string> versions)
    {
        string bestText = "";
        Version? best = null;
        foreach (string candidate in versions)
        {
            if (!TryNormalizeVersion(candidate, out Version parsed)) continue;
            if (best == null || parsed.CompareTo(best) > 0)
            {
                best = parsed;
                bestText = candidate;
            }
        }
        return bestText;
    }

    public static bool HasStrictlyOlderVersion(IEnumerable<string> storeVersions, string bundledVersion)
    {
        if (!TryNormalizeVersion(bundledVersion, out Version bundled)) return false;
        foreach (string candidate in storeVersions)
        {
            if (TryNormalizeVersion(candidate, out Version parsed) && parsed.CompareTo(bundled) < 0)
                return true;
        }
        return false;
    }

    public static string FormatJson(DriverInstallResult result)
    {
        using var stream = new MemoryStream();
        using (var w = new Utf8JsonWriter(stream))
        {
            w.WriteStartObject();
            w.WriteBoolean("ok", result.Ok);
            w.WriteString("outcome", result.Outcome);
            w.WriteString("previousVersion", result.PreviousVersion);
            w.WriteString("installedVersion", result.InstalledVersion);
            w.WriteString("bundledVersion", result.BundledVersion);
            w.WriteBoolean("installedBesideRunning", result.InstalledBesideRunning);
            w.WriteBoolean("restartRequired", result.RestartRequired);
            w.WriteString("errorCode", result.ErrorCode);
            w.WriteString("error", result.Error);
            w.WriteEndObject();
        }
        return Encoding.UTF8.GetString(stream.ToArray());
    }
}

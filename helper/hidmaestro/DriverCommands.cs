// SPDX-License-Identifier: LGPL-3.0-or-later
using System.Reflection;
using System.Text;
using HIDMaestro;
using Satellite.HmHelper.Core;

namespace Satellite.HmHelper;

internal static class DriverCommands
{
    public const int ExitRemoved = 0;
    public const int ExitFailed = 1;
    public const int ExitBlocked = 2;
    public const int ExitRemovedRestartPending = 3;

    private static readonly UTF8Encoding Utf8NoBom = new(encoderShouldEmitUTF8Identifier: false);

    public static int Install(string? resultFile = null)
    {
        string storeRepo = DriverStoreRepository();
        string previousVersion = DriverInstallReport.MaxVersion(DriverInstallReport.ReadStoreVersions(storeRepo));
        string bundledVersion = SafeBundledVersion();
        try
        {
            using var ctx = new HMContext(HMBackend.Umdf2);
            ctx.InstallDriver();
            IReadOnlyList<string> afterVersions = DriverInstallReport.ReadStoreVersions(storeRepo);
            string installedVersion = DriverInstallReport.MaxVersion(afterVersions);
            bool installedBesideRunning =
                (ctx.LastDriverInstall is HMDriverInstallOutcome.Upgraded or HMDriverInstallOutcome.Installed) &&
                DriverInstallReport.HasStrictlyOlderVersion(afterVersions, bundledVersion);
            WriteResultBestEffort(resultFile, new DriverInstallResult(
                Ok: true,
                Outcome: OutcomeCode(ctx.LastDriverInstall),
                PreviousVersion: previousVersion,
                InstalledVersion: installedVersion,
                BundledVersion: bundledVersion,
                InstalledBesideRunning: installedBesideRunning,
                RestartRequired: false,
                ErrorCode: "",
                Error: ""));
            Console.WriteLine($"HIDMaestro driver: {Describe(ctx.LastDriverInstall)}.");
            return 0;
        }
        catch (Exception ex)
        {
            string installedVersion =
                DriverInstallReport.MaxVersion(DriverInstallReport.ReadStoreVersions(storeRepo));
            WriteResultBestEffort(resultFile, new DriverInstallResult(
                Ok: false,
                Outcome: "",
                PreviousVersion: previousVersion,
                InstalledVersion: installedVersion,
                BundledVersion: bundledVersion,
                InstalledBesideRunning: false,
                RestartRequired: false,
                ErrorCode: ErrorCodeFor(ex),
                Error: ex.Message));
            Console.Error.WriteLine($"satellite-hm-helper: {ex.Message}");
            return ExitFailed;
        }
    }

    public static string OutcomeCode(HMDriverInstallOutcome? outcome) => outcome switch
    {
        HMDriverInstallOutcome.Installed => "installed",
        HMDriverInstallOutcome.Upgraded => "upgraded",
        HMDriverInstallOutcome.AlreadyCurrent => "already_current",
        HMDriverInstallOutcome.KeptNewer => "kept_newer",
        _ => "unknown",
    };

    public static string ErrorCodeFor(Exception ex) => ex switch
    {
        HMDriverSigningException => "SIGNING_BLOCKED",
        UnauthorizedAccessException => "ELEVATION_REQUIRED",
        HMDriverVersionException => "VERSION_INCOMPATIBLE",
        _ => "DEPLOY_FAILED",
    };

    public static string Describe(HMDriverInstallOutcome? outcome) => outcome switch
    {
        HMDriverInstallOutcome.AlreadyCurrent => "already current",
        HMDriverInstallOutcome.Installed => "installed",
        HMDriverInstallOutcome.Upgraded => "upgraded",
        HMDriverInstallOutcome.KeptNewer => "kept, a newer driver is installed",
        _ => "deploy reported no outcome",
    };

    private static string DriverStoreRepository() =>
        Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.System), "DriverStore", "FileRepository");

    private static string SafeBundledVersion()
    {
        try
        {
            return SdkInf.EmbeddedDriverVersion(typeof(HMContext).Assembly);
        }
        catch
        {
            return "";
        }
    }

    private static void WriteResultBestEffort(string? resultFile, DriverInstallResult result)
    {
        if (string.IsNullOrWhiteSpace(resultFile)) return;
        try
        {
            string? dir = Path.GetDirectoryName(resultFile);
            if (!string.IsNullOrEmpty(dir)) Directory.CreateDirectory(dir);
            File.WriteAllText(resultFile, DriverInstallReport.FormatJson(result), Utf8NoBom);
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"satellite-hm-helper: failed to write install result file '{resultFile}': {ex.Message}");
        }
    }

    public static int Remove(bool includeUsbip)
    {
        HMUninstallReport report = HMUninstall.Run(new HMUninstallOptions { IncludeUsbip = includeUsbip });
        foreach (HMRunningProgram program in report.RunningPrograms)
            Console.WriteLine($"running: {program}");
        foreach (HMUninstallEntry entry in report.Entries)
            Console.WriteLine(entry.ToString());
        Console.WriteLine($"HIDMaestro removal: {report.Status}.");
        return ExitCodeFor(report.Status);
    }

    public static int ExitCodeFor(HMUninstallStatus status) => status switch
    {
        HMUninstallStatus.Removed => ExitRemoved,
        HMUninstallStatus.Previewed => ExitRemoved,
        HMUninstallStatus.RemovedRestartPending => ExitRemovedRestartPending,
        HMUninstallStatus.Blocked => ExitBlocked,
        _ => ExitFailed,
    };

    public static int Cleanup()
    {
        HMContext.RemoveAllVirtualControllers(preserveInstall: true);
        Console.WriteLine("HIDMaestro orphan sweep complete.");
        return 0;
    }

    public static int SdkVersion()
    {
        Assembly sdk = typeof(HMContext).Assembly;
        string release = sdk.GetCustomAttribute<AssemblyInformationalVersionAttribute>()?.InformationalVersion
                         ?? sdk.GetName().Version?.ToString()
                         ?? "unknown";
        Console.WriteLine($"sdk {release}");
        Console.WriteLine($"driver {SdkInf.EmbeddedDriverVersion(sdk)}");
        return 0;
    }
}

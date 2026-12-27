// SPDX-License-Identifier: LGPL-3.0-or-later
using System.Text.Json;
using Satellite.HmHelper.Core;
using Xunit;

namespace Satellite.HmHelper.Core.Tests;

public sealed class DriverInstallReportTests
{
    [Fact]
    public void ParseDriverVerExtractsVersionAndSkipsComments()
    {
        const string inf = """
            ; DriverVer = 01/01/2020,1.0.0.0
            [Version]
            Signature="$Windows NT$"
            DriverVer = 04/12/2026,2.4.3.1820 ; release build
            """;
        Assert.Equal("2.4.3.1820", DriverInstallReport.ParseDriverVer(inf));
        Assert.Null(DriverInstallReport.ParseDriverVer("[Version]\nSignature=\"$Windows NT$\"\n"));
    }

    [Fact]
    public void MaxVersionPicksHighestParsedVersion()
    {
        Assert.Equal("", DriverInstallReport.MaxVersion(Array.Empty<string>()));
        Assert.Equal("2.4.3.1820",
                     DriverInstallReport.MaxVersion(new[] { "2.1.0.1716", "2.4.3.1820", "2.3.0.1750", "garbage" }));
        Assert.Equal("2.10.0.1",
                     DriverInstallReport.MaxVersion(new[] { "2.9.9.9999", "2.10.0.1" }));
    }

    [Fact]
    public void HasStrictlyOlderVersionDetectsSideBySideUpgrade()
    {
        Assert.False(DriverInstallReport.HasStrictlyOlderVersion(new[] { "2.4.3.1820" }, "2.4.3.1820"));
        Assert.True(DriverInstallReport.HasStrictlyOlderVersion(new[] { "2.1.0.1716", "2.4.3.1820" }, "2.4.3.1820"));
        Assert.False(DriverInstallReport.HasStrictlyOlderVersion(new[] { "2.5.0.100" }, "2.4.3.1820"));
        Assert.False(DriverInstallReport.HasStrictlyOlderVersion(Array.Empty<string>(), "2.4.3.1820"));
        Assert.False(DriverInstallReport.HasStrictlyOlderVersion(new[] { "2.1.0.1716" }, ""));
    }

    [Fact]
    public void ReadStoreVersionsScansOnlyHidMaestroInfDirectories()
    {
        string root = Path.Combine(Path.GetTempPath(), "satellite-driver-store-test-" + Guid.NewGuid().ToString("N"));
        try
        {
            string oldPkg = Path.Combine(root, "hidmaestro.inf_amd64_1111111111111111");
            string newPkg = Path.Combine(root, "hidmaestro.inf_amd64_2222222222222222");
            string otherPkg = Path.Combine(root, "other.inf_amd64_3333333333333333");
            string emptyPkg = Path.Combine(root, "hidmaestro.inf_amd64_4444444444444444");
            Directory.CreateDirectory(oldPkg);
            Directory.CreateDirectory(newPkg);
            Directory.CreateDirectory(otherPkg);
            Directory.CreateDirectory(emptyPkg);
            File.WriteAllText(Path.Combine(oldPkg, "hidmaestro.inf"), "[Version]\r\nDriverVer=03/28/2026,2.1.0.1716\r\n");
            File.WriteAllText(Path.Combine(newPkg, "hidmaestro.inf"), "[Version]\r\nDriverVer = 04/12/2026, 2.4.3.1820\r\n");
            File.WriteAllText(Path.Combine(otherPkg, "other.inf"), "[Version]\r\nDriverVer=01/01/2099,9.9.9.9\r\n");

            IReadOnlyList<string> found = DriverInstallReport.ReadStoreVersions(root);
            Assert.Equal(2, found.Count);
            Assert.Equal("2.4.3.1820", DriverInstallReport.MaxVersion(found));
            Assert.True(DriverInstallReport.HasStrictlyOlderVersion(found, "2.4.3.1820"));
        }
        finally
        {
            if (Directory.Exists(root)) Directory.Delete(root, recursive: true);
        }
    }

    [Fact]
    public void FormatJsonProducesExpectedSchemaForSuccessAndError()
    {
        string okJson = DriverInstallReport.FormatJson(new DriverInstallResult(
            Ok: true,
            Outcome: "upgraded",
            PreviousVersion: "2.1.0.1716",
            InstalledVersion: "2.4.3.1820",
            BundledVersion: "2.4.3.1820",
            InstalledBesideRunning: true,
            RestartRequired: false,
            ErrorCode: "",
            Error: ""));
        using (JsonDocument doc = JsonDocument.Parse(okJson))
        {
            JsonElement root = doc.RootElement;
            Assert.True(root.GetProperty("ok").GetBoolean());
            Assert.Equal("upgraded", root.GetProperty("outcome").GetString());
            Assert.Equal("2.1.0.1716", root.GetProperty("previousVersion").GetString());
            Assert.Equal("2.4.3.1820", root.GetProperty("installedVersion").GetString());
            Assert.Equal("2.4.3.1820", root.GetProperty("bundledVersion").GetString());
            Assert.True(root.GetProperty("installedBesideRunning").GetBoolean());
            Assert.False(root.GetProperty("restartRequired").GetBoolean());
            Assert.Equal("", root.GetProperty("errorCode").GetString());
            Assert.Equal("", root.GetProperty("error").GetString());
        }

        string errJson = DriverInstallReport.FormatJson(new DriverInstallResult(
            Ok: false,
            Outcome: "",
            PreviousVersion: "",
            InstalledVersion: "",
            BundledVersion: "2.4.3.1820",
            InstalledBesideRunning: false,
            RestartRequired: false,
            ErrorCode: "SIGNING_BLOCKED",
            Error: "Windows refused the driver package"));
        using (JsonDocument doc = JsonDocument.Parse(errJson))
        {
            JsonElement root = doc.RootElement;
            Assert.False(root.GetProperty("ok").GetBoolean());
            Assert.Equal("", root.GetProperty("outcome").GetString());
            Assert.Equal("SIGNING_BLOCKED", root.GetProperty("errorCode").GetString());
            Assert.Equal("Windows refused the driver package", root.GetProperty("error").GetString());
            Assert.False(root.GetProperty("installedBesideRunning").GetBoolean());
            Assert.False(root.GetProperty("restartRequired").GetBoolean());
        }
    }
}

// SPDX-License-Identifier: LGPL-3.0-or-later
using System.Diagnostics;
using System.Reflection;
using HIDMaestro;
using HIDMaestro.Internal;
using Satellite.HmHelper.Core;

namespace Satellite.HmHelper;

// Holds what Satellite restates of the SDK's internals to the SDK the helper was
// built with: the identity tag IdentityTags derives (DeviceIdentity is
// internal); the SDK version SharedMemoryIO writes into every version section,
// which driver_pins.h pins for satellite.exe's check of that section; that
// section's size, offsets, layout and protocols as src/core/hidmaestro_version.h
// and VersionSection state them; the XUSB companion the helper reads off each
// profile Satellite plugs; the devnodes the device watch looks at for each of
// them (DevnodeIds), against the SDK's own create plan and synthetic serial;
// that the driver the SDK installs is a release driver_pins.h has verified;
// and SdkTimeoutScale, against the SDK's own TimeoutScale.Factor in child
// processes. verify-helper-sdk.ps1 runs it on the published helper. A
// reflection target the SDK no longer has fails it, so an SDK that renames one
// stops the publish. Nothing outside this check reflects into the SDK's
// internals.
internal static class SdkCheck
{
    private const string IdentityTypeName = "HIDMaestro.Internal.DeviceIdentity";
    private const string SharedMemoryTypeName = "HIDMaestro.Internal.SharedMemoryIO";
    private const string TimeoutScaleTypeName = "HIDMaestro.Internal.TimeoutScale";
    private const string PlanTypeName = "HIDMaestro.Internal.PresentationPlan";
    private const string OrchestratorTypeName = "HIDMaestro.Internal.DeviceOrchestrator";
    private const string SoftwareDeviceTypeName = "HIDMaestro.Internal.SwdDeviceFactory";
    // One of Satellite's own tokens, the shape every devnode name carries.
    private static readonly string SampleToken = IdentityTags.TokenOf(SatelliteProfiles.IdentityKey(1, "dualsense"));
    public const string TimeoutScaleChildCommand = "check-sdk-timeout-scale";
    private const BindingFlags StaticMembers = BindingFlags.Public | BindingFlags.NonPublic | BindingFlags.Static;
    private static readonly uint[] Serials = { 1, 2, 9, 10, 16 };
    private static readonly string[] UpstreamTokens = { "HM_0000", "HM_0123456789ABCDEF" };
    private static readonly string[] PluggedProfiles = SatelliteProfiles.Copies.Append("xbox-360-wired").ToArray();

    // Each SDK constant of the version contract (SharedMemoryIO.cs:195-216), the
    // name hidmaestro_version.h gives it, and VersionSection's own where the
    // helper reads the section itself.
    private static readonly (string Sdk, string Header, int? Core)[] VersionConstants =
    {
        ("VERSION_INFO_SIZE", "VERSION_SECTION_SIZE", VersionSection.Size),
        ("VERSION_LAYOUT", "VERSION_LAYOUT", null),
        ("SDK_PROTOCOL_MIN", "SDK_PROTOCOL_MIN", null),
        ("SDK_PROTOCOL", "SDK_PROTOCOL", null),
        ("VERSION_OFFSET_LAYOUT", "VERSION_LAYOUT_OFFSET", VersionSection.LayoutOffset),
        ("VERSION_OFFSET_SDK_PROTOCOL_MIN", "VERSION_SDK_PROTOCOL_MIN_OFFSET", VersionSection.SdkProtocolMinOffset),
        ("VERSION_OFFSET_SDK_PROTOCOL_MAX", "VERSION_SDK_PROTOCOL_MAX_OFFSET", VersionSection.SdkProtocolMaxOffset),
        ("VERSION_OFFSET_SDK_VERSION", "VERSION_SDK_VERSION_OFFSET", VersionSection.SdkVersionOffset),
        ("VERSION_OFFSET_DRIVER_PROTOCOL", "VERSION_DRIVER_PROTOCOL_OFFSET", VersionSection.DriverProtocolOffset),
        ("VERSION_OFFSET_DRIVER_VERSION", "VERSION_DRIVER_VERSION_OFFSET", VersionSection.DriverVersionOffset),
        ("VERSION_OFFSET_DRIVER_CAPS", "VERSION_DRIVER_CAPABILITIES_OFFSET", VersionSection.DriverCapabilitiesOffset),
        ("VERSION_OFFSET_DRIVER_PROTOCOL_MIN", "VERSION_DRIVER_PROTOCOL_MIN_OFFSET", VersionSection.DriverProtocolMinOffset),
        ("VERSION_OFFSET_COMPANION_PROTOCOL", "VERSION_COMPANION_PROTOCOL_OFFSET", VersionSection.CompanionProtocolOffset),
        ("VERSION_OFFSET_COMPANION_PROTOCOL_MIN", "VERSION_COMPANION_PROTOCOL_MIN_OFFSET", VersionSection.CompanionProtocolMinOffset),
        ("VERSION_OFFSET_IDENTITY_TAG", "VERSION_IDENTITY_TAG_OFFSET", VersionSection.IdentityTagOffset),
        ("VERSION_OFFSET_DRIVER_CONFIG_ERROR", "VERSION_DRIVER_CONFIG_ERROR_OFFSET", VersionSection.DriverConfigErrorOffset),
        ("VERSION_OFFSET_COMPANION_CONFIG_ERROR", "VERSION_COMPANION_CONFIG_ERROR_OFFSET", VersionSection.CompanionConfigErrorOffset),
    };

    // Each SDK constant of the signal gate (SharedMemoryIO.cs:192-200) and the
    // name hidmaestro_wire.h gives it.
    private static readonly (string Sdk, string Header)[] SignalConstants =
    {
        ("SIGNAL_SIZE", "SIGNAL_SECTION_SIZE"),
        ("SIGNAL_LAYOUT", "SIGNAL_LAYOUT"),
        ("SIGNAL_OFFSET_LAYOUT", "SIGNAL_OFFSET_LAYOUT"),
        ("SIGNAL_OFFSET_DRIVER_CAPS", "SIGNAL_OFFSET_DRIVER_CAPS"),
        ("SIGNAL_OFFSET_COMPANION_CAPS", "SIGNAL_OFFSET_COMPANION_CAPS"),
        ("SIGNAL_OFFSET_INPUT_WAITERS", "SIGNAL_OFFSET_INPUT_WAITERS"),
        ("SIGNAL_OFFSET_INPUT_HANDOFF", "SIGNAL_OFFSET_INPUT_HANDOFF"),
        ("SIGNAL_OFFSET_COMPANION_PARKED", "SIGNAL_OFFSET_COMPANION_PARKED"),
        ("SIGNAL_CAP_INPUT_WAITERS", "SIGNAL_CAP_INPUT_WAITERS"),
        ("SIGNAL_CAP_COMPANION_PARKED", "SIGNAL_CAP_COMPANION_PARKED"),
    };

    // HIDMAESTRO_TIMEOUT_SCALE in each child: unset, blank, in range at both
    // ends, below and above it, not a number, comma-decimal, NaN and overflow.
    private static readonly string?[] TimeoutScaleValues =
        { null, "", "  ", "2", "2.5", "0.1", "100", "0.05", "100.5", "abc", "2,5", "NaN", "1e400" };

    public static int Run(string pinsHeader, string versionHeader, string? wireHeader = null)
    {
        IReadOnlyDictionary<string, string> pins = DriverPins.Parse(File.ReadAllText(pinsHeader));
        string sdkPin = Pin(pins, DriverPins.SdkVersion, pinsHeader);
        IReadOnlyList<Version> verified = DriverPins.Releases(Pin(pins, DriverPins.VerifiedDriverReleases, pinsHeader));
        int failures = 0;
        void Check(bool ok, string what)
        {
            Console.WriteLine((ok ? "PASS " : "FAIL ") + what);
            if (!ok) failures++;
        }

        var sdk = new SdkIdentity();
        foreach (string key in Keys())
        {
            (string token, ulong tag) = sdk.ForKey(key);
            Check(IdentityTags.TokenOf(key) == token, $"'{key}': IdentityTags derives {IdentityTags.TokenOf(key)}, the SDK {token}");
            Check(IdentityTags.OfKey(key) == tag, $"'{key}': IdentityTags tags it {IdentityTags.OfKey(key):X16}, the SDK {tag:X16}");
        }
        foreach (string token in UpstreamTokens)
            Check(IdentityTags.OfToken(token) == sdk.TagOf(token), $"{token}: IdentityTags tags it {IdentityTags.OfToken(token):X16}, the SDK {sdk.TagOf(token):X16}");

        Version written = WrittenSdkVersion();
        Version pinned = Release(Version.Parse(sdkPin));
        Check(written == pinned, $"the SDK writes SDK version {written} into a version section, its {SharedMemoryTypeName}'s assembly version, and driver_pins.h pins {pinned}");

        CheckVersionConstants(CppConstants.Parse(File.ReadAllText(versionHeader)), versionHeader, Check);
        if (wireHeader != null)
            CheckSignalConstants(CppConstants.Parse(File.ReadAllText(wireHeader)), wireHeader, Check);
        CheckCompanions(Check);
        CheckDevnodes(Check);
        foreach (string key in Keys())
            Check(DevnodeIds.UsbSerial(IdentityTags.TokenOf(key)) == sdk.SerialFor(key),
                  $"'{key}': DevnodeIds serves a composite the USB serial {DevnodeIds.UsbSerial(IdentityTags.TokenOf(key))}, the SDK {sdk.SerialFor(key)}");

        string inf = SdkInf.EmbeddedDriverVersion(typeof(HMContext).Assembly);
        Version installs = Release(Version.Parse(inf));
        Check(verified.Contains(installs),
              $"the pinned SDK installs HIDMaestro driver {installs} (hidmaestro.inf DriverVer {inf}), and {pinsHeader} verifies {string.Join(", ", verified)}");

        CheckTimeoutScale(Check);
        CheckHotAudioCallbackLockFree(Check);

        Console.WriteLine(failures == 0 ? "check-sdk: all passed" : $"check-sdk: {failures} failed");
        return failures == 0 ? 0 : 1;
    }

    // Every identity key shape the helper creates controllers with: each profile
    // satellite.exe asks for, at one- and two-digit serials, and a key the SDK
    // has to trim.
    private static IEnumerable<string> Keys()
    {
        foreach (uint serial in Serials)
        {
            foreach (string profile in PluggedProfiles) yield return SatelliteProfiles.IdentityKey(serial, profile);
        }
        yield return "  " + SatelliteProfiles.IdentityKey(3, "dualsense") + "\t";
    }

    // satellite.exe judges a version section with the header's values and the
    // helper's selftest reads one with VersionSection's, so each is the SDK's,
    // and every field the SDK lays out is one both read.
    private static void CheckVersionConstants(IReadOnlyDictionary<string, long> header, string headerPath,
                                              Action<bool, string> check)
    {
        Type shared = SdkType(SharedMemoryTypeName);
        foreach ((string sdkName, string headerName, int? core) in VersionConstants)
        {
            int sdk = IntConstant(shared, sdkName);
            bool stated = header.TryGetValue(headerName, out long stating);
            check(stated && stating == sdk, stated
                ? $"{headerName} is {stating} in {headerPath}, the SDK's {sdkName} {sdk}"
                : $"{headerPath} states no {headerName}, the SDK's {sdkName} {sdk}");
            if (core is int value)
                check(value == sdk, $"VersionSection reads {sdkName} as {value}, the SDK {sdk}");
        }
        foreach (FieldInfo field in shared.GetFields(StaticMembers).Where(f => f.IsLiteral && f.Name.StartsWith("VERSION_OFFSET_", StringComparison.Ordinal)))
            check(VersionConstants.Any(c => c.Sdk == field.Name), $"the SDK's {field.Name} is a field Satellite reads");
    }

    // satellite.exe evaluates Global\HIDMaestroSignal<N> with hidmaestro_wire.h's
    // values, so every constant matches the SDK's SharedMemoryIO and any new
    // SIGNAL_OFFSET_* field the SDK adds fails check-sdk until reviewed.
    private static void CheckSignalConstants(IReadOnlyDictionary<string, long> header, string headerPath,
                                             Action<bool, string> check)
    {
        Type shared = SdkType(SharedMemoryTypeName);
        foreach ((string sdkName, string headerName) in SignalConstants)
        {
            int sdk = IntConstant(shared, sdkName);
            bool stated = header.TryGetValue(headerName, out long stating);
            check(stated && stating == sdk, stated
                ? $"{headerName} is {stating} in {headerPath}, the SDK's {sdkName} {sdk}"
                : $"{headerPath} states no {headerName}, the SDK's {sdkName} {sdk}");
        }
        foreach (FieldInfo field in shared.GetFields(StaticMembers).Where(f => f.IsLiteral && f.Name.StartsWith("SIGNAL_OFFSET_", StringComparison.Ordinal)))
            check(SignalConstants.Any(c => c.Sdk == field.Name), $"the SDK's {field.Name} is a signal field Satellite knows");
    }

    // The companion the helper reports at plug, read off each profile's own
    // xinput block as XusbCompanion reads it, against the SDK's resolution of
    // the profile's presentation (ControllerProfile.RequiresXusbCompanion, which
    // its create plan follows on the UMDF2 path) for the catalog profile each of
    // Satellite's profiles is or copies; check-profiles holds every copy's xinput
    // block to its catalog profile's.
    private static void CheckCompanions(Action<bool, string> check)
    {
        FieldInfo via = typeof(XInputSpec).GetField("ViaXusbCompanion", StaticMembers)
            ?? throw new InvalidOperationException("the pinned SDK's XInputSpec has no ViaXusbCompanion");
        check(via.IsLiteral && via.GetRawConstantValue() as string == XusbCompanion.Via,
              $"XusbCompanion reads via '{XusbCompanion.Via}', the SDK's XInputSpec.ViaXusbCompanion '{(via.IsLiteral ? via.GetRawConstantValue() : null)}'");
        ProfileDatabase catalog = ProfileDatabase.LoadEmbedded();
        foreach (string id in PluggedProfiles)
        {
            ControllerProfile? profile = catalog.All.FirstOrDefault(p => p.Id == id);
            if (profile == null)
            {
                check(false, $"{id}: the pinned SDK's catalog has no such profile");
                continue;
            }
            bool reported = XusbCompanion.Presents(profile.XInput?.Via, profile.RequiresUsbipBackend);
            bool created = profile.RequiresXusbCompanion && !profile.RequiresUsbipBackend;
            check(reported == created,
                  $"{id}: the helper reports {(reported ? "an XUSB companion" : "no XUSB companion")}, and the SDK creates {(created ? "one" : "none")}");
        }
    }

    // The devnodes DevnodeIds names for each profile Satellite plugs, against
    // what reflection reaches of the SDK: the parent's enumerator in its create
    // plan (PresentationPlan.Of), whether the plan makes an XUSB companion, the
    // companion's instance id prefix as DeviceOrchestrator's code spells it (an
    // ldstr in its IL, since the id is built from a literal there), and a
    // composite's USB serial, which the keys loop holds to
    // DeviceIdentity.SyntheticSerial. A profile the SDK creates on a path the
    // watch does not know fails, as does one with a captured serial of its own.
    // How the parent's id is put together, ROOT\<enumerator>\<token>
    // (DeviceNodeCreator.cs:130), and that a parent's first child is its HID
    // collection, reflection does not reach: selftest finds both on hardware.
    private static void CheckDevnodes(Action<bool, string> check)
    {
        Type planType = SdkType(PlanTypeName);
        MethodInfo of = planType.GetMethod("Of", StaticMembers, null, new[] { typeof(ControllerProfile) }, null)
            ?? throw new InvalidOperationException($"the pinned SDK's {PlanTypeName} has no static Of(ControllerProfile)");
        string companionPrefix = $@"SWD\{DevnodeIds.CompanionEnumerator}\";
        check(IlScan.BuildsFrom(SdkType(OrchestratorTypeName), SdkType(SoftwareDeviceTypeName), "Create", companionPrefix),
              $"the method of the SDK's {OrchestratorTypeName} that creates a software device ({SoftwareDeviceTypeName}.Create) builds its id from the literal '{companionPrefix}', the prefix DevnodeIds gives an XUSB companion");
        ProfileDatabase catalog = ProfileDatabase.LoadEmbedded();
        foreach (string id in PluggedProfiles)
        {
            ControllerProfile? profile = catalog.All.FirstOrDefault(p => p.Id == id);
            if (profile == null)
            {
                check(false, $"{id}: the pinned SDK's catalog has no such profile");
                continue;
            }
            object plan = of.Invoke(null, new object[] { profile })
                ?? throw new InvalidOperationException($"{PlanTypeName}.Of returned no plan for '{id}'");
            bool companion = XusbCompanion.Presents(profile.XInput?.Via, profile.RequiresUsbipBackend);
            bool bluetooth = string.Equals(profile.Connection, "bluetooth", StringComparison.OrdinalIgnoreCase);
            bool bluetoothSig = bluetooth && string.Equals(profile.BluetoothVendorIdSource, "bluetooth", StringComparison.OrdinalIgnoreCase);
            if (bluetooth)
                check(!bluetoothSig,
                      $"{id}: Session.WatchPad assumes USB-IF Bluetooth vendor ID source (0002), profile declares '{profile.BluetoothVendorIdSource ?? "usb"}'");
            PadDevnodes watched = DevnodeIds.For(profile.VendorId, profile.ProductId, companion,
                                                 profile.RequiresUsbipBackend, SampleToken,
                                                 bluetooth: bluetooth,
                                                 bluetoothSigVendorSource: bluetoothSig);
            CheckDevice(id, profile, plan, watched, check);
            bool planned = PlanValue(plan, "XusbCompanion") is true;
            string? expected = planned ? companionPrefix + SampleToken : null;
            check(watched.Companion == expected,
                  $"{id}: the watch looks for the XUSB companion {watched.Companion ?? "none"}, and the SDK makes {expected ?? "none"}");
        }
    }

    private static void CheckDevice(string id, ControllerProfile profile, object plan, PadDevnodes watched,
                                    Action<bool, string> check)
    {
        string path = PlanValue(plan, "Path")?.ToString() ?? "";
        switch (path)
        {
            case "Root":
                string parent = $@"ROOT\{PlanValue(plan, "Enumerator")}\{SampleToken}";
                check(!watched.Usbip && watched.Device == parent,
                      $"{id}: the watch looks for the parent {watched.Device}, and the SDK creates {parent}");
                return;
            case "Usbip":
                string usb = $@"USB\VID_{profile.VendorId:X4}&PID_{profile.ProductId:X4}\{DevnodeIds.UsbSerial(SampleToken)}";
                check(watched.Usbip && watched.Device == usb && profile.SerialString == null,
                      $"{id}: the watch looks for the USB device {watched.Device} of a composite that serves the synthetic serial ({usb}), the profile's own serial '{profile.SerialString ?? "none"}'");
                return;
            default:
                check(false, $"{id}: the SDK creates it on its {path} path, whose devnodes the device watch does not know");
                return;
        }
    }

    private static object? PlanValue(object plan, string name) =>
        (plan.GetType().GetProperty(name, BindingFlags.Public | BindingFlags.NonPublic | BindingFlags.Instance)
         ?? throw new InvalidOperationException($"the pinned SDK's {PlanTypeName} has no {name}")).GetValue(plan);

    private static string Pin(IReadOnlyDictionary<string, string> pins, string name, string pinsHeader) =>
        pins.TryGetValue(name, out string? value)
            ? value
            : throw new InvalidOperationException($"{pinsHeader} defines no {name}");

    // The SDK reads the variable once, at its TimeoutScale's type init, so each
    // value is compared in a child process of its own. The field is looked up
    // here first too, so an SDK without it fails before any child runs.
    private static void CheckTimeoutScale(Action<bool, string> check)
    {
        TimeoutScaleFactor();
        foreach (string? value in TimeoutScaleValues)
        {
            (int exit, string said) = RunTimeoutScaleChild(value);
            string named = value == null ? "unset" : $"'{value}'";
            check(exit == 0, $"HIDMAESTRO_TIMEOUT_SCALE {named}: {said}");
        }
    }

    // A child's half: the SDK's Factor under this process's variable, against
    // SdkTimeoutScale. Exit 0 when they agree, NaN agreeing with NaN.
    public static int TimeoutScaleChild()
    {
        double sdk = TimeoutScaleFactor().GetValue(null) is double factor
            ? factor
            : throw new InvalidOperationException($"{TimeoutScaleTypeName}.Factor is no longer a double");
        double helper = SdkTimeoutScale.Resolve(Environment.GetEnvironmentVariable(SdkTimeoutScale.Variable));
        Console.WriteLine($"the SDK's {TimeoutScaleTypeName}.Factor is {sdk:R}, SdkTimeoutScale.Resolve {helper:R}");
        return sdk.Equals(helper) ? 0 : 1;
    }

    private static FieldInfo TimeoutScaleFactor() =>
        SdkType(TimeoutScaleTypeName).GetField("Factor", StaticMembers)
        ?? throw new InvalidOperationException($"the pinned SDK's {TimeoutScaleTypeName} has no Factor");

    // This program again: the helper's own executable, or the dotnet host and
    // the assembly it runs.
    private static (int Exit, string Said) RunTimeoutScaleChild(string? value)
    {
        string process = Environment.ProcessPath ?? throw new InvalidOperationException("this process has no path to run again");
        var start = new ProcessStartInfo(process)
        {
            UseShellExecute = false,
            RedirectStandardOutput = true,
            RedirectStandardError = true,
        };
        bool hosted = string.Equals(Path.GetFileNameWithoutExtension(process), "dotnet", StringComparison.OrdinalIgnoreCase);
        if (hosted) start.ArgumentList.Add(Environment.GetCommandLineArgs()[0]);
        start.ArgumentList.Add(TimeoutScaleChildCommand);
        if (value == null) start.Environment.Remove(SdkTimeoutScale.Variable);
        else start.Environment[SdkTimeoutScale.Variable] = value;
        using Process child = Process.Start(start) ?? throw new InvalidOperationException($"could not start {process}");
        Task<string> error = child.StandardError.ReadToEndAsync();
        string said = child.StandardOutput.ReadToEnd();
        if (!child.WaitForExit(60_000))
        {
            child.Kill();
            return (-1, "the child did not exit within 60 s");
        }
        return (child.ExitCode, (said + error.Result).Trim());
    }

    private static int IntConstant(Type type, string name)
    {
        FieldInfo field = type.GetField(name, StaticMembers)
            ?? throw new InvalidOperationException($"the pinned SDK's {type.FullName} has no {name}");
        return field.IsLiteral && field.GetRawConstantValue() is int value
            ? value
            : throw new InvalidOperationException($"{type.FullName}.{name} is no longer an int constant");
    }

    // SharedMemoryIO.EnsureInputMapping writes Major, Minor and max(0, Build) of
    // typeof(SharedMemoryIO).Assembly.GetName().Version into a section's SDK half.
    private static Version WrittenSdkVersion()
    {
        Version assembly = SdkType(SharedMemoryTypeName).Assembly.GetName().Version
            ?? throw new InvalidOperationException($"the pinned SDK's {SharedMemoryTypeName} assembly has no version");
        return Release(assembly);
    }

    private static Version Release(Version version) => new(version.Major, version.Minor, Math.Max(0, version.Build));

    private static Type SdkType(string name) =>
        typeof(HMContext).Assembly.GetType(name, throwOnError: false)
        ?? throw new InvalidOperationException($"the pinned SDK has no {name}; re-derive what Satellite restates of it for this SDK");

    // AudioBridge.OnOutputFrames runs on the real-time SDK audio callback
    // thread and must never acquire a CLR Monitor lock (C# `lock` or
    // Monitor.Enter/TryEnter).
    private static void CheckHotAudioCallbackLockFree(Action<bool, string> check)
    {
        MethodInfo? onOutputFrames = typeof(AudioBridge).GetMethod(
            "OnOutputFrames", BindingFlags.NonPublic | BindingFlags.Instance);
        check(onOutputFrames != null,
              "AudioBridge.OnOutputFrames exists for lock-free IL verification");
        if (onOutputFrames != null)
        {
            check(!IlScan.UsesMonitorLock(onOutputFrames),
                  "AudioBridge.OnOutputFrames acquires no Monitor.Enter/lock on the audio callback thread");
        }
    }

    private sealed class SdkIdentity
    {
        private const BindingFlags InstanceMembers = BindingFlags.Public | BindingFlags.NonPublic | BindingFlags.Instance;

        private readonly MethodInfo _forKey;
        private readonly MethodInfo _tagOf;
        private readonly PropertyInfo _token;
        private readonly PropertyInfo _tag;
        private readonly PropertyInfo _serial;

        public SdkIdentity()
        {
            Type type = SdkType(IdentityTypeName);
            _forKey = Method(type, "ForKey", typeof(string), typeof(int));
            _tagOf = Method(type, "TagOf", typeof(string));
            _token = Property(type, "Token");
            _tag = Property(type, "Tag");
            _serial = Property(type, "SyntheticSerial");
        }

        public string SerialFor(string key)
        {
            object? identity = _forKey.Invoke(null, new object[] { key, 0 });
            return identity != null && _serial.GetValue(identity) is string serial
                ? serial
                : throw new InvalidOperationException($"{IdentityTypeName}.SyntheticSerial is no longer a string");
        }

        public (string Token, ulong Tag) ForKey(string key)
        {
            object? identity = _forKey.Invoke(null, new object[] { key, 0 });
            if (identity == null) throw new InvalidOperationException($"{IdentityTypeName}.ForKey returned no identity for '{key}'");
            if (_token.GetValue(identity) is not string token || _tag.GetValue(identity) is not ulong tag)
                throw new InvalidOperationException($"{IdentityTypeName}.Token and .Tag are no longer a string and a ulong");
            return (token, tag);
        }

        public ulong TagOf(string token) =>
            _tagOf.Invoke(null, new object[] { token }) is ulong tag
                ? tag
                : throw new InvalidOperationException($"{IdentityTypeName}.TagOf no longer returns a ulong");

        private static MethodInfo Method(Type type, string name, params Type[] parameters) =>
            type.GetMethod(name, StaticMembers, null, parameters, null)
            ?? throw new InvalidOperationException($"the pinned SDK's {type.FullName} has no static {name}({string.Join(", ", parameters.Select(p => p.Name))})");

        private static PropertyInfo Property(Type type, string name) =>
            type.GetProperty(name, InstanceMembers)
            ?? throw new InvalidOperationException($"the pinned SDK's {type.FullName} has no {name}");
    }
}

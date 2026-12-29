// SPDX-License-Identifier: LGPL-3.0-or-later
using System.Text;
using System.Text.Json;
using HIDMaestro;
using Satellite.HmHelper.Core;

namespace Satellite.HmHelper;

// Pipe protocol (one JSON line per request, one per response).
//
//   {"op":"hello","protocol":P}
//     -> {"ok":true,"helper":"satellite-hm-helper","audio":true,"broker":B}
//        and "protocol":2 when P is 2 or more (HelperProtocol)
//
//   {"op":"unplug","serial":N} -> {"ok":true}, answered at once; the
//     controller is removed after, on a thread of its own (Disposals)
//
//   {"op":"shutdown"} -> {"ok":true}, once every controller is removed
//
//   {"op":"plug","serial":N,"profile":"<catalog id>"}
//     -> {"ok":true,"index":N,"transportIndex":T,"input":H,"inputEvent":H,
//         "companionEvent":H,"output":H,"outputEvent":H,
//         "version":H,"signal":H,"identityTag":U,"usbip":B,"companion":B,"timeoutScale":F,
//         "speakerAudio":H,"speakerAudioEvent":H,"micAudio":H,"micAudioEvent":H,
//         "speakerChannels":N,"speakerRateHz":N,"micChannels":N,"micRateHz":N,
//         "hapticAudio":H,"hapticAudioEvent":H,"hapticChannels":N}
//        and "watch":H on protocol 2
//
// Every H is a handle already duplicated into the satellite process, which
// owns it. `input` and `inputEvent` are where satellite's frames go: the
// driver's own input section for a profile satellite writes natively, or a
// frame mailbox of the same layout that this process relays to the SDK for a
// profile whose reports the SDK builds itself (hidmaestro_wire.h pins the
// layout; FrameMailbox mirrors it). `version` is the controller's version
// section, opened FILE_MAP_READ alone so satellite can read it and never
// write it; `signal` is Global\HIDMaestroSignal<T>, opened read-write for
// UMDF2 profiles satellite writes directly (0 for USB/IP composites,
// FrameRelay profiles, or when absent, falling back to unconditional
// SetEvent); `identityTag` is the tag the SDK writes there for the
// controller's identity key, and `usbip` says the SDK's USB/IP device serves a
// composite persona, which writes no driver half. `companion` says the profile
// reaches XInput through an XUSB companion, which writes its own pair, and
// `timeoutScale` is HIDMAESTRO_TIMEOUT_SCALE as this process's SDK resolves it
// (SdkTimeoutScale), which scales Satellite's wait for the driver half as it
// scales the SDK's. It is left out when the SDK took a NaN, which JSON cannot
// carry; satellite.exe then waits unscaled.
// Satellite checks the section before its first frame
// (src/core/hidmaestro_version.h). `watch` is the pad's device watch block
// (DeviceWatch, src/core/hidmaestro_device_watch.h), duplicated FILE_MAP_READ
// alone, 0 when the helper could not make one; a session on protocol 1 is
// answered exactly as before the watch. The audio fields are
// present only when the profile materialized a USB-audio function, and the
// haptic ones only when that endpoint carries the HD-haptics lanes.
internal sealed class Session : IDisposable
{
    // Read once, as the SDK reads it at its TimeoutScale's type init.
    private static readonly double TimeoutScale =
        SdkTimeoutScale.Resolve(Environment.GetEnvironmentVariable(SdkTimeoutScale.Variable));

    private readonly int _parentPid;
    private readonly bool _broker;
    private readonly HMContext _ctx = new();
    private readonly Dictionary<uint, PluggedController> _plugged = new();
    private readonly Disposals _disposals = new();
    private ProfileSet? _profiles;
    private DeviceWatch? _watch;
    private int _protocol = HelperProtocol.Base;
    private bool _disposed;

    public Session(int parentPid, bool broker = false)
    {
        _parentPid = parentPid;
        _broker = broker;
    }

    public string Handle(string line, out bool quit)
    {
        quit = false;
        try
        {
            using JsonDocument doc = JsonDocument.Parse(line);
            JsonElement root = doc.RootElement;
            string op = root.GetProperty("op").GetString() ?? "";
            switch (op)
            {
                case "hello":
                    _protocol = HelperProtocol.Settle(Offered(root));
                    return Ok(w =>
                    {
                        w.WriteString("helper", "satellite-hm-helper");
                        w.WriteBoolean("audio", true);
                        w.WriteBoolean("broker", _broker);
                        if (HelperProtocol.Watches(_protocol)) w.WriteNumber("protocol", _protocol);
                    });
                case "plug":
                    return Plug(root.GetProperty("serial").GetUInt32(),
                                root.GetProperty("profile").GetString() ?? "");
                case "unplug":
                    return Unplug(root.GetProperty("serial").GetUInt32());
                case "shutdown":
                    // Any controller still plugged is removed as an unplug
                    // would remove it, and the answer waits for every removal,
                    // so the process that ends after it never ends mid-removal
                    // (satellite.exe waits HELPER_SHUTDOWN_WAIT_MS for it).
                    foreach (uint serial in _plugged.Keys.ToList()) Unplug(serial);
                    _disposals.AwaitAll();
                    quit = true;
                    return Ok(_ => { });
                default:
                    return Error($"unknown op '{op}'");
            }
        }
        catch (Exception ex)
        {
            return Error(ex.Message);
        }
    }

    private static int? Offered(JsonElement hello) =>
        hello.TryGetProperty("protocol", out JsonElement offered) && offered.TryGetInt32(out int protocol)
            ? protocol
            : null;

    private DeviceWatch Watch() => _watch ??= new DeviceWatch(new WindowsDevnodeTree());

    // What the watch looks for on a plugged pad, for the selftest, which
    // drives this session as satellite.exe does.
    internal PadDevnodes? WatchedDevnodes(uint serial) =>
        _plugged.TryGetValue(serial, out PluggedController? plugged) ? plugged.Devnodes : null;

    // The pad's watch block, or 0 when it could not be made: the pad then
    // runs unwatched, as it did before the watch.
    private ulong WatchPad(uint serial, PluggedController plugged, HMProfile profile, bool companion)
    {
        try
        {
            HMController controller = plugged.Controller;
            bool bluetooth = string.Equals(profile.Connection, "bluetooth", StringComparison.OrdinalIgnoreCase);
            PadDevnodes devnodes = DevnodeIds.For(profile.VendorId, profile.ProductId, companion,
                                                  profile.RequiresUsbipBackend,
                                                  IdentityTags.TokenOf(controller.IdentityKey),
                                                  audio: controller.UsbAudio != null,
                                                  bluetooth: bluetooth);
            plugged.Devnodes = devnodes;
            ulong handle = Watch().Add(serial, devnodes, DuplicateReadOnlyForParent).Handle;
            if (handle == 0) throw new InvalidOperationException("the watch block could not be duplicated into satellite.exe");
            return handle;
        }
        catch (Exception ex)
        {
            _watch?.Remove(serial);
            Console.Error.WriteLine($"satellite-hm-helper: serial {serial} runs unwatched: {ex.Message}");
            return 0;
        }
    }

    private ProfileSet Profiles()
    {
        if (_profiles != null) return _profiles;
        HMContext.RemoveAllVirtualControllers(preserveInstall: true);
        _profiles = ProfileSet.Load(_ctx, ProfileCommands.InstalledDirectory);
        foreach (string issue in _profiles.Issues)
            Console.Error.WriteLine($"satellite-hm-helper: {issue}");
        return _profiles;
    }

    private string Plug(uint serial, string profileId)
    {
        ProfileSet profiles = Profiles();
        Unplug(serial);
        // The same serial's identity key names the same devnodes, so its last
        // controller goes first.
        _disposals.Await(serial);

        HMProfile? profile = profiles.Resolve(_ctx, profileId, out string? refusal);
        if (profile == null) return Error(refusal ?? $"unknown profile '{profileId}'");

        if (profile.RequiresUsbipBackend && !HMContext.IsUsbipBackendAvailable)
            HMContext.InstallUsbipBackend();

        HMController controller;
        try
        {
            controller = _ctx.CreateControllerAt(checked((int)serial), profile,
                                                 SatelliteProfiles.IdentityKey(serial, profileId));
        }
        catch (HMResourceInUseException ex)
        {
            return Error($"another program holds this controller's identity: {ex.Message}");
        }
        catch (HMDriverVersionException ex)
        {
            return Error($"the installed HIDMaestro driver {ex.InstalledVersion} cannot run this SDK's controller ({ex.Problem}): {ex.Message}");
        }

        var plugged = new PluggedController(controller);
        try
        {
            _ctx.FinalizeNames();
            int transport = controller.TransportIndex;
            bool companion = XusbCompanion.Presents(profile.XInput?.Via, profile.RequiresUsbipBackend);
            bool wantSignal = !profile.BuildsItsOwnReports && !profile.RequiresUsbipBackend;
            string? unknown = SectionNames.FirstUnknown(
                SectionNames.Opened(transport, companion, signal: wantSignal), controller.SectionNames);
            if (unknown != null)
                throw new InvalidOperationException($"the SDK lists no {unknown} among the sections of transport index {transport}");

            ulong input;
            ulong inputEvent;
            if (profile.BuildsItsOwnReports)
            {
                plugged.Relay = FrameRelay.Start(controller, DuplicateForParent);
                input = plugged.Relay.SectionHandle;
                inputEvent = plugged.Relay.DoorbellHandle;
            }
            else
            {
                input = DuplicateMapping(SectionNames.Input(transport));
                inputEvent = DuplicateEvent(SectionNames.InputEvent(transport));
            }
            ulong companionEvent = companion ? DuplicateEvent(SectionNames.CompanionInputEvent(transport)) : 0;
            ulong output = DuplicateMapping(SectionNames.Output(transport));
            ulong outputEvent = DuplicateEvent(SectionNames.OutputEvent(transport));
            ulong version = DuplicateReadOnlyMapping(SectionNames.Version(transport));
            ulong signal = wantSignal ? DuplicateMapping(SectionNames.Signal(transport)) : 0;
            ulong identityTag = IdentityTags.OfKey(controller.IdentityKey);
            if (input == 0 || inputEvent == 0)
                throw new InvalidOperationException("could not duplicate the controller's shared sections");

            if (controller.UsbAudio != null)
                plugged.Audio = AudioBridge.TryCreate(serial, controller.UsbAudio, DuplicateForParent);

            bool watches = HelperProtocol.Watches(_protocol);
            ulong watch = watches ? WatchPad(serial, plugged, profile, companion) : 0;
            _plugged[serial] = plugged;
            int index = checked((int)serial);
            return Ok(w =>
            {
                w.WriteNumber("index", index);
                w.WriteNumber("transportIndex", transport);
                w.WriteNumber("input", input);
                w.WriteNumber("inputEvent", inputEvent);
                w.WriteNumber("companionEvent", companionEvent);
                w.WriteNumber("output", output);
                w.WriteNumber("outputEvent", outputEvent);
                w.WriteNumber("version", version);
                w.WriteNumber("signal", signal);
                w.WriteNumber("identityTag", identityTag);
                w.WriteBoolean("usbip", profile.RequiresUsbipBackend);
                w.WriteBoolean("companion", companion);
                if (double.IsFinite(TimeoutScale)) w.WriteNumber("timeoutScale", TimeoutScale);
                if (watches) w.WriteNumber("watch", watch);
                plugged.Audio?.WriteHandshake(w);
            });
        }
        catch
        {
            _watch?.Remove(serial);
            plugged.Dispose();
            throw;
        }
    }

    // The watch goes first, so it never looks at devnodes the controller's
    // teardown is removing. The SDK's removal runs off the pipe's thread
    // (Disposals) and the answer goes at once, so a removal that Windows makes
    // wait, a pad held open by another program or a driver that does not
    // answer, holds up no other request and no other pad.
    private string Unplug(uint serial)
    {
        _watch?.Remove(serial);
        if (_plugged.Remove(serial, out PluggedController? plugged)) _disposals.Begin(serial, plugged.Dispose);
        return Ok(_ => { });
    }

    // For selftest: `hold` runs as a removal of `serial`, so that serial's next
    // removal begins only once it returns (Disposals runs one serial's removals
    // in turn).
    internal void HoldRemovals(uint serial, Action hold) => _disposals.Begin(serial, hold);

    public void Dispose()
    {
        lock (this)
        {
            if (_disposed) return;
            _disposed = true;
        }
        _watch?.Dispose();
        foreach (PluggedController plugged in _plugged.Values) plugged.Dispose();
        _plugged.Clear();
        _disposals.AwaitAll();
        try { _ctx.Dispose(); }
        catch { }
    }

    private ulong DuplicateMapping(string name)
    {
        nint local = NativeMethods.OpenFileMappingW(NativeMethods.FILE_MAP_READ | NativeMethods.FILE_MAP_WRITE, false, name);
        return DuplicateIntoParent(local, closeLocal: true);
    }

    private ulong DuplicateReadOnlyMapping(string name)
    {
        nint local = NativeMethods.OpenFileMappingW(NativeMethods.FILE_MAP_READ, false, name);
        return DuplicateIntoParent(local, closeLocal: true);
    }

    private ulong DuplicateEvent(string name)
    {
        nint local = NativeMethods.OpenEventW(NativeMethods.EVENT_MODIFY_STATE | NativeMethods.SYNCHRONIZE, false, name);
        return DuplicateIntoParent(local, closeLocal: true);
    }

    private ulong DuplicateForParent(nint local) => DuplicateIntoParent(local, closeLocal: false);

    // FILE_MAP_READ alone, so satellite.exe can map the section to read and
    // never to write.
    private ulong DuplicateReadOnlyForParent(nint local) =>
        DuplicateIntoParent(local, closeLocal: false, NativeMethods.FILE_MAP_READ, 0);

    private ulong DuplicateIntoParent(nint local, bool closeLocal) =>
        DuplicateIntoParent(local, closeLocal, 0, NativeMethods.DUPLICATE_SAME_ACCESS);

    private ulong DuplicateIntoParent(nint local, bool closeLocal, uint access, uint options)
    {
        if (local == 0) return 0;
        try
        {
            nint parent = NativeMethods.OpenProcess(NativeMethods.PROCESS_DUP_HANDLE, false, _parentPid);
            if (parent == 0) return 0;
            try
            {
                return NativeMethods.DuplicateHandle(NativeMethods.GetCurrentProcess(), local, parent, out nint remote,
                                                     access, false, options)
                    ? (ulong)remote
                    : 0;
            }
            finally
            {
                NativeMethods.CloseHandle(parent);
            }
        }
        finally
        {
            if (closeLocal) NativeMethods.CloseHandle(local);
        }
    }

    private static string Ok(Action<Utf8JsonWriter> body) => JsonFrames.Ok(body);

    private static string Error(string message) => JsonFrames.Error(message);
}

internal static class JsonFrames
{
    public static string Ok(Action<Utf8JsonWriter> body)
    {
        using var stream = new MemoryStream();
        using (var w = new Utf8JsonWriter(stream))
        {
            w.WriteStartObject();
            w.WriteBoolean("ok", true);
            body(w);
            w.WriteEndObject();
        }
        return Encoding.UTF8.GetString(stream.ToArray());
    }

    public static string Error(string message)
    {
        using var stream = new MemoryStream();
        using (var w = new Utf8JsonWriter(stream))
        {
            w.WriteStartObject();
            w.WriteBoolean("ok", false);
            w.WriteString("error", message);
            w.WriteEndObject();
        }
        return Encoding.UTF8.GetString(stream.ToArray());
    }
}

internal sealed class PluggedController : IDisposable
{
    public PluggedController(HMController controller)
    {
        Controller = controller;
    }

    public HMController Controller { get; }
    public PadDevnodes? Devnodes { get; set; }
    public FrameRelay? Relay { get; set; }
    public AudioBridge? Audio { get; set; }

    public void Dispose()
    {
        try { Audio?.Dispose(); }
        catch { }
        try { Relay?.Dispose(); }
        catch { }
        try { Controller.Dispose(); }
        catch { }
    }
}

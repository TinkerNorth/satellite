// SPDX-License-Identifier: LGPL-3.0-or-later
using System.IO.MemoryMappedFiles;
using Satellite.HmHelper.Core;

namespace Satellite.HmHelper;

// One session's device watch: a block per pad, handed to satellite.exe
// read-only, which a watcher thread fills with what Windows has of the pad's
// devnodes and a heartbeat thread beats. The heartbeat makes no Plug and Play
// call and waits on no lock the watcher holds across one, so only the helper
// itself stopping can stop it. Polled rather than notified: Windows sends a
// devnode that is disabled no notification at all, only the children that
// leave with it (tests/test_windows_devnode_probe.cpp), so disabling a HID
// collection or an XUSB companion, which have none, would raise nothing; and
// every decision satellite.exe takes waits a grace of seconds or holds a
// device that is disabled anyway, so a look every half second is soon enough.
internal sealed class DeviceWatch : IDisposable
{
    private const int LookEveryMs = DeviceWatchBlock.BeatMs;
    // The block promises a beat at least every BeatMs.
    private const int BeatEveryMs = DeviceWatchBlock.BeatMs / 2;
    private const int JoinTimeoutMs = 2000;

    private readonly IDevnodeTree _tree;
    private readonly object _lock = new();
    private readonly Dictionary<uint, WatchedPad> _pads = new();
    private volatile WatchedPad[] _snapshot = Array.Empty<WatchedPad>();
    private readonly ManualResetEvent _stop = new(false);
    private readonly ManualResetEvent _hasPads = new(false);
    private readonly Thread _watcher;
    private readonly Thread _heart;
    private bool _disposed;

    public DeviceWatch(IDevnodeTree tree)
    {
        _tree = tree;
        _watcher = new Thread(Watch) { IsBackground = true, Name = "hm-device-watch" };
        _heart = new Thread(Beat) { IsBackground = true, Name = "hm-device-beat" };
        _watcher.Start();
        _heart.Start();
    }

    public WatchedPad Add(uint serial, PadDevnodes devnodes, Func<nint, ulong> handOver)
    {
        var pad = WatchedPad.Create(devnodes, handOver);
        WatchedPad? old;
        lock (_lock)
        {
            _pads.Remove(serial, out old);
            _pads[serial] = pad;
            _snapshot = _pads.Values.ToArray();
            _hasPads.Set();
        }
        old?.Dispose();
        return pad;
    }

    public void Remove(uint serial)
    {
        WatchedPad? pad;
        lock (_lock)
        {
            if (!_pads.Remove(serial, out pad)) return;
            _snapshot = _pads.Count == 0 ? Array.Empty<WatchedPad>() : _pads.Values.ToArray();
            if (_pads.Count == 0) _hasPads.Reset();
        }
        pad.Dispose();
    }

    private void Watch()
    {
        WaitHandle[] idleWaits = { _stop, _hasPads };
        while (true)
        {
            WatchedPad[] pads = _snapshot;
            if (pads.Length == 0)
            {
                if (WaitHandle.WaitAny(idleWaits) == 0) return;
                continue;
            }
            foreach (WatchedPad pad in pads) pad.Look(_tree);
            if (_stop.WaitOne(LookEveryMs)) return;
        }
    }

    private void Beat()
    {
        WaitHandle[] idleWaits = { _stop, _hasPads };
        while (true)
        {
            WatchedPad[] pads = _snapshot;
            if (pads.Length == 0)
            {
                if (WaitHandle.WaitAny(idleWaits) == 0) return;
                continue;
            }
            if (_stop.WaitOne(BeatEveryMs)) return;
            foreach (WatchedPad pad in _snapshot) pad.Beat();
        }
    }

    public void Dispose()
    {
        WatchedPad[] remaining;
        lock (_lock)
        {
            if (_disposed) return;
            _disposed = true;
            remaining = _snapshot;
            _snapshot = Array.Empty<WatchedPad>();
            _pads.Clear();
            _hasPads.Reset();
        }
        _stop.Set();
        bool watcherJoined = _watcher.Join(JoinTimeoutMs);
        bool heartJoined = _heart.Join(JoinTimeoutMs);
        foreach (WatchedPad pad in remaining) pad.Dispose();
        if (watcherJoined && heartJoined)
        {
            _hasPads.Dispose();
            _stop.Dispose();
        }
    }
}

// One pad's block. A look reads the device tree with no lock held and takes
// the pad's own lock only to write what it found, which is all a beat waits on.
internal sealed unsafe class WatchedPad : IDisposable
{
    private readonly PadDevnodes _devnodes;
    private readonly MemoryMappedFile _section;
    private readonly MemoryMappedViewAccessor _view;
    private readonly byte* _block;
    private readonly object _gate = new();
    private bool _disposed;
    private string? _failure;

    public ulong Handle { get; private set; }

    private WatchedPad(PadDevnodes devnodes)
    {
        _devnodes = devnodes;
        _section = MemoryMappedFile.CreateNew(null, DeviceWatchBlock.BlockSize);
        _view = _section.CreateViewAccessor(0, DeviceWatchBlock.BlockSize);
        byte* pointer = null;
        _view.SafeMemoryMappedViewHandle.AcquirePointer(ref pointer);
        _block = pointer + _view.PointerOffset;
        DeviceWatchBlock.Initialize(Span());
    }

    public static WatchedPad Create(PadDevnodes devnodes, Func<nint, ulong> handOver)
    {
        var pad = new WatchedPad(devnodes);
        try
        {
            pad.Handle = handOver(pad._section.SafeMemoryMappedFileHandle.DangerousGetHandle());
            return pad;
        }
        catch
        {
            pad.Dispose();
            throw;
        }
    }

    private Span<byte> Span() => new(_block, DeviceWatchBlock.BlockSize);

    public void Look(IDevnodeTree tree)
    {
        PadReport found;
        try
        {
            found = PadEvaluation.Evaluate(tree, _devnodes);
        }
        catch (Exception ex)
        {
            if (_failure != ex.Message) Console.Error.WriteLine($"satellite-hm-helper: the device watch could not look at {_devnodes.Device}: {ex.Message}");
            _failure = ex.Message;
            return;
        }
        lock (_gate)
        {
            if (!_disposed) DeviceWatchBlock.Write(Span(), found);
        }
    }

    public void Beat()
    {
        lock (_gate)
        {
            if (!_disposed) DeviceWatchBlock.Beat(Span());
        }
    }

    public void Dispose()
    {
        lock (_gate)
        {
            if (_disposed) return;
            _disposed = true;
            _view.SafeMemoryMappedViewHandle.ReleasePointer();
            _view.Dispose();
            _section.Dispose();
        }
    }
}

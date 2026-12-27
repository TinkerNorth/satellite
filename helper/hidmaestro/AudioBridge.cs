// SPDX-License-Identifier: LGPL-3.0-or-later
using System.IO.MemoryMappedFiles;
using System.Runtime.InteropServices;
using System.Text.Json;
using HIDMaestro;

namespace Satellite.HmHelper;

// Controller audio for one composite persona: the pad's own USB-audio
// endpoints joined to satellite's shared-memory rings (speaker and mic on
// every composite, plus the haptics lanes on a DualSense).
//
// Everything here is deliberately mechanical — lane selection, a
// fixed-layout ring write, a ring read, a channel spread — because this
// process has no test harness. All the logic worth testing (rate
// conversion between the persona's endpoints and the pinned wire rate,
// 20 ms windowing, the codec) lives on the satellite side where ctest
// covers it. The rule the rings encode: the ring always speaks the WIRE's
// channel layout (stereo out, mono in) at the PERSONA's sample rate.
//
// The layout constants below mirror
// src/platform/windows/hidmaestro_audio_wire.h, which is the source of
// truth. Satellite maps exactly AudioSectionSize bytes, so a drift here
// fails the map instead of misreading PCM.
internal sealed unsafe class AudioBridge : IDisposable
{
    private const int RingSlots = 32;
    private const int RingHeaderSize = 8;
    private const int SlotSeqNoOffset = 0;
    private const int SlotSerialOffset = 4;
    private const int SlotSeqOffset = 8;
    private const int SlotSamplesOffset = 10;
    private const int SlotDataOffset = 12;
    private const int SlotDataCapacity = 4096;
    private const int SlotSampleCapacity = SlotDataCapacity / 2;
    private const int SlotSize = SlotDataOffset + SlotDataCapacity;
    private const long AudioSectionSize = RingHeaderSize + (long)RingSlots * SlotSize;

    private const int WireSpeakerChannels = 2;
    // Channels 3/4 of a DualSense OUT stream: the two voice-coil
    // actuators, left first. Only an endpoint with at least this many
    // channels has them.
    private const int WireHapticChannels = 2;
    private const int HapticSourceChannels = 4;

    // The SDK raises one USB service interval (1 ms) of OUT audio at a
    // time. A doorbell per millisecond would be a thousand cross-process
    // wakeups a second for nothing, since satellite re-windows into 20 ms
    // Opus frames regardless. 240 frames is 5 ms at 48 kHz: 200 wakeups a
    // second, and at most 5 ms of added latency inside a 20 ms window.
    private const int SpeakerFlushFrames = 240;

    // 6 × 5 ms = 30 ms digital-silence hangover after the last non-zero block
    // before gating off to 0 Hz: drains any partial 20 ms Opus window in
    // satellite's lane buffer and delivers a full trailing zero window so
    // haptic-to-rumble fallback stops the motor immediately.
    private const int SilenceHangoverBlocks = 6;

    // 500 ms safety net behind the doorbell, matching the adapter's ring
    // workers: a missed signal costs latency, never a stuck stream.
    private const int DoorbellTimeoutMs = 500;

    private readonly uint _serial;
    private readonly HMAudioOutput _output;
    private readonly HMMicrophoneInput _microphone;
    // Lock-free callback lifecycle guard: OnOutputFrames runs on the single
    // SDK audio pump thread, and Dispose drains any active callback before
    // unmapping the shared views (zero Monitor lock at 1 kHz).
    private int _activeCallbacks;
    private int _disposedFlag;

    private MemoryMappedFile? _speakerMap;
    private MemoryMappedFile? _hapticMap;
    private MemoryMappedFile? _micMap;
    private MemoryMappedViewAccessor? _speakerView;
    private MemoryMappedViewAccessor? _hapticView;
    private MemoryMappedViewAccessor? _micView;
    private byte* _speakerPtr;
    private byte* _hapticPtr;
    private byte* _micPtr;
    private EventWaitHandle? _speakerDoorbell;
    private EventWaitHandle? _hapticDoorbell;
    private EventWaitHandle? _micDoorbell;
    private EventWaitHandle? _cancel;
    private Thread? _micThread;

    private readonly short[] _speakerPending = new short[SpeakerFlushFrames * WireSpeakerChannels];
    private int _speakerPendingFrames;
    private int _speakerSilenceHangover;
    private ushort _speakerSeq;
    // Same cadence as the speaker: both lanes come off one OUT frame, so
    // they fill and flush in lockstep under the one lock.
    private readonly short[] _hapticPending = new short[SpeakerFlushFrames * WireHapticChannels];
    private int _hapticPendingFrames;
    private int _hapticSilenceHangover;
    private ushort _hapticSeq;

    private readonly short[] _micSlot = new short[SlotSampleCapacity];
    private byte[] _micBytes = new byte[SlotSampleCapacity * 2];
    private uint _micLastSeq;

    private ulong _speakerHandle;
    private ulong _speakerEventHandle;
    private ulong _hapticHandle;
    private ulong _hapticEventHandle;
    private ulong _micHandle;
    private ulong _micEventHandle;

    private AudioBridge(uint serial, HMUsbAudio audio)
    {
        _serial = serial;
        _output = audio.Output;
        _microphone = audio.Microphone;
    }

    internal static AudioBridge? TryCreate(uint serial, HMUsbAudio audio,
                                           Func<nint, ulong> duplicate)
    {
        var bridge = new AudioBridge(serial, audio);
        try
        {
            bridge.Start(duplicate);
            return bridge;
        }
        catch
        {
            bridge.Dispose();
            return null; // no endpoints on this pad; the pad itself is fine
        }
    }

    private static byte* AcquireBase(MemoryMappedViewAccessor view)
    {
        byte* ptr = null;
        view.SafeMemoryMappedViewHandle.AcquirePointer(ref ptr);
        return ptr + view.PointerOffset;
    }

    private static void ReleaseView(ref MemoryMappedViewAccessor? view, ref byte* ptr)
    {
        if (view != null)
        {
            if (ptr != null)
            {
                view.SafeMemoryMappedViewHandle.ReleasePointer();
                ptr = null;
            }
            view.Dispose();
            view = null;
        }
    }

    private static bool IsAllZero(short[] buf, int sampleCount)
    {
        ReadOnlySpan<short> shorts = buf.AsSpan(0, sampleCount);
        ReadOnlySpan<ulong> words = MemoryMarshal.Cast<short, ulong>(shorts);
        for (int i = 0; i < words.Length; i++)
        {
            if (words[i] != 0UL) return false;
        }
        int tailStart = words.Length * 4;
        for (int i = tailStart; i < sampleCount; i++)
        {
            if (shorts[i] != 0) return false;
        }
        return true;
    }

    private void Start(Func<nint, ulong> duplicate)
    {
        _speakerMap = MemoryMappedFile.CreateNew(null, AudioSectionSize);
        _micMap = MemoryMappedFile.CreateNew(null, AudioSectionSize);
        _speakerView = _speakerMap.CreateViewAccessor();
        _micView = _micMap.CreateViewAccessor();
        _speakerPtr = AcquireBase(_speakerView);
        _micPtr = AcquireBase(_micView);
        _speakerDoorbell = new EventWaitHandle(false, EventResetMode.AutoReset);
        _micDoorbell = new EventWaitHandle(false, EventResetMode.AutoReset);
        _cancel = new EventWaitHandle(false, EventResetMode.ManualReset);

        _speakerHandle = duplicate(_speakerMap.SafeMemoryMappedFileHandle.DangerousGetHandle());
        _micHandle = duplicate(_micMap.SafeMemoryMappedFileHandle.DangerousGetHandle());
        _speakerEventHandle = duplicate(_speakerDoorbell.SafeWaitHandle.DangerousGetHandle());
        _micEventHandle = duplicate(_micDoorbell.SafeWaitHandle.DangerousGetHandle());
        if (_speakerHandle == 0 || _micHandle == 0 || _speakerEventHandle == 0 ||
            _micEventHandle == 0)
            throw new InvalidOperationException("could not duplicate the audio ring handles");

        // The haptic ring exists only where the endpoint has the lanes.
        // Its failure is its own: the speaker and mic rings above are
        // already handed over, and a pad without haptics beats a pad
        // without audio.
        if (_output.Channels >= HapticSourceChannels)
        {
            try
            {
                _hapticMap = MemoryMappedFile.CreateNew(null, AudioSectionSize);
                _hapticView = _hapticMap.CreateViewAccessor();
                _hapticPtr = AcquireBase(_hapticView);
                _hapticDoorbell = new EventWaitHandle(false, EventResetMode.AutoReset);
                _hapticHandle = duplicate(_hapticMap.SafeMemoryMappedFileHandle.DangerousGetHandle());
                _hapticEventHandle = duplicate(_hapticDoorbell.SafeWaitHandle.DangerousGetHandle());
                if (_hapticHandle == 0 || _hapticEventHandle == 0) DropHapticRing();
            }
            catch
            {
                DropHapticRing();
            }
        }

        // Pre-size mic byte staging buffer for the endpoint's exact channel count
        // so SubmitMic never allocates on the hot path.
        int micChannels = Math.Max(1, _microphone.Channels);
        int micCapacityBytes = SlotSampleCapacity * micChannels * 2;
        if (_micBytes.Length < micCapacityBytes)
            _micBytes = new byte[micCapacityBytes];

        _output.FramesReceived += OnOutputFrames;

        // Background so a wedged drain can never hold the process open, and
        // so the plug/unplug control path never waits on audio work.
        _micThread = new Thread(MicLoop) { IsBackground = true, Name = "hm-mic-drain" };
        _micThread.Start();
    }

    internal void WriteHandshake(Utf8JsonWriter w)
    {
        w.WriteNumber("speakerAudio", _speakerHandle);
        w.WriteNumber("speakerAudioEvent", _speakerEventHandle);
        w.WriteNumber("micAudio", _micHandle);
        w.WriteNumber("micAudioEvent", _micEventHandle);
        // What the ring carries, so satellite can rate-convert. Channels
        // are the ENDPOINT's (satellite spreads mono across them on the
        // way in); the rate is the endpoint's on both rings.
        w.WriteNumber("speakerChannels", WireSpeakerChannels);
        w.WriteNumber("speakerRateHz", _output.SampleRateHz);
        w.WriteNumber("micChannels", _microphone.Channels);
        w.WriteNumber("micRateHz", _microphone.SampleRateHz);
        if (_hapticHandle != 0)
        {
            w.WriteNumber("hapticAudio", _hapticHandle);
            w.WriteNumber("hapticAudioEvent", _hapticEventHandle);
            w.WriteNumber("hapticChannels", WireHapticChannels);
        }
    }

    // Caller holds no lock: only reached from Start, before the frame
    // handler is subscribed.
    private void DropHapticRing()
    {
        ReleaseView(ref _hapticView, ref _hapticPtr);
        _hapticMap?.Dispose();
        _hapticMap = null;
        _hapticDoorbell?.Dispose();
        _hapticDoorbell = null;
        _hapticHandle = 0;
        _hapticEventHandle = 0;
    }

    // The game's audio, straight off the emulated pad's OUT endpoint. On a
    // DualSense that is four channels: 1/2 are the speaker/headset lanes,
    // 3/4 the HD-haptics lanes, and each pair goes to its own ring so
    // satellite can gate and encode them apart. Runs on the SDK's own
    // audio pump thread.
    private void OnOutputFrames(HMAudioOutput source, ReadOnlyMemory<byte> pcm)
    {
        if (Volatile.Read(ref _disposedFlag) != 0) return;
        int channels = source.Channels;
        if (channels < WireSpeakerChannels || source.BitsPerSample != 16) return;

        Interlocked.Increment(ref _activeCallbacks);
        try
        {
            if (Volatile.Read(ref _disposedFlag) != 0) return;
            ReadOnlySpan<byte> bytes = pcm.Span;
            int stride = channels * 2;
            int frames = bytes.Length / stride;
            bool haptics = _hapticPtr != null && channels >= HapticSourceChannels;
            for (int f = 0; f < frames; f++)
            {
                int b = f * stride;
                int o = _speakerPendingFrames * WireSpeakerChannels;
                _speakerPending[o] = unchecked((short)(bytes[b] | (bytes[b + 1] << 8)));
                _speakerPending[o + 1] = unchecked((short)(bytes[b + 2] | (bytes[b + 3] << 8)));
                _speakerPendingFrames++;
                if (haptics)
                {
                    int h = _hapticPendingFrames * WireHapticChannels;
                    _hapticPending[h] = unchecked((short)(bytes[b + 4] | (bytes[b + 5] << 8)));
                    _hapticPending[h + 1] = unchecked((short)(bytes[b + 6] | (bytes[b + 7] << 8)));
                    _hapticPendingFrames++;
                }
                if (_speakerPendingFrames >= SpeakerFlushFrames)
                {
                    FlushSpeaker();
                    FlushHaptic();
                }
            }
        }
        finally
        {
            Interlocked.Decrement(ref _activeCallbacks);
        }
    }

    private void FlushSpeaker()
    {
        if (_speakerPendingFrames <= 0 || _speakerPtr == null) return;
        int sampleCount = _speakerPendingFrames * WireSpeakerChannels;
        _speakerPendingFrames = 0;
        // Skip shared-memory writes and cross-process doorbells during sustained
        // digital silence once the 30 ms hangover has drained satellite's 20 ms
        // pending frame window.
        if (IsAllZero(_speakerPending, sampleCount))
        {
            if (_speakerSilenceHangover <= 0) return;
            _speakerSilenceHangover--;
        }
        else
        {
            _speakerSilenceHangover = SilenceHangoverBlocks;
        }
        WriteSlot(_speakerPtr, _serial, _speakerSeq, _speakerPending, sampleCount);
        _speakerSeq++;
        _speakerDoorbell?.Set();
    }

    private void FlushHaptic()
    {
        if (_hapticPendingFrames <= 0 || _hapticPtr == null) return;
        int sampleCount = _hapticPendingFrames * WireHapticChannels;
        _hapticPendingFrames = 0;
        if (IsAllZero(_hapticPending, sampleCount))
        {
            if (_hapticSilenceHangover <= 0) return;
            _hapticSilenceHangover--;
        }
        else
        {
            _hapticSilenceHangover = SilenceHangoverBlocks;
        }
        WriteSlot(_hapticPtr, _serial, _hapticSeq, _hapticPending, sampleCount);
        _hapticSeq++;
        _hapticDoorbell?.Set();
    }

    private void MicLoop()
    {
        WaitHandle[] waits = { _cancel!, _micDoorbell! };
        while (Volatile.Read(ref _disposedFlag) == 0)
        {
            int rc = WaitHandle.WaitAny(waits, DoorbellTimeoutMs);
            if (rc == 0) return; // cancelled
            if (Volatile.Read(ref _disposedFlag) != 0) return;

            byte* micPtr = _micPtr;
            if (micPtr == null) return;
            while (ReadSlot(micPtr, ref _micLastSeq, _micSlot, out uint slotSerial,
                            out int samples))
            {
                if (slotSerial != _serial || samples <= 0) continue;
                SubmitMic(samples);
            }
        }
    }

    // Mono at the endpoint's rate in, whatever the endpoint's channel count
    // wants out. Submitted unconditionally rather than gated on
    // IsStreaming: the SDK's own ring absorbs and drops what nobody is
    // recording, and a silent mic that depends on an alt-setting event
    // having fired is far harder to diagnose than a few wasted memcpys.
    private void SubmitMic(int monoSamples)
    {
        int channels = _microphone.Channels;
        if (channels < 1) channels = 1;
        int needed = monoSamples * channels * 2;
        if (_micBytes.Length < needed) _micBytes = new byte[needed];

        int o = 0;
        for (int i = 0; i < monoSamples; i++)
        {
            byte lo = (byte)(_micSlot[i] & 0xFF);
            byte hi = (byte)((_micSlot[i] >> 8) & 0xFF);
            // The DualSense mic function is declared stereo; the same
            // sample goes to every channel rather than silence on one.
            for (int c = 0; c < channels; c++)
            {
                _micBytes[o++] = lo;
                _micBytes[o++] = hi;
            }
        }
        _microphone.Submit(new ReadOnlySpan<byte>(_micBytes, 0, needed));
    }

    // Ring producer. Single writer per ring, so reserving the sequence is a
    // plain increment. Zeroing the slot's SeqNo first marks it in progress:
    // no published batch carries sequence 0, so a reader mid-write sees a
    // value matching no expectation and retries.
    private static void WriteSlot(byte* basePtr, uint serial, ushort seq,
                                  short[] pcm, int sampleCount)
    {
        if (sampleCount > SlotSampleCapacity) return;
        uint next = Volatile.Read(ref *(uint*)basePtr) + 1;
        Volatile.Write(ref *(uint*)basePtr, next);

        byte* slot = basePtr + RingHeaderSize + (long)((next - 1) % RingSlots) * SlotSize;
        Volatile.Write(ref *(uint*)(slot + SlotSeqNoOffset), 0u);
        Thread.MemoryBarrier();

        *(uint*)(slot + SlotSerialOffset) = serial;
        *(ushort*)(slot + SlotSeqOffset) = seq;
        *(ushort*)(slot + SlotSamplesOffset) = (ushort)sampleCount;
        if (sampleCount > 0)
        {
            fixed (short* src = pcm)
            {
                long bytes = (long)sampleCount * sizeof(short);
                Buffer.MemoryCopy(src, slot + SlotDataOffset, SlotDataCapacity, bytes);
            }
        }

        Thread.MemoryBarrier();
        Volatile.Write(ref *(uint*)(slot + SlotSeqNoOffset), next);
    }

    // Ring consumer, the mirror of readNextAudioSlot: lap-skip to the
    // oldest still-readable slot, then a seqlock retry around the copy.
    private static bool ReadSlot(byte* basePtr, ref uint lastSeq, short[] dst,
                                 out uint serial, out int sampleCount)
    {
        serial = 0;
        sampleCount = 0;
        uint head = Volatile.Read(ref *(uint*)basePtr);
        if (head == lastSeq) return false;

        uint nextSeq = lastSeq + 1;
        if (head > nextSeq + RingSlots - 1) nextSeq = head - RingSlots + 1;
        byte* slot = basePtr + RingHeaderSize + (long)((nextSeq - 1) % RingSlots) * SlotSize;

        for (int retries = 0; retries < 4; retries++)
        {
            uint before = Volatile.Read(ref *(uint*)(slot + SlotSeqNoOffset));
            if (before != nextSeq) return false;
            Thread.MemoryBarrier();

            uint slotSerial = *(uint*)(slot + SlotSerialOffset);
            int samples = *(ushort*)(slot + SlotSamplesOffset);
            if (samples > SlotSampleCapacity) samples = SlotSampleCapacity;
            if (samples > 0)
            {
                fixed (short* dstPtr = dst)
                {
                    long bytes = (long)samples * sizeof(short);
                    Buffer.MemoryCopy(slot + SlotDataOffset, dstPtr,
                                      (long)dst.Length * sizeof(short), bytes);
                }
            }

            Thread.MemoryBarrier();
            if (Volatile.Read(ref *(uint*)(slot + SlotSeqNoOffset)) == before)
            {
                lastSeq = nextSeq;
                serial = slotSerial;
                sampleCount = samples;
                return true;
            }
        }
        return false;
    }

    public void Dispose()
    {
        if (Interlocked.Exchange(ref _disposedFlag, 1) != 0) return;

        try { _output.FramesReceived -= OnOutputFrames; }
        catch { /* the controller may already be torn down */ }

        // Drain any in-flight OnOutputFrames callback before unmapping views
        // (zero lock on the 1 kHz audio pump callback).
        var spin = new SpinWait();
        while (Volatile.Read(ref _activeCallbacks) != 0) spin.SpinOnce();

        ReleaseView(ref _speakerView, ref _speakerPtr);
        _speakerMap?.Dispose();
        _speakerMap = null;
        _speakerDoorbell?.Dispose();
        _speakerDoorbell = null;
        ReleaseView(ref _hapticView, ref _hapticPtr);
        _hapticMap?.Dispose();
        _hapticMap = null;
        _hapticDoorbell?.Dispose();
        _hapticDoorbell = null;

        _cancel?.Set();
        bool joined = true;
        if (_micThread != null)
        {
            try { joined = _micThread.Join(2000); }
            catch { joined = false; }
            _micThread = null;
        }

        // A drain thread that would not join still holds the mapped view.
        // Unmapping it would be an access violation, so a wedged bridge
        // leaks its 128 KB section instead: bounded, and the process exits
        // with satellite anyway.
        if (joined)
        {
            ReleaseView(ref _micView, ref _micPtr);
            _micMap?.Dispose();
            _micMap = null;
            _micDoorbell?.Dispose();
            _micDoorbell = null;
            _cancel?.Dispose();
            _cancel = null;
        }
    }
}

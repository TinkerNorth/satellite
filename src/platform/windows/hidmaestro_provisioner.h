// SPDX-License-Identifier: LGPL-3.0-or-later

// Boundary to the elevated, infrequent HIDMaestro device lifecycle. The
// production implementation (hidmaestro_helper_client.cpp) drives the bundled
// .NET helper process, which uses the HIDMaestro SDK to install the UMDF2
// driver and create/destroy the SwDevice nodes, creates the Global\ shared
// sections (WUDFHost runs as LocalService without SeCreateGlobalPrivilege, and
// a non-elevated satellite can only open them read-only), and duplicates the
// section/event handles into this process. The native hot path then writes
// the duplicated input section directly (hidmaestro_wire.h) with no managed
// code and no elevation per frame. Handles are uint64 so this interface stays
// <windows.h>-free and the adapter tests can fake it with in-process objects.
#pragma once

#include "core/types.h"

#include <cstdint>
#include <string>
#include <vector>

namespace satellite {
namespace hidmaestro {

// Duplicated handles owned by the caller (CloseHandle when done). Zero =
// absent: companionEvent only exists for Xbox-VID profiles, outputSection/
// outputEvent are best-effort (rumble return path degrades to none).
struct ProvisionResult {
    uint32_t controllerIndex = 0;
    uint32_t transportIndex = 0;
    uint64_t inputSection = 0;
    uint64_t inputEvent = 0;
    uint64_t companionEvent = 0;
    uint64_t outputSection = 0;
    uint64_t outputEvent = 0;

    // Global\HIDMaestroVersion<transportIndex>, read-only. The adapter reads it
    // before its first write and on every maintenance recheck; zero refuses.
    uint64_t versionSection = 0;
    // Global\HIDMaestroSignal<transportIndex>, read-write, optional. Zero on
    // USB/IP composites, FrameRelay profiles (Switch Pro), or helpers that
    // predate the signal gate: the adapter falls back to unconditional
    // SetEvent whenever absent or when LayoutVersion != SIGNAL_LAYOUT.
    uint64_t signalSection = 0;
    // Whether the helper's reply named the section at all: one that predates
    // it is a helper too old for this satellite, not a missing section.
    bool versionReported = false;
    // The tag the SDK writes for this controller's identity key, as the helper
    // derives it (helper/hidmaestro-core IdentityTags).
    uint64_t identityTag = 0;
    // A composite persona: the SDK's USB/IP device serves it, so no driver
    // writes a half of the version section and the SDK writes no tag.
    bool usbip = false;
    // The SDK profile reaches XInput through an XUSB companion
    // ("xinput":{"via":"xusbCompanion"}), which writes its own pair.
    bool companion = false;
    // HIDMAESTRO_TIMEOUT_SCALE as the helper's SDK resolved it, which scales
    // the SDK's own start waits and so the adapter's wait for a driver half.
    double timeoutScale = 1.0;

    // The pad's device watch block (core/hidmaestro_device_watch.h), read-only.
    // A helper on the base protocol names none, and the pad is then never held
    // or given up for its devices; watchReported says whether the reply named
    // one at all.
    uint64_t watchSection = 0;
    bool watchReported = false;

    // The helper connection the pad was plugged on, counted up per connection
    // (0 for a provisioner that does not count them). The pad lives only as long
    // as that connection: once liveChannel() names another, it is gone.
    uint64_t channel = 0;

    // Controller-audio rings (hidmaestro_audio_wire.h), present only for a
    // composite persona that actually materialized its USB-audio function.
    // Zero on every other profile, and on a composite whose helper could not
    // create the sections: audio degrades to absent, the pad still works.
    uint64_t speakerSection = 0;
    uint64_t speakerEvent = 0;
    uint64_t micSection = 0;
    uint64_t micEvent = 0;
    // The haptics lanes of the same OUT endpoint, a ring of their own so the
    // two lanes stay independently gated. Zero on every persona whose
    // endpoint has none (only the DualSense's does).
    uint64_t hapticSection = 0;
    uint64_t hapticEvent = 0;

    // The persona's endpoint formats, read off the SDK at plug time and
    // constant for the life of the plug, so they ride here instead of in every
    // ring slot. Zero = that direction has no endpoint. They are NOT assumed to
    // be the wire format: the DualShock 4 v2 persona is 32 kHz out / 16 kHz in.
    int speakerChannels = 0;
    int speakerRateHz = 0;
    int micChannels = 0;
    int micRateHz = 0;
};

// Why a pad is being removed, which decides what its removal may wait for.
enum class Teardown : uint8_t {
    // The client let the pad go: the helper's answer is awaited as any
    // request's is, and a helper that misses it loses its channel.
    Requested,
    // Windows lost the pad's device while its helper lives: the answer is
    // awaited only briefly, and one that comes later is read before the next
    // request's, so a removal Windows makes wait never holds the maintenance
    // tick or costs the helper's other pads their channel.
    DeviceLost,
    // The pad's helper stopped beating: nothing is asked of it, and its channel
    // is let go, so the next plug reaches a new helper.
    HelperGone,
};

class IHidMaestroProvisioner {
  public:
    virtual ~IHidMaestroProvisioner() = default;

    // Cheap, prompt-free installed-ness probe (driver store / helper binary).
    virtual bool installed() const = 0;

    // True once the elevated lifecycle channel is up. ensureReady() may show
    // a UAC prompt, so callers keep it off any status/probe path and invoke
    // it only when a controller is actually being plugged.
    virtual bool isReady() const = 0;
    virtual bool ensureReady() = 0;
    virtual void shutdown() = 0;

    // Create a virtual controller of `identity` on `serial`. Populates `out`
    // on success; on failure the serial holds no device. `audio` asks for the
    // identity's composite persona (see profileForIdentity): it can fail on
    // its own, because materializing one installs HIDMaestro's bundled kernel
    // USB transport, so the caller is expected to retry without it.
    virtual bool provision(uint32_t serial, GamepadIdentity identity, bool audio,
                           ProvisionResult& out) = 0;

    // Tear down the controller for `serial`. False = removal unconfirmed (the
    // caller must quarantine the serial). Idempotent.
    virtual bool deprovision(uint32_t serial, Teardown why) = 0;

    // The serials whose unconfirmed removal has since been seen through: the
    // helper answered it late, or a helper that started after it swept what
    // its predecessor left. Each is reported once.
    virtual std::vector<uint32_t> takeSettledSerials() { return {}; }

    // The connection plugs are served on now, or 0 with none. Read without the
    // provisioner's lock, from the maintenance tick.
    virtual uint64_t liveChannel() const { return 0; }

    // Cold-path notifications of the live driver release observed in
    // Global\HIDMaestroVersion<N> (once at plug or when the running driver
    // changes) and when the slot is released (unplug / discard / closeBus).
    // Always invoked outside HidMaestroAdapter::busMtx_.
    virtual void onDriverVersionObserved(uint32_t /*serial*/, const std::string& /*release*/) {}
    virtual void onSlotReleased(uint32_t /*serial*/) {}
};

} // namespace hidmaestro
} // namespace satellite

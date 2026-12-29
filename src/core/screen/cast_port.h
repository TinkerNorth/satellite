// SPDX-License-Identifier: LGPL-3.0-or-later

// The Cast devices on the PC's network, and the PC as their sender.
#pragma once

#include "core/cast/cast_session.h"
#include "core/ipv4_util.h"
#include "core/screen/media_wire.h"
#include "core/screen/screen_director.h"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace satellite::screen {

struct CastNativeMatch {
    std::string deviceId;
    std::string name;
    bool online = false;
    std::string platform;
    bool operator==(const CastNativeMatch&) const = default;
};

struct CastDevice {
    CastRef ref = 0;    // never 0 and never reused for another device
    std::string target; // "cast:<id>", the same for a device each time it is found
    std::string name;
    std::string model;
    std::vector<uint32_t> addresses{}; // network order; for this program only
    std::string capabilityTier = "cast-os";
    std::optional<CastNativeMatch> nativeDish = std::nullopt;
    bool operator==(const CastDevice&) const = default;
};

struct CastSearch {
    bool searching = false;
    std::vector<CastDevice> found;
    bool blocked = false; // the network could not be asked: the system refuses, or there is none
    bool operator==(const CastSearch&) const = default;
};

// Without those at the asking device's own address: a TV that is a Cast device as well would
// otherwise be offered itself. A program on this PC has no address of its own, and is no TV.
// A courtesy, not a check: a write that names one is served.
inline std::vector<CastDevice> withoutAsker(std::vector<CastDevice> devices, uint32_t askerIpv4) {
    if (isLoopbackNbo(askerIpv4)) return devices;
    std::erase_if(devices, [askerIpv4](const CastDevice& device) {
        return std::find(device.addresses.begin(), device.addresses.end(), askerIpv4) !=
               device.addresses.end();
    });
    return devices;
}

// Sender-side RTCP/controller figures for a live Cast WebRTC stream.
struct CastSenderFigures {
    uint64_t bitsPerSecond = 0;
    uint64_t sentBitsPerSecond = 0;
    uint32_t roundTripUs = 0;
    std::optional<uint32_t> lossPerMillion; // nothing until RTCP/TWCC measured it
    uint64_t framesSent = 0;
    uint64_t bytesSent = 0;
    uint32_t captureUs = 0;
    uint32_t encodeUs = 0;
    uint32_t hostQueueUs = 0;
    bool hdr10 = false;
    uint32_t sentFps = 0;
    uint32_t orderedFps = 0;
    bool behind = false;
    bool operator==(const CastSenderFigures&) const = default;
};

// How a picture on a Cast device goes, for the operator.
struct CastPicture {
    cast::CastStanding standing = cast::CastStanding::Starting;
    std::optional<cast::ReceiverStatus::Size> display; // of the device, where it can say
    cast::StreamFigures figures;
    std::optional<CastSenderFigures> sender;
    bool operator==(const CastPicture&) const = default;
};

// One that ended by itself.
struct CastEnding {
    CastRef device = 0;
    uint32_t play = 0; // as start() was given it
    // What its sender reads: `ViewerFailed` when the device said it cannot play the picture
    // or did not prove that it is a Cast device (one that did not is sent nothing),
    // `ViewerLost` when the link or the stream to it dropped, `Stopped` when a person at
    // the TV left the receiver.
    EndReason reason = EndReason::None;
    cast::CastTrouble trouble = cast::CastTrouble::LinkLost;
    std::string why; // for the log: it names no device
};

// Control calls only, one thread at a time. None of them waits, but for close().
class ICastPort {
  public:
    virtual ~ICastPort() = default;
    // False: this build finds nothing, and never searches.
    virtual bool supported() const = 0;
    // Starts a search of a few seconds, or extends the one that runs.
    virtual CastSearch search() = 0;
    // What was found, with no new search.
    virtual CastSearch found() const = 0;
    // `play` is another number for each picture.
    virtual void start(CastRef device, uint32_t play, bool sound) = 0;
    virtual void startWith(CastRef device, uint32_t play, bool sound,
                           cast::StreamOverlayMode /*overlay*/,
                           std::optional<CaptureStrategy> /*captureStrategy*/,
                           bool /*hostSoundCapable*/ = true,
                           const std::optional<cast::LaunchAppInfo>& /*app*/ = std::nullopt,
                           std::optional<uint32_t> /*viewerCount*/ = std::nullopt) {
        start(device, play, sound);
    }
    virtual void setSound(CastRef device, bool sound) = 0;
    virtual void setOverlay(CastRef /*device*/, cast::StreamOverlayMode /*overlay*/) {}
    virtual void prepareApp(CastRef /*device*/, const cast::LaunchAppInfo& /*app*/) {}
    virtual void sendNotice(CastRef /*device*/, const std::string& /*kind*/,
                            const std::string& /*text*/, uint32_t /*durationMs*/ = 4000U,
                            std::optional<uint32_t> /*viewerCount*/ = std::nullopt) {}
    virtual void stop(CastRef device, EndReason reason) = 0;
    // Nothing while there is no picture on it.
    virtual std::optional<CastPicture> picture(CastRef device) const = 0;
    // Ends what is up, which takes a few seconds at most, and calls nobody after that.
    virtual void close() = 0;

    // Both are set before the first call, and run on any thread.
    using FailedCallback = std::function<void(const CastEnding& ending)>;
    virtual void setFailedCallback(FailedCallback failed) = 0;
    // What found() or picture() says is different now.
    virtual void setChangeCallback(std::function<void()> changed) = 0;
};

} // namespace satellite::screen

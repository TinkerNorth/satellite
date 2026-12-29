// SPDX-License-Identifier: LGPL-3.0-or-later

// Capture, scale, convert and encode, as one port: on every platform the frames
// between those steps are GPU objects portable code never touches.
//
// The sender asks for frames one at a time. An order says what the next frame is
// and stands until the pipeline takes it; the pipeline takes it when it has a
// picture to encode, and there is no other until that one is answered. So a frame
// is never encoded and then thrown away for being too many.
#pragma once

#include "core/screen/display_strategy_policy.h"
#include "core/screen/media_wire.h"
#include "core/screen/stream_params.h"

#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace satellite::screen {

enum class MediaFault : uint8_t {
    None,
    NotSupported,       // this build or this PC cannot do it
    BackendUnavailable, // it could, and something is in the way now
};

// Why the PC's screen cannot be shown: a code for each row of the design's table, in the
// order to look for them. An adapter gives the first that holds, and the last for an error
// of its platform that is none of the others. The words a person reads are the dashboard's,
// found by the code's name.
enum class PictureReason : uint8_t {
    None,
    NotOnThisSystem, // Satellite has no capture for this system yet
    NoEncoder,       // no graphics hardware of this PC encodes video
    NoDisplay,       // no display is on
    NotPermitted,    // the system has not let Satellite record the screen
    GraphicsFailed,  // the graphics hardware did not start
};

constexpr MediaFault faultOf(PictureReason reason) noexcept {
    switch (reason) {
    case PictureReason::None:
        return MediaFault::None;
    case PictureReason::NotOnThisSystem:
    case PictureReason::NoEncoder:
        return MediaFault::NotSupported;
    case PictureReason::NoDisplay:
    case PictureReason::NotPermitted:
    case PictureReason::GraphicsFailed:
        break;
    }
    return MediaFault::BackendUnavailable;
}

constexpr const char* reasonName(PictureReason reason) noexcept {
    switch (reason) {
    case PictureReason::None:
        break;
    case PictureReason::NotOnThisSystem:
        return "notOnThisSystem";
    case PictureReason::NoEncoder:
        return "noEncoder";
    case PictureReason::NoDisplay:
        return "noDisplay";
    case PictureReason::NotPermitted:
        return "notPermitted";
    case PictureReason::GraphicsFailed:
        return "graphicsFailed";
    }
    return "";
}

// What a pipeline can do, or why it can do nothing.
struct PictureSupport {
    PictureReason reason = PictureReason::NotOnThisSystem;
    std::string detail; // the platform's own words, for whoever reads the JSON
    int64_t code = 0;   // and its number, for the log and the operator's check
    // The display's size, the rate frames can come at (the lower of the display's
    // and the encoder's), and each codec with its largest picture. `hasAes` is
    // the owner's to fill in.
    HostScreen screen;
    // The graphics hardware that encodes, by the name its owner knows it by.
    std::string encoderName;
    bool softwareEncoder = false; // calm software fallback (OpenH264 / MFT SW / VideoToolbox SW)
    bool fedoraStockMesa = false; // Linux Mesa lacks H.264/HEVC VA-API encode codecs
    bool canChooseScreen = false; // Linux Wayland xdg-desktop-portal interactive picker available
    // Frames back an encoder can predict from; 1 is only the frame before.
    uint32_t maxReferenceDistance = 1;
    // Active capture mode reported on `stream.captureStrategy` and Cast `STREAM_START`.
    CaptureStrategy captureStrategy = CaptureStrategy::Mirror;
    // Additive D-95 virtual display & strategy inventory populated by platform ports.
    VirtualDisplayDriverInfo virtualDisplayDriver;
    bool hdr10Supported = false;
    bool blankPhysicalSupported = false;
    bool physicalMonitorsBlanked = false;
    std::vector<DisplayDescriptor> displays;
};

struct PictureStart {
    VideoParams video;
    uint64_t bitsPerSecond = 0;
    uint32_t maxFrameBytes = 0;
    // Additive D-95 start controls (all safely defaulted for existing callers).
    DisplayStrategy displayStrategy = DisplayStrategy::Auto;
    bool matchClientMode = true;
    RefreshMultiplier refreshMultiplier = RefreshMultiplier::X2;
    bool blankPhysicalMonitors = false;
    HdrMode hdrMode = HdrMode::Auto;
    std::string physicalDisplayId{};
    uint8_t clientIdentitySlot = 1U;
    bool cursorChannel = false;
};

enum class PictureOrderKind : uint8_t {
    Next,     // predicts from the frame before; waits for the picture to change
    Repair,   // predicts from `refFrame`; made at once
    Keyframe, // made at once
    // The last picture once more, as a new frame that predicts everything from the
    // frame before it. A decoder that returns a picture only when later ones come needs
    // it to show the last change of a screen that stopped, so a pipeline keeps what it
    // last captured for as long as it runs and gives it whenever this is asked, at once,
    // whatever the screen does. `capturedAt` stays that picture's. Where nothing moved
    // the frame is a few datagrams: an encoder that would refine a still picture with
    // the bits it is allowed is held back from it. tests/picture_port_duties.h holds
    // every adapter to this.
    Again,
};

struct PictureOrder {
    PictureOrderKind kind = PictureOrderKind::Next;
    uint32_t frame = 0;
    uint32_t refFrame = 0; // 0 for a keyframe
    uint32_t targetBytes = 0;
    uint32_t maxBytes = 0; // a larger frame is refused
    uint64_t bitsPerSecond = 0;
    bool operator==(const PictureOrder&) const = default;
};

// "At once" means from the last picture when the screen has not changed since.
constexpr bool madeAtOnce(PictureOrderKind kind) noexcept { return kind != PictureOrderKind::Next; }

struct EncodedPicture {
    // Annex B, valid only for the call. No B-frames and no reordering, and every
    // keyframe says so in its own parameter sets, because a decoder that is not told
    // holds pictures back. An adapter whose encoder leaves it out writes it in; its
    // tests put a keyframe of each codec through whatReordering()
    // (core/screen/stream_headers.h).
    std::span<const uint8_t> annexB;
    uint32_t frame = 0;    // the order's
    uint32_t refFrame = 0; // 0 for a keyframe
    std::chrono::steady_clock::time_point capturedAt;
    uint32_t encodeUs = 0;
    // Additive D-95 per-stage host capture + GPU convert/wait timing (us), HDR10 & 4:4:4 flags.
    uint32_t captureWaitUs = 0;
    bool hdr10 = false;
    bool chroma444 = false;
};

enum class PictureStage : uint8_t { Capture, Encode };

struct CursorUpdate {
    uint32_t seq = 0;
    uint32_t displayKey = 0;
    uint16_t x = 0;
    uint16_t y = 0;
    uint16_t width = 0;
    uint16_t height = 0;
    uint16_t hotspotX = 0;
    uint16_t hotspotY = 0;
    bool visible = false;
    bool shapeChanged = false;
    std::span<const uint8_t> rgbaShape;
};

// Hot-path callback invoked from capture threads when cursor position or shape changes.
// Implementations must take zero locks and allocate zero memory.
class ICursorSink {
  public:
    virtual ~ICursorSink() = default;
    virtual void onCursor(const CursorUpdate& update) noexcept = 0;
};

// Called on the pipeline's own thread. Every call returns at once: it copies,
// moves an atomic and wakes a thread; it takes no lock and never waits.
class IPictureSink {
  public:
    virtual ~IPictureSink() = default;

    // The order to encode now, once; nothing while there is none to take. `fresh`:
    // the pipeline holds a picture no frame shows yet. Without one it is given only
    // an order that is made at once.
    virtual std::optional<PictureOrder> takeOrder(bool fresh) noexcept = 0;
    // Answers the order that was taken.
    virtual void onPicture(const EncodedPicture& picture) noexcept = 0;
    // The other answers. This encoder cannot predict from `refFrame`:
    virtual void onCannot() noexcept = 0;
    // The encoder says that it left this one frame out, to keep to its rate. What it
    // makes next still predicts from the frame before, so nothing is broken and the same
    // frame is ordered again. Only for an encoder that says so itself: VideoToolbox sets
    // kVTEncodeInfo_FrameDropped. One that returned no bytes and gave no reason answers
    // onPicture with an empty `annexB`: nobody knows what it predicts from then, so the
    // next order is a keyframe, and an encoder that keeps doing it has failed.
    virtual void onLeftOut() noexcept = 0;
    // The PC shows a screen that cannot be captured, or one that can again.
    virtual void onBlocked(bool blocked) noexcept = 0;
    // The pipeline has stopped by itself. `code` is the platform's, for the log.
    virtual void onFailed(PictureStage stage, int64_t code) noexcept = 0;
};

struct PictureStartResult {
    bool started = false;
    PictureStage stage = PictureStage::Capture;           // where it failed
    PictureReason reason = PictureReason::GraphicsFailed; // and why
    std::string detail{};                                 // as in PictureSupport
    int64_t code = 0;
    DisplayStrategy activeStrategy = DisplayStrategy::Auto;
    std::string displaySourceId{};
};

class IPicturePort {
  public:
    virtual ~IPicturePort() = default;

    // The control calls: one thread at a time, and allowed to take their time.
    virtual PictureSupport support() = 0;
    virtual PictureStartResult start(const PictureStart& what, IPictureSink& sink) = 0;
    // Reconfigures an active pipeline in place (e.g. resolution, refresh rate, or
    // HDR10 <-> SDR change) without unplugging a mounted virtual display when the
    // virtual display strategy stays active. The previous sink is never called again
    // once this returns; if started, `sink` becomes the active sink.
    virtual PictureStartResult reconfigure(const PictureStart& next, IPictureSink& sink) {
        stop();
        return start(next, sink);
    }
    // The sink is not called again once this returns. Harmless when not started.
    virtual void stop() = 0;

    // Runs on any thread whenever `support` would answer differently: the display
    // changed shape, an encoder came or went. Set once, before the first call; it
    // only signals.
    virtual void setChangeCallback(std::function<void()> changed) = 0;

    // An order can be taken, or the one that stood changed. Called on the send
    // thread, also just after a stop: it may signal and nothing else.
    virtual void orderChanged() noexcept = 0;

    // Requests interactive OS screen-capture consent (for example Wayland's
    // xdg-desktop-portal ScreenCast picker) when triggered explicitly by the
    // operator on this PC. Harmless no-op where no picker exists.
    virtual PictureSupport requestConsent() { return support(); }

    // Immediately restores any blanked physical monitors (Layer 3/4 escape hatch).
    // Harmless no-op on platforms that do not blank physical displays.
    virtual bool restorePhysicalDisplays() { return true; }

    // Optional hardware cursor channel sink (MediaKind::Cursor 0x07).
    virtual void setCursorSink(ICursorSink* /*sink*/) noexcept {}
};

} // namespace satellite::screen

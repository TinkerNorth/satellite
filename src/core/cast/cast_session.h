// SPDX-License-Identifier: LGPL-3.0-or-later

// The life of a picture on one Cast device, as this PC leads it: connect, have the device
// prove what it is, start the Dish receiver on it, take the receiver's offer, and leave the
// TV as it was found. What happens goes in, and what to do comes out, in order. It reads no
// clock and touches no socket: adapters/cast/cast_control.h does as it says.
#pragma once

#include "core/cast/cast_clock.h"
#include "core/cast/cast_message.h"
#include "core/cast/device_auth.h"
#include "core/cast/platform_messages.h"
#include "core/cast/receiver_messages.h"
#include "core/screen/media_wire.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace satellite::cast {

// ---- What happens -------------------------------------------------------------------

struct PlayAsked {
    bool sound = false;
    StreamOverlayMode overlay = StreamOverlayMode::Off;
    std::optional<screen::CaptureStrategy> captureStrategy = std::nullopt;
    bool hostSoundCapable = false;
    std::optional<LaunchAppInfo> app = std::nullopt;
    std::optional<uint32_t> viewerCount = std::nullopt;
};
struct SoundAsked {
    bool sound = false;
};
struct OverlayAsked {
    StreamOverlayMode overlay = StreamOverlayMode::Off;
};
struct AppPrepareAsked {
    LaunchAppInfo app;
};
struct NoticeAsked {
    std::string kind;
    std::string label;
    std::optional<uint32_t> viewerCount = std::nullopt;
};
struct StopAsked {
    bool failed = false; // this PC could not go on, and the TV may say so
    StopReason reason = StopReason::None;
};
struct LinkUp {};
struct LinkDown {}; // it could not be made, or it is gone
struct ProofJudged {
    AuthFault fault = AuthFault::None;
};
struct Heard {
    CastMessage message;
};
// From whoever sends the picture, about the stream it was offered.
struct StreamAnswered {
    std::string stream;
    std::string sdp;
};
struct CandidateFound {
    std::string stream;
    IceCandidate candidate;
};
struct StreamBroken { // no way to the device, or none any more
    std::string stream;
};
struct TimePassed {};

using CastEvent = std::variant<PlayAsked, SoundAsked, OverlayAsked, AppPrepareAsked, NoticeAsked,
                               StopAsked, LinkUp, LinkDown, ProofJudged, Heard, StreamAnswered,
                               CandidateFound, StreamBroken, TimePassed>;

// ---- What to do ---------------------------------------------------------------------

struct OpenLink {};
struct ChallengeDevice {}; // with a fresh nonce, and before anything else is said
struct JudgeProof {
    Bytes answer;
};
struct Say {
    CastMessage message;
};
struct CloseLink {}; // once all that was said is out
struct TakeOffer {
    StreamOffer offer;
    bool sound = false;      // audio actively unmuted now
    bool audioTrack = false; // m=audio negotiated (even if currently muted)
};
struct TakeCandidate {
    StreamCandidate candidate;
};
struct SetStreamSound {
    bool sound = false;
};
struct DropStream {};

// What went wrong, for the operator and the log.
enum class CastTrouble : uint8_t {
    Unreachable,
    LinkLost,
    NotProven, // that it is a Cast device
    LaunchRefused,
    LaunchFailed,
    ReceiverSilent,
    ReceiverTooOld,
    ReceiverClosed, // before it had anything to show
    InUse,          // another sender's picture is on it
    LeftAtTv,
    StreamFailed,
};
// In words for the log, where nothing more is known: "The Cast device ...: <this>".
const char* troubleText(CastTrouble trouble) noexcept;

// The picture asked for is over, and nobody here asked for that.
struct ReportEnd {
    screen::EndReason reason = screen::EndReason::None;
    CastTrouble trouble = CastTrouble::LinkLost;
    const char* why = ""; // in words, as above
};

using CastEffect = std::variant<OpenLink, ChallengeDevice, JudgeProof, Say, CloseLink, TakeOffer,
                                TakeCandidate, SetStreamSound, DropStream, ReportEnd>;

// -------------------------------------------------------------------------------------

// Where the picture stands, for the operator.
enum class CastStanding : uint8_t { Off, Starting, Showing, Stalled };

class CastSession {
  public:
    // `sender`: what this PC goes by on the link.
    explicit CastSession(std::string sender, uint8_t maxReconnectRetries = 0U)
        : sender_(std::move(sender)), maxReconnectRetries_(maxReconnectRetries) {}

    std::vector<CastEffect> on(const CastEvent& event, TimeMs now);
    // When it wants to be told next that time has passed.
    TimeMs wakeAt() const;

    // Nothing is open, and nothing is under way.
    bool idle() const { return phase_ == Phase::Idle; }
    CastStanding standing() const;
    std::optional<ReceiverStatus::Size> display() const { return display_; }
    const StreamFigures& figures() const { return figures_; }

  private:
    enum class Phase : uint8_t {
        Idle,
        Connecting,
        Proving,
        Launching, // looking whether the receiver runs, and starting it if not
        Joining,   // it runs, and has not said a word yet
        Starting,  // it was asked for a stream
        Live,
        Reconnecting, // bounded exponential backoff (1s/2s/4s) before re-opening link
        Lingering,    // it says what went wrong, to whoever is at the TV
        Stopping,
    };

    void take(const PlayAsked& asked);
    void take(const SoundAsked& asked);
    void take(const OverlayAsked& asked);
    void take(const AppPrepareAsked& asked);
    void take(const NoticeAsked& asked);
    void take(const StopAsked& asked);
    void take(const LinkUp& up);
    void take(const LinkDown& down);
    void take(const ProofJudged& judged);
    void take(const Heard& heard);
    void take(const StreamAnswered& answered);
    void take(const CandidateFound& found);
    void take(const StreamBroken& broken);
    void take(const TimePassed& passed);

    void hearPlatform(const CastMessage& message);
    void hearApp(const CastMessage& message);
    void hear(const std::monostate& nothing);
    void hear(const PlatformStatus& status);
    void hear(const LaunchWaits& waits);
    void hear(const LaunchFailed& failed);
    void hear(const RequestRefused& refused);
    void hear(const ReceiverStatus& status);
    void hear(const StreamOffer& offer);
    void hear(const StreamCandidate& candidate);
    void hear(const StreamFigures& figures);
    void hear(const ReceiverFault& fault);
    void hear(const ReceiverLeave& leave);

    void lookForApp();
    void join(const RunningApp& app);
    void start();
    void followStream(const ReceiverStatus& status);
    void waitForOther(const ReceiverStatus& status);
    void noteOther(const ReceiverStatus& status);
    void failStream(StreamFault fault);
    void failRequest(ReceiverFault fault);
    void loseApp(bool taken);
    void loseLink(CastTrouble trouble);
    void linger();
    void stopApp(StopReason reason = StopReason::None);
    void hangUp();
    void forget();
    void runOut();

    void enter(Phase phase, TimeMs forMs);
    void noteAlive();
    void askStatus();
    void dropStream();
    void end(screen::EndReason reason, CastTrouble trouble, const char* why = nullptr);
    void sayToTv(std::string_view nameSpace, std::string text);
    void sayToApp(std::string_view nameSpace, std::string text);
    void sayAlive(std::string_view text);

    bool linked() const {
        return phase_ != Phase::Idle && phase_ != Phase::Connecting &&
               phase_ != Phase::Reconnecting;
    }
    bool playing() const { return phase_ >= Phase::Connecting && phase_ <= Phase::Reconnecting; }
    // Asked for at least; not while another sender's is waited out.
    bool hasStream() const { return startRequest_ != 0 || !stream_.empty(); }
    bool isStream(const std::string& name) const { return !stream_.empty() && name == stream_; }

    std::string sender_;
    uint8_t maxReconnectRetries_ = 0U;
    uint8_t reconnectAttempt_ = 0U;
    Phase phase_ = Phase::Idle;
    TimeMs now_ = 0;
    std::vector<CastEffect> out_;

    TimeMs limit_ = NEVER;  // how long the phase may take
    TimeMs askAt_ = NEVER;  // when to ask the receiver for its status, or its figures
    TimeMs pingAt_ = NEVER; // and the device whether it lives
    TimeMs silentAt_ = NEVER;
    uint32_t requests_ = 0;

    // The picture asked for.
    bool sound_ = false;
    bool hostSoundCapable_ = false;
    StreamOverlayMode overlay_ = StreamOverlayMode::Off;
    std::optional<screen::CaptureStrategy> captureStrategy_;
    std::optional<LaunchAppInfo> launchApp_;
    std::optional<uint32_t> viewerCount_;
    bool playNext_ = false; // once this one is over
    bool relaunched_ = false;
    bool restarted_ = false;

    // The receiver on the device.
    std::optional<RunningApp> app_;
    bool launched_ = false;     // the device was asked to start it
    bool connected_ = false;    // the platform listens to this PC
    std::string closedSession_; // one that closed, which the device may still name for a moment

    // The stream on the receiver.
    std::string stream_;               // its name, from the offer on
    bool streamSound_ = false;         // it was asked for with sound
    bool streamHasAudioTrack_ = false; // m=audio was negotiated for glitch-free mute/unmute
    uint32_t startRequest_ = 0;        // under way; 0: none
    uint32_t answerRequest_ = 0;
    std::string pastFailure_;          // the stream whose failure is known already
    std::optional<StreamStage> other_; // where the stream of another sender stands
    bool stalled_ = false;

    std::optional<ReceiverStatus::Size> display_;
    StreamFigures figures_;
};

} // namespace satellite::cast

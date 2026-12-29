// SPDX-License-Identifier: LGPL-3.0-or-later

// Windows virtual audio sink detection, atomic audio-state crash journal,
// validated IPolicyConfig default-render switching/restoration, and 100 ms
// verified-loopback mute guard (Tier A dedicated virtual sink + Tier B
// verified speaker mute). Pure classifiers, journal codec, and continuity
// probe compile and run on every CI platform without Windows headers.
#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>

#include <mmdeviceapi.h>
#endif

namespace satellite::screen::win {

inline constexpr uint64_t MUTE_VERIFY_WINDOW_US = 100'000ULL;
inline constexpr float LOOPBACK_SIGNAL_THRESHOLD = 1.0e-4F;

// Classifies whether a Windows render endpoint belongs to a known dedicated
// virtual audio sink (SatelliteVAudio, VB-Audio Virtual Cable, Steam Streaming
// Speakers, VoiceMeeter, Virtual Audio Cable) that keeps physical PC speakers
// silent while providing clean WASAPI loopback capture.
bool isKnownVirtualRenderEndpoint(std::string_view friendlyName, std::string_view deviceDesc,
                                  const std::vector<std::string>& hardwareIds) noexcept;

enum class MuteGuardState : uint8_t {
    Idle = 0,
    ObservingPreMute = 1,
    WaitingPostMute = 2,
    VerifiedSilentSpeakersOk = 3,
    MuteBreaksLoopback = 4,
};

// Pure state machine verifying that muting a render endpoint via
// IAudioEndpointVolume::SetMute(TRUE) does not zero its WASAPI loopback feed.
// Waits until real non-silent audio is observed before arming mute so silent
// desktop idle never triggers a false positive, then checks for 100 ms after
// muting: if any non-silent block arrives, mute is verified safe; if the entire
// 100 ms window is silent, flags MuteBreaksLoopback so the caller unmutes
// immediately and falls back to loopback_shared.
class LoopbackContinuityProbe {
  public:
    void reset() noexcept;
    void beginObserving() noexcept;

    // Evaluates a PCM block before mute is armed. Returns true once non-silent
    // audio has been observed and the caller may arm mute verification.
    bool onPreMuteBlock(std::span<const float> interleavedStereo, bool wasapiSilentFlag) noexcept;

    // Marks the moment IAudioEndpointVolume::SetMute(TRUE) was applied.
    void armMuteVerification(uint64_t nowUs) noexcept;

    // Evaluates a PCM block after mute was applied. Returns the updated state.
    MuteGuardState onPostMuteBlock(std::span<const float> interleavedStereo, bool wasapiSilentFlag,
                                   uint64_t nowUs) noexcept;

    MuteGuardState state() const noexcept { return state_; }
    bool readyToArmMute() const noexcept {
        return state_ == MuteGuardState::ObservingPreMute && sawPreMuteSignal_;
    }

  private:
    static bool hasAudioSignal(std::span<const float> interleavedStereo,
                               bool wasapiSilentFlag) noexcept;

    MuteGuardState state_ = MuteGuardState::Idle;
    bool sawPreMuteSignal_ = false;
    uint64_t muteArmedUs_ = 0ULL;
};

struct AudioStateJournal {
    uint32_t version = 1U;
    bool active = false;
    uint64_t ownerPid = 0ULL;
    std::string priorConsoleId;
    std::string priorMultimediaId;
    std::string priorCommunicationsId;
    std::string mutedEndpointId;
    bool mutedBySatellite = false;
    bool operator==(const AudioStateJournal&) const = default;
};

std::string serializeAudioStateJournal(const AudioStateJournal& journal);
bool parseAudioStateJournal(std::string_view jsonText, AudioStateJournal& out);

#ifdef _WIN32

struct VirtualAudioEndpointInfo {
    bool present = false;
    std::string endpointId;
    std::string friendlyName;
};

class WinVirtualAudioManager {
  public:
    explicit WinVirtualAudioManager(std::wstring journalPathOverride = {}) noexcept
        : journalPathOverride_(std::move(journalPathOverride)) {}
    ~WinVirtualAudioManager() = default;
    WinVirtualAudioManager(const WinVirtualAudioManager&) = delete;
    WinVirtualAudioManager& operator=(const WinVirtualAudioManager&) = delete;

    // Scans active render endpoints (excluding Satellite's own HIDMaestro
    // virtual controller endpoints) for a known dedicated virtual audio sink.
    static VirtualAudioEndpointInfo findVirtualRenderEndpoint(IMMDeviceEnumerator* enumerator);

    // Checks %LOCALAPPDATA%\TinkerNorth\Satellite\audio_state_journal.json for
    // an uncleaned prior session whose owner PID has exited and restores the
    // saved default render endpoints / mute state.
    static void recoverDirtyJournalOnStartup(std::wstring_view journalPathOverride = {});

    // Tier A: snapshots current default render endpoints across all 3 roles,
    // writes + fsyncs the atomic journal, and switches defaults to `sink` via
    // validated IPolicyConfig.
    bool activateVirtualSink(IMMDeviceEnumerator* enumerator, const VirtualAudioEndpointInfo& sink,
                             std::string& errorDetail);

    // Tier B: mutes `endpoint` via IAudioEndpointVolume::SetMute(TRUE) after
    // persisting `mutedEndpointId` to the atomic journal. Returns true if the
    // endpoint is muted (or was already muted by the user).
    bool muteEndpointWithJournal(IMMDevice* endpoint, const std::string& endpointId,
                                 std::string& errorDetail);

    // Immediately reverses a Tier-B mute applied by Satellite.
    void unmuteEndpoint(IMMDeviceEnumerator* enumerator);

    // Reverses both Tier-A default switching and Tier-B mute, clearing the
    // journal cleanly. Safe to call repeatedly.
    void restoreAll(IMMDeviceEnumerator* enumerator);

    bool virtualSinkActive() const noexcept { return virtualSinkActive_; }
    bool endpointMutedBySatellite() const noexcept { return mutedBySatellite_; }
    const std::string& activeVirtualSinkId() const noexcept { return activeVirtualSinkId_; }

  private:
    std::wstring effectiveJournalPath() const;
    std::wstring journalPathOverride_;
    static std::wstring journalPath();
    static bool isPidAlive(uint64_t pid) noexcept;
    static bool writeJournalAtomic(const AudioStateJournal& journal,
                                   const std::wstring& pathOverride = {});
    static bool readJournal(AudioStateJournal& out, const std::wstring& pathOverride = {});
    static bool isEndpointKnownVirtual(IMMDeviceEnumerator* enumerator,
                                       const std::string& endpointId);
    static std::string findFirstPhysicalRenderEndpoint(IMMDeviceEnumerator* enumerator);
    static bool readDefaultEndpointId(IMMDeviceEnumerator* enumerator, int role,
                                      std::string& outId);
    static bool setDefaultEndpointValidated(const std::string& targetId, int role,
                                            const std::string& probeId);
    static bool setEndpointMuteState(IMMDevice* endpoint, bool mute, bool* wasAlreadyMuted);

    AudioStateJournal journal_{};
    bool virtualSinkActive_ = false;
    bool mutedBySatellite_ = false;
    std::string activeVirtualSinkId_;
};

#endif

} // namespace satellite::screen::win

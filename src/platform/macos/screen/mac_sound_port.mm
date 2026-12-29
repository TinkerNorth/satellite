// SPDX-License-Identifier: LGPL-3.0-or-later
#if !__has_feature(objc_arc)
#error "compile the Objective-C++ sources with -fobjc-arc"
#endif

#include "core/sys/hot_thread_priority.h"
#include "platform/macos/screen/mac_sound_port.h"

#include "core/tracked_mutex.h"

#include "adapters/screen/mac_sound_resampler.h"
#include "core/spsc_ring.h"
#include "core/sys/timed_wake.h"
#include "platform/macos/screen/mac_vdisplay.h"

#import <CoreAudio/AudioHardwareTapping.h>
#import <CoreAudio/CATapDescription.h>
#import <CoreAudio/CoreAudio.h>
#import <Foundation/Foundation.h>
#include <dispatch/dispatch.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

namespace satellite::screen {

namespace {

constexpr size_t MAX_AUDIO_CHUNK_FRAMES = 4096U;
constexpr size_t MAX_AUDIO_CHUNK_SAMPLES = MAX_AUDIO_CHUNK_FRAMES * PC_SOUND_CHANNELS;
constexpr size_t AUDIO_RING_CAPACITY = 64U;
constexpr uint32_t MAX_PLANAR_CHANNELS = 8U;
constexpr float SURROUND_MIX_GAIN = 0.70710678F;

struct CapturedChunk {
    std::array<float, MAX_AUDIO_CHUNK_SAMPLES> samples{};
    size_t frames = 0U;
    std::chrono::steady_clock::time_point capturedAt{};
};

float clampUnit(float value) noexcept {
    if (value > 1.0F) return 1.0F;
    if (value < -1.0F) return -1.0F;
    return value;
}

std::string cfStringToStd(CFStringRef cfStr) {
    if (cfStr == nullptr) return {};
    auto* const nsStr = (__bridge NSString*)cfStr;
    const char* const utf8 = [nsStr UTF8String];
    return utf8 == nullptr ? std::string() : std::string(utf8);
}

SoundReason mapCoreAudioReason(OSStatus status) noexcept {
    if (status == kAudioDevicePermissionsError) return SoundReason::NotPermitted;
    return SoundReason::CaptureFailed;
}

OSStatus queryDefaultOutputDevice(AudioDeviceID& outDevice) noexcept {
    const AudioObjectPropertyAddress addr = {
        kAudioHardwarePropertyDefaultOutputDevice,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain,
    };
    UInt32 size = sizeof(AudioDeviceID);
    outDevice = kAudioObjectUnknown;
    return AudioObjectGetPropertyData(kAudioObjectSystemObject, &addr, 0U, nullptr, &size,
                                      &outDevice);
}

std::string queryAudioObjectString(AudioObjectID objectId, AudioObjectPropertySelector selector) {
    const AudioObjectPropertyAddress addr = {
        selector,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain,
    };
    CFStringRef value = nullptr;
    UInt32 size = sizeof(CFStringRef);
    const OSStatus status =
        AudioObjectGetPropertyData(objectId, &addr, 0U, nullptr, &size, static_cast<void*>(&value));
    if (status != noErr || value == nullptr) return {};
    std::string out = cfStringToStd(value);
    CFRelease(value);
    return out;
}

bool queryDeviceIsAlive(AudioDeviceID deviceId) noexcept {
    if (deviceId == kAudioObjectUnknown) return false;
    const AudioObjectPropertyAddress addr = {
        kAudioDevicePropertyDeviceIsAlive,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain,
    };
    UInt32 alive = 0U;
    UInt32 size = sizeof(alive);
    return AudioObjectGetPropertyData(deviceId, &addr, 0U, nullptr, &size, &alive) == noErr &&
           alive != 0U;
}

double queryNominalSampleRate(AudioDeviceID deviceId) noexcept {
    if (deviceId == kAudioObjectUnknown) return 0.0;
    const AudioObjectPropertyAddress addr = {
        kAudioDevicePropertyNominalSampleRate,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain,
    };
    Float64 rate = 0.0;
    UInt32 size = sizeof(rate);
    if (AudioObjectGetPropertyData(deviceId, &addr, 0U, nullptr, &size, &rate) != noErr) {
        return 0.0;
    }
    return rate;
}

AudioObjectID translateSelfPidToAudioObject() noexcept {
    if (@available(macOS 14.2, *)) {
        pid_t pid = getpid();
        const AudioObjectPropertyAddress addr = {
            kAudioHardwarePropertyTranslatePIDToProcessObject,
            kAudioObjectPropertyScopeGlobal,
            kAudioObjectPropertyElementMain,
        };
        AudioObjectID processObj = kAudioObjectUnknown;
        UInt32 outSize = sizeof(AudioObjectID);
        const OSStatus status = AudioObjectGetPropertyData(
            kAudioObjectSystemObject, &addr, sizeof(pid), &pid, &outSize, &processObj);
        return status == noErr ? processObj : kAudioObjectUnknown;
    }
    return kAudioObjectUnknown;
}

bool queryTapFormat(AudioObjectID tapId, AudioStreamBasicDescription& outAsbd) noexcept {
    std::memset(&outAsbd, 0, sizeof(outAsbd));
    if (@available(macOS 14.2, *)) {
        const AudioObjectPropertyAddress addr = {
            kAudioTapPropertyFormat,
            kAudioObjectPropertyScopeGlobal,
            kAudioObjectPropertyElementMain,
        };
        UInt32 size = sizeof(AudioStreamBasicDescription);
        return AudioObjectGetPropertyData(tapId, &addr, 0U, nullptr, &size, &outAsbd) == noErr;
    }
    return false;
}

bool queryDeviceInputFormat(AudioDeviceID deviceId, AudioStreamBasicDescription& outAsbd) noexcept {
    const AudioObjectPropertyAddress addr = {
        kAudioDevicePropertyStreamFormat,
        kAudioObjectPropertyScopeInput,
        kAudioObjectPropertyElementMain,
    };
    UInt32 size = sizeof(AudioStreamBasicDescription);
    std::memset(&outAsbd, 0, sizeof(outAsbd));
    return AudioObjectGetPropertyData(deviceId, &addr, 0U, nullptr, &size, &outAsbd) == noErr;
}

// Copies and downmixes an AudioBufferList from the HAL real-time callback into
// interleaved stereo float32 inside `dst` without allocating or locking.
size_t copyBufferListToStereoFloat(const AudioBufferList* list,
                                   const AudioStreamBasicDescription& asbd, float* dst,
                                   size_t maxFrames) noexcept {
    if (list == nullptr || list->mNumberBuffers == 0U || maxFrames == 0U) return 0U;
    const bool isFloat = (asbd.mFormatFlags & kAudioFormatFlagIsFloat) != 0U;
    const bool isNonInterleaved = (asbd.mFormatFlags & kAudioFormatFlagIsNonInterleaved) != 0U;
    const bool isInt16 = !isFloat && asbd.mBitsPerChannel == 16U;
    if (!isFloat && !isInt16) return 0U;

    const AudioBuffer& first = list->mBuffers[0];
    if (first.mData == nullptr || first.mDataByteSize == 0U) return 0U;

    const uint32_t bytesPerSample = isFloat ? 4U : 2U;
    if (isNonInterleaved) {
        const size_t availFrames = first.mDataByteSize / bytesPerSample;
        const size_t frames = std::min(availFrames, maxFrames);
        if (frames == 0U) return 0U;
        const uint32_t numBuffers =
            std::min(static_cast<uint32_t>(list->mNumberBuffers), MAX_PLANAR_CHANNELS);
        uint32_t validChannels = 0U;
        if (isFloat) {
            std::array<const float*, MAX_PLANAR_CHANNELS> planes{};
            for (uint32_t ch = 0U; ch < numBuffers; ++ch) {
                const AudioBuffer& buf = list->mBuffers[ch];
                if (buf.mData == nullptr || buf.mDataByteSize < frames * bytesPerSample) break;
                planes[validChannels++] = static_cast<const float*>(buf.mData);
            }
            if (validChannels == 0U) return 0U;
            MacSoundResampler::downmixPlanarToStereo(planes.data(), validChannels, 0U, frames, dst);
        } else {
            std::array<const int16_t*, MAX_PLANAR_CHANNELS> planes{};
            for (uint32_t ch = 0U; ch < numBuffers; ++ch) {
                const AudioBuffer& buf = list->mBuffers[ch];
                if (buf.mData == nullptr || buf.mDataByteSize < frames * bytesPerSample) break;
                planes[validChannels++] = static_cast<const int16_t*>(buf.mData);
            }
            if (validChannels == 0U) return 0U;
            constexpr float INV_I16 = 1.0F / 32768.0F;
            for (size_t i = 0U; i < frames; ++i) {
                float left = static_cast<float>(planes[0][i]) * INV_I16;
                float right =
                    (validChannels >= 2U) ? static_cast<float>(planes[1][i]) * INV_I16 : left;
                if (validChannels >= 3U) {
                    const float c = static_cast<float>(planes[2][i]) * INV_I16 * SURROUND_MIX_GAIN;
                    left += c;
                    right += c;
                }
                if (validChannels >= 6U) {
                    left += static_cast<float>(planes[4][i]) * INV_I16 * SURROUND_MIX_GAIN;
                    right += static_cast<float>(planes[5][i]) * INV_I16 * SURROUND_MIX_GAIN;
                }
                if (validChannels >= 8U) {
                    left += static_cast<float>(planes[6][i]) * INV_I16 * SURROUND_MIX_GAIN;
                    right += static_cast<float>(planes[7][i]) * INV_I16 * SURROUND_MIX_GAIN;
                }
                dst[2U * i] = clampUnit(left);
                dst[2U * i + 1U] = clampUnit(right);
            }
        }
        return frames;
    }

    const uint32_t channels = std::max(first.mNumberChannels, 1U);
    const size_t availFrames = first.mDataByteSize / (size_t{bytesPerSample} * channels);
    const size_t frames = std::min(availFrames, maxFrames);
    if (frames == 0U) return 0U;
    if (isFloat) {
        const auto* const src = static_cast<const float*>(first.mData);
        MacSoundResampler::downmixInterleavedToStereo(src, channels, frames, dst);
    } else {
        const auto* const src = static_cast<const int16_t*>(first.mData);
        constexpr float INV_I16 = 1.0F / 32768.0F;
        for (size_t i = 0U; i < frames; ++i) {
            const int16_t* const frame = src + i * channels;
            float left = static_cast<float>(frame[0]) * INV_I16;
            float right = (channels >= 2U) ? static_cast<float>(frame[1]) * INV_I16 : left;
            if (channels >= 3U) {
                const float c = static_cast<float>(frame[2]) * INV_I16 * SURROUND_MIX_GAIN;
                left += c;
                right += c;
            }
            if (channels >= 6U) {
                left += static_cast<float>(frame[4]) * INV_I16 * SURROUND_MIX_GAIN;
                right += static_cast<float>(frame[5]) * INV_I16 * SURROUND_MIX_GAIN;
            }
            if (channels >= 8U) {
                left += static_cast<float>(frame[6]) * INV_I16 * SURROUND_MIX_GAIN;
                right += static_cast<float>(frame[7]) * INV_I16 * SURROUND_MIX_GAIN;
            }
            dst[2U * i] = clampUnit(left);
            dst[2U * i + 1U] = clampUnit(right);
        }
    }
    return frames;
}

struct CaptureSession {
    MacAudioTapBehavior tapBehavior = MacAudioTapBehavior::MutedWhenTapped;
    AudioDeviceID boundOutputDevice = kAudioObjectUnknown;
    std::string boundOutputUid;
    uint32_t boundSampleRateHz = AUDIO_SAMPLE_RATE;
    AudioObjectID tapId = kAudioObjectUnknown;
    AudioDeviceID aggregateId = kAudioObjectUnknown;
    AudioDeviceIOProcID ioProcId = nullptr;
    AudioStreamBasicDescription format{};

    dispatch_queue_t eventQueue = nullptr;
    AudioObjectPropertyListenerBlock defaultOutListener = nil;
    AudioObjectPropertyListenerBlock outputAliveListener = nil;
    AudioObjectPropertyListenerBlock outputRateListener = nil;
    AudioObjectPropertyListenerBlock aggAliveListener = nil;
    AudioObjectPropertyListenerBlock aggRateListener = nil;

    satellite::SpscRing<CapturedChunk, AUDIO_RING_CAPACITY> ring;
    satellite::TimedWake wake;
    std::atomic<bool> stopping{false};
    std::atomic<bool> rebindRequested{false};
    MacSoundResampler resampler;
    std::thread patternProducer;
    std::thread worker;
};

// CoreAudio HAL real-time IOProc: copies into lock-free SPSC ring, zero locks/allocs.
OSStatus macSoundIoProc(AudioObjectID /*inDevice*/, const AudioTimeStamp* /*inNow*/,
                        const AudioBufferList* inInputData, const AudioTimeStamp* /*inInputTime*/,
                        AudioBufferList* /*outOutputData*/, const AudioTimeStamp* /*inOutputTime*/,
                        void* inClientData) noexcept {
    auto* const session = static_cast<CaptureSession*>(inClientData);
    if (session == nullptr || session->stopping.load(std::memory_order_acquire)) return noErr;
    CapturedChunk* const slot = session->ring.claim();
    if (slot == nullptr) return noErr;
    slot->capturedAt = std::chrono::steady_clock::now();
    slot->frames = copyBufferListToStereoFloat(inInputData, session->format, slot->samples.data(),
                                               MAX_AUDIO_CHUNK_FRAMES);
    if (slot->frames == 0U) return noErr;
    session->ring.publish();
    session->wake.notify();
    return noErr;
}

void removeSessionListeners(CaptureSession& session) {
    if (session.eventQueue == nullptr) return;
    if (session.defaultOutListener != nil) {
        const AudioObjectPropertyAddress addr = {
            kAudioHardwarePropertyDefaultOutputDevice,
            kAudioObjectPropertyScopeGlobal,
            kAudioObjectPropertyElementMain,
        };
        AudioObjectRemovePropertyListenerBlock(kAudioObjectSystemObject, &addr, session.eventQueue,
                                               session.defaultOutListener);
        session.defaultOutListener = nil;
    }
    if (session.boundOutputDevice != kAudioObjectUnknown) {
        if (session.outputAliveListener != nil) {
            const AudioObjectPropertyAddress addr = {
                kAudioDevicePropertyDeviceIsAlive,
                kAudioObjectPropertyScopeGlobal,
                kAudioObjectPropertyElementMain,
            };
            AudioObjectRemovePropertyListenerBlock(session.boundOutputDevice, &addr,
                                                   session.eventQueue, session.outputAliveListener);
            session.outputAliveListener = nil;
        }
        if (session.outputRateListener != nil) {
            const AudioObjectPropertyAddress addr = {
                kAudioDevicePropertyNominalSampleRate,
                kAudioObjectPropertyScopeGlobal,
                kAudioObjectPropertyElementMain,
            };
            AudioObjectRemovePropertyListenerBlock(session.boundOutputDevice, &addr,
                                                   session.eventQueue, session.outputRateListener);
            session.outputRateListener = nil;
        }
    }
    if (session.aggregateId != kAudioObjectUnknown) {
        if (session.aggAliveListener != nil) {
            const AudioObjectPropertyAddress addr = {
                kAudioDevicePropertyDeviceIsAlive,
                kAudioObjectPropertyScopeGlobal,
                kAudioObjectPropertyElementMain,
            };
            AudioObjectRemovePropertyListenerBlock(session.aggregateId, &addr, session.eventQueue,
                                                   session.aggAliveListener);
            session.aggAliveListener = nil;
        }
        if (session.aggRateListener != nil) {
            const AudioObjectPropertyAddress addr = {
                kAudioDevicePropertyNominalSampleRate,
                kAudioObjectPropertyScopeGlobal,
                kAudioObjectPropertyElementMain,
            };
            AudioObjectRemovePropertyListenerBlock(session.aggregateId, &addr, session.eventQueue,
                                                   session.aggRateListener);
            session.aggRateListener = nil;
        }
    }
}

void closeHalCapture(CaptureSession& session) {
    removeSessionListeners(session);
    if (session.aggregateId != kAudioObjectUnknown && session.ioProcId != nullptr) {
        AudioDeviceStop(session.aggregateId, session.ioProcId);
        AudioDeviceDestroyIOProcID(session.aggregateId, session.ioProcId);
        session.ioProcId = nullptr;
    }
    if (session.aggregateId != kAudioObjectUnknown) {
        AudioHardwareDestroyAggregateDevice(session.aggregateId);
        session.aggregateId = kAudioObjectUnknown;
    }
    if (session.tapId != kAudioObjectUnknown) {
        if (@available(macOS 14.2, *)) { AudioHardwareDestroyProcessTap(session.tapId); }
        session.tapId = kAudioObjectUnknown;
    }
    session.boundOutputDevice = kAudioObjectUnknown;
    session.boundOutputUid.clear();
    while (session.ring.front() != nullptr) { session.ring.release(); }
}

bool openHalCapture(const std::shared_ptr<CaptureSession>& session, SoundStartResult& outResult) {
    @autoreleasepool {
        if (@available(macOS 14.2, *)) {
            AudioDeviceID outputDevice = kAudioObjectUnknown;
            const OSStatus outStatus = queryDefaultOutputDevice(outputDevice);
            if (outStatus != noErr || outputDevice == kAudioObjectUnknown) {
                outResult = {false, SoundReason::NoOutput, "no default audio output device",
                             outStatus};
                return false;
            }
            const std::string outputUid =
                queryAudioObjectString(outputDevice, kAudioDevicePropertyDeviceUID);
            if (outputUid.empty()) {
                outResult = {false, SoundReason::NoOutput, "default audio output has no UID", 0};
                return false;
            }

            const AudioObjectID selfProc = translateSelfPidToAudioObject();
            NSArray<NSNumber*>* const excluded =
                (selfProc != kAudioObjectUnknown) ? @[ @(selfProc) ] : @[];
            CATapDescription* const tapDesc =
                [[CATapDescription alloc] initStereoGlobalTapButExcludeProcesses:excluded];
            tapDesc.UUID = [NSUUID UUID];
            tapDesc.name = @"Satellite System Audio Tap";
            // CATapMutedWhenTapped mutes local Mac speakers inside the CoreAudio HAL
            // graph while delivering full-scale PCM to Satellite, and auto-unmutes
            // immediately if the tap is destroyed or Satellite crashes.
            tapDesc.muteBehavior = (session->tapBehavior == MacAudioTapBehavior::MutedWhenTapped)
                                       ? CATapMutedWhenTapped
                                       : CATapUnmuted;
            tapDesc.privateTap = YES;

            const OSStatus tapStatus = AudioHardwareCreateProcessTap(tapDesc, &session->tapId);
            if (tapStatus != noErr || session->tapId == kAudioObjectUnknown) {
                outResult = {false, mapCoreAudioReason(tapStatus),
                             "AudioHardwareCreateProcessTap failed", tapStatus};
                return false;
            }

            const std::string tapUid = queryAudioObjectString(session->tapId, kAudioTapPropertyUID);
            AudioStreamBasicDescription tapFormat{};
            const bool hasTapFormat = queryTapFormat(session->tapId, tapFormat);

            NSString* const nsOutputUid = [NSString stringWithUTF8String:outputUid.c_str()];
            NSString* const nsTapUid = tapUid.empty()
                                           ? [tapDesc.UUID UUIDString]
                                           : [NSString stringWithUTF8String:tapUid.c_str()];
            NSDictionary* const aggDesc = @{
                @(kAudioAggregateDeviceNameKey) : @"Satellite Audio Tap Aggregate",
                @(kAudioAggregateDeviceUIDKey) : [[NSUUID UUID] UUIDString],
                @(kAudioAggregateDeviceMainSubDeviceKey) : nsOutputUid,
                @(kAudioAggregateDeviceIsPrivateKey) : @YES,
                @(kAudioAggregateDeviceIsStackedKey) : @NO,
                @(kAudioAggregateDeviceTapAutoStartKey) : @YES,
                @(kAudioAggregateDeviceSubDeviceListKey) : @[
                    @{@(kAudioSubDeviceUIDKey) : nsOutputUid},
                ],
                @(kAudioAggregateDeviceTapListKey) : @[
                    @{
                        @(kAudioSubTapUIDKey) : nsTapUid,
                        @(kAudioSubTapDriftCompensationKey) : @YES,
                    },
                ],
            };

            const OSStatus aggStatus = AudioHardwareCreateAggregateDevice(
                (__bridge CFDictionaryRef)aggDesc, &session->aggregateId);
            if (aggStatus != noErr || session->aggregateId == kAudioObjectUnknown) {
                closeHalCapture(*session);
                outResult = {false, mapCoreAudioReason(aggStatus),
                             "AudioHardwareCreateAggregateDevice failed", aggStatus};
                return false;
            }

            AudioStreamBasicDescription deviceFormat{};
            if (queryDeviceInputFormat(session->aggregateId, deviceFormat) &&
                deviceFormat.mSampleRate > 0.0) {
                session->format = deviceFormat;
            } else if (hasTapFormat && tapFormat.mSampleRate > 0.0) {
                session->format = tapFormat;
            } else {
                session->format.mSampleRate = static_cast<Float64>(AUDIO_SAMPLE_RATE);
                session->format.mFormatID = kAudioFormatLinearPCM;
                session->format.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
                session->format.mBitsPerChannel = 32U;
                session->format.mChannelsPerFrame = 2U;
            }

            const auto inputRate =
                static_cast<uint32_t>(std::max(1.0, std::round(session->format.mSampleRate)));
            // Request a 5 ms CoreAudio HAL buffer (240 frames @ 48 kHz) instead of the
            // 512..1024-frame (10.7..21.3 ms) default, clamped to the device's supported range.
            {
                const AudioObjectPropertyAddress bufRangeAddr = {
                    kAudioDevicePropertyBufferFrameSizeRange,
                    kAudioObjectPropertyScopeGlobal,
                    kAudioObjectPropertyElementMain,
                };
                AudioValueRange range{};
                UInt32 rangeSize = sizeof(range);
                UInt32 targetFrames =
                    static_cast<UInt32>(std::max<uint32_t>(1U, (inputRate * 5U + 500U) / 1000U));
                if (AudioObjectGetPropertyData(session->aggregateId, &bufRangeAddr, 0U, nullptr,
                                               &rangeSize, &range) == noErr &&
                    range.mMinimum > 0.0 && range.mMaximum >= range.mMinimum) {
                    const double clamped = std::clamp(static_cast<double>(targetFrames),
                                                      range.mMinimum, range.mMaximum);
                    targetFrames = static_cast<UInt32>(std::round(clamped));
                }
                const AudioObjectPropertyAddress bufAddr = {
                    kAudioDevicePropertyBufferFrameSize,
                    kAudioObjectPropertyScopeGlobal,
                    kAudioObjectPropertyElementMain,
                };
                static_cast<void>(AudioObjectSetPropertyData(session->aggregateId, &bufAddr, 0U,
                                                             nullptr, sizeof(targetFrames),
                                                             &targetFrames));
            }
            if (!session->resampler.configure(inputRate, PC_SOUND_CHANNELS,
                                              MAX_AUDIO_CHUNK_FRAMES)) {
                closeHalCapture(*session);
                outResult = {false, SoundReason::CaptureFailed, "resampler configure failed", 0};
                return false;
            }

            session->boundOutputDevice = outputDevice;
            session->boundOutputUid = outputUid;
            session->boundSampleRateHz = inputRate;

            const OSStatus ioStatus = AudioDeviceCreateIOProcID(
                session->aggregateId, macSoundIoProc, session.get(), &session->ioProcId);
            if (ioStatus != noErr || session->ioProcId == nullptr) {
                closeHalCapture(*session);
                outResult = {false, mapCoreAudioReason(ioStatus),
                             "AudioDeviceCreateIOProcID failed", ioStatus};
                return false;
            }

            if (session->eventQueue == nullptr) {
                session->eventQueue = dispatch_queue_create(
                    "com.tinkernorth.satellite.sound.session", DISPATCH_QUEUE_SERIAL);
            }
            std::weak_ptr<CaptureSession> weakSession = session;
            const AudioObjectPropertyListenerBlock rebindBlock =
                ^(UInt32 /*inNumberAddresses*/, const AudioObjectPropertyAddress* /*inAddresses*/) {
                  if (const std::shared_ptr<CaptureSession> strong = weakSession.lock()) {
                      if (!strong->stopping.load(std::memory_order_acquire)) {
                          strong->rebindRequested.store(true, std::memory_order_release);
                          strong->wake.notify();
                      }
                  }
                };

            const AudioObjectPropertyAddress defAddr = {
                kAudioHardwarePropertyDefaultOutputDevice,
                kAudioObjectPropertyScopeGlobal,
                kAudioObjectPropertyElementMain,
            };
            if (AudioObjectAddPropertyListenerBlock(kAudioObjectSystemObject, &defAddr,
                                                    session->eventQueue, rebindBlock) == noErr) {
                session->defaultOutListener = rebindBlock;
            }
            const AudioObjectPropertyAddress aliveAddr = {
                kAudioDevicePropertyDeviceIsAlive,
                kAudioObjectPropertyScopeGlobal,
                kAudioObjectPropertyElementMain,
            };
            if (AudioObjectAddPropertyListenerBlock(session->boundOutputDevice, &aliveAddr,
                                                    session->eventQueue, rebindBlock) == noErr) {
                session->outputAliveListener = rebindBlock;
            }
            if (AudioObjectAddPropertyListenerBlock(session->aggregateId, &aliveAddr,
                                                    session->eventQueue, rebindBlock) == noErr) {
                session->aggAliveListener = rebindBlock;
            }
            const AudioObjectPropertyAddress rateAddr = {
                kAudioDevicePropertyNominalSampleRate,
                kAudioObjectPropertyScopeGlobal,
                kAudioObjectPropertyElementMain,
            };
            if (AudioObjectAddPropertyListenerBlock(session->boundOutputDevice, &rateAddr,
                                                    session->eventQueue, rebindBlock) == noErr) {
                session->outputRateListener = rebindBlock;
            }
            if (AudioObjectAddPropertyListenerBlock(session->aggregateId, &rateAddr,
                                                    session->eventQueue, rebindBlock) == noErr) {
                session->aggRateListener = rebindBlock;
            }

            const OSStatus startStatus = AudioDeviceStart(session->aggregateId, session->ioProcId);
            if (startStatus != noErr) {
                closeHalCapture(*session);
                outResult = {false, mapCoreAudioReason(startStatus), "AudioDeviceStart failed",
                             startStatus};
                return false;
            }

            outResult = {true, SoundReason::None, {}, 0};
            return true;
        }
        outResult = {false, SoundReason::NotOnThisSystem,
                     "System audio capture requires macOS 14.2 or later", 0};
        return false;
    }
}

bool sessionNeedsRebind(const CaptureSession& session) noexcept {
    AudioDeviceID currentDefault = kAudioObjectUnknown;
    if (queryDefaultOutputDevice(currentDefault) != noErr ||
        currentDefault == kAudioObjectUnknown) {
        return true;
    }
    if (currentDefault != session.boundOutputDevice) return true;
    if (!queryDeviceIsAlive(session.boundOutputDevice) ||
        !queryDeviceIsAlive(session.aggregateId)) {
        return true;
    }
    const double currentRate = queryNominalSampleRate(session.aggregateId);
    if (currentRate > 0.0) {
        const auto currentRateHz = static_cast<uint32_t>(std::max(1.0, std::round(currentRate)));
        if (currentRateHz != session.boundSampleRateHz) return true;
    }
    const double outRate = queryNominalSampleRate(session.boundOutputDevice);
    if (outRate > 0.0) {
        const auto outRateHz = static_cast<uint32_t>(std::max(1.0, std::round(outRate)));
        if (outRateHz != session.boundSampleRateHz) return true;
    }
    return false;
}

void runSoundWorker(const std::shared_ptr<CaptureSession>& session, ISoundSink* sink) {
    const ScopedThreadRole role(ThreadRole::AudioWorker);
    const HotThreadPriority hotPriority;
    while (!session->stopping.load(std::memory_order_acquire)) {
        if (session->rebindRequested.exchange(false, std::memory_order_acq_rel)) {
            if (sessionNeedsRebind(*session)) {
                closeHalCapture(*session);
                if (session->stopping.load(std::memory_order_acquire)) break;
                SoundStartResult reopened;
                if (!openHalCapture(session, reopened)) {
                    if (!session->stopping.load(std::memory_order_acquire)) {
                        const int64_t code =
                            reopened.code != 0 ? reopened.code
                                               : static_cast<int64_t>(kAudioHardwareBadDeviceError);
                        sink->onSoundFailed(code);
                    }
                    break;
                }
            }
        }

        bool drained = false;
        while (const CapturedChunk* const chunk = session->ring.front()) {
            drained = true;
            session->resampler.pushInterleaved(
                chunk->samples.data(), chunk->frames, chunk->capturedAt,
                [sink](PcSoundBlock block,
                       std::chrono::steady_clock::time_point capturedAt) noexcept {
                    sink->onSound(block, capturedAt);
                });
            session->ring.release();
        }
        if (!drained && !session->rebindRequested.load(std::memory_order_acquire) &&
            !session->stopping.load(std::memory_order_acquire)) {
            session->wake.wait(std::nullopt);
        }
    }
    closeHalCapture(*session);
}

void runPatternProducer(const std::shared_ptr<CaptureSession>& session) {
    const ScopedThreadRole role(ThreadRole::Background);
    uint64_t sampleIndex = 0ULL;
    while (!session->stopping.load(std::memory_order_acquire)) {
        if (CapturedChunk* const slot = session->ring.claim()) {
            slot->capturedAt = std::chrono::steady_clock::now();
            slot->frames = PC_SOUND_BLOCK_FRAMES;
            for (size_t i = 0U; i < PC_SOUND_BLOCK_FRAMES; ++i) {
                const float v = ((sampleIndex++ & 15ULL) < 8ULL) ? 0.15F : -0.15F;
                slot->samples[2U * i] = v;
                slot->samples[2U * i + 1U] = v;
            }
            session->ring.publish();
            session->wake.notify();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
}

void teardownCaptureSession(std::shared_ptr<CaptureSession>& session) {
    if (!session) return;
    session->stopping.store(true, std::memory_order_release);
    session->wake.notify();
    if (session->patternProducer.joinable()) { session->patternProducer.join(); }
    if (session->worker.joinable()) {
        session->worker.join();
    } else {
        closeHalCapture(*session);
    }
    session.reset();
}

} // namespace

MacAudioStrategyDecision resolveMacSoundStrategy(SoundStrategy configured,
                                                 bool hasOutputDevice) noexcept {
    return selectMacAudioStrategy(currentMacOsVersion(), configured, true, hasOutputDevice);
}

struct MacSoundPort::Impl {
    MacSoundSource source = MacSoundSource::System;
    std::mutex mutex;
    std::function<void()> changed;
    std::atomic<bool> alive{true};
    dispatch_queue_t listenerQueue = nullptr;
    AudioObjectPropertyListenerBlock defaultDeviceListener = nil;
    AudioObjectPropertyListenerBlock devicesListener = nil;
    std::shared_ptr<CaptureSession> capture;
    std::atomic<SoundStrategy> activeStrategy{SoundStrategy::VirtualSink};

    void signalChanged() {
        if (!alive.load(std::memory_order_acquire)) return;
        std::function<void()> cb;
        {
            const std::lock_guard<std::mutex> lock(mutex);
            cb = changed;
        }
        if (cb) cb();
    }

    void removeListeners() {
        AudioObjectPropertyListenerBlock defBlock = nil;
        AudioObjectPropertyListenerBlock devBlock = nil;
        dispatch_queue_t queue = nullptr;
        {
            const std::lock_guard<std::mutex> lock(mutex);
            defBlock = defaultDeviceListener;
            devBlock = devicesListener;
            queue = listenerQueue;
            defaultDeviceListener = nil;
            devicesListener = nil;
        }
        if (defBlock != nil && queue != nullptr) {
            const AudioObjectPropertyAddress addr = {
                kAudioHardwarePropertyDefaultOutputDevice,
                kAudioObjectPropertyScopeGlobal,
                kAudioObjectPropertyElementMain,
            };
            AudioObjectRemovePropertyListenerBlock(kAudioObjectSystemObject, &addr, queue,
                                                   defBlock);
        }
        if (devBlock != nil && queue != nullptr) {
            const AudioObjectPropertyAddress addr = {
                kAudioHardwarePropertyDevices,
                kAudioObjectPropertyScopeGlobal,
                kAudioObjectPropertyElementMain,
            };
            AudioObjectRemovePropertyListenerBlock(kAudioObjectSystemObject, &addr, queue,
                                                   devBlock);
        }
    }
};

MacSoundPort::MacSoundPort(MacSoundSource source) : impl_(std::make_shared<Impl>()) {
    impl_->source = source;
}

MacSoundPort::~MacSoundPort() {
    impl_->alive.store(false, std::memory_order_release);
    impl_->removeListeners();
    MacSoundPort::stop();
}

SoundSupport MacSoundPort::support() {
    if (impl_->source == MacSoundSource::Pattern) {
        SoundSupport out;
        out.reason = SoundReason::None;
        out.outputName = "Pattern Audio";
        out.virtualSinkSupported = true;
        out.virtualSinkAvailable = true;
        out.muteBreaksLoopback = false;
        out.strategyActive = impl_->activeStrategy.load(std::memory_order_acquire);
        out.periodMs = 5.0;
        return out;
    }
    if (@available(macOS 14.2, *)) {
        AudioDeviceID outputDevice = kAudioObjectUnknown;
        const OSStatus status = queryDefaultOutputDevice(outputDevice);
        if (status != noErr || outputDevice == kAudioObjectUnknown) {
            SoundSupport out;
            out.reason = SoundReason::NoOutput;
            out.detail = "no default audio output device";
            out.code = status;
            out.virtualSinkSupported = true;
            out.virtualSinkAvailable = false;
            out.muteBreaksLoopback = false;
            out.strategyActive = SoundStrategy::LoopbackShared;
            out.periodMs = 5.0;
            return out;
        }
        const std::string outputName =
            queryAudioObjectString(outputDevice, kAudioObjectPropertyName);
        SoundSupport out;
        out.reason = SoundReason::None;
        out.outputName = outputName;
        out.virtualSinkSupported = true;
        out.virtualSinkAvailable = true;
        out.muteBreaksLoopback = false;
        out.strategyActive = impl_->activeStrategy.load(std::memory_order_acquire);
        out.periodMs = 5.0;
        return out;
    }
    SoundSupport out;
    out.reason = SoundReason::NotOnThisSystem;
    out.detail = "System audio capture requires macOS 14.2 or later";
    out.virtualSinkSupported = false;
    out.virtualSinkAvailable = false;
    out.periodMs = 5.0;
    return out;
}

SoundStartResult MacSoundPort::start(ISoundSink& sink) {
    return start(SoundStart{SoundStrategy::Auto}, sink);
}

SoundStartResult MacSoundPort::start(const SoundStart& what, ISoundSink& sink) {
    stop();
    if (impl_->source == MacSoundSource::Pattern) {
        auto session = std::make_shared<CaptureSession>();
        session->resampler.configure(AUDIO_SAMPLE_RATE, PC_SOUND_CHANNELS, MAX_AUDIO_CHUNK_FRAMES);
        impl_->activeStrategy.store(SoundStrategy::LoopbackShared, std::memory_order_release);
        ISoundSink* const rawSink = &sink;
        session->worker = std::thread(runSoundWorker, session, rawSink);
        session->patternProducer = std::thread(runPatternProducer, session);
        impl_->capture = std::move(session);
        return {true, SoundReason::None, {}, 0};
    }
    if (@available(macOS 14.2, *)) {
        const MacAudioStrategyDecision decision = resolveMacSoundStrategy(what.strategy, true);
        auto session = std::make_shared<CaptureSession>();
        session->tapBehavior = decision.tapBehavior;
        SoundStartResult result;
        if (!openHalCapture(session, result)) return result;

        impl_->activeStrategy.store(decision.active, std::memory_order_release);
        ISoundSink* const rawSink = &sink;
        session->worker = std::thread(runSoundWorker, session, rawSink);
        impl_->capture = std::move(session);
        return {true, SoundReason::None, {}, 0};
    }
    return {false, SoundReason::NotOnThisSystem,
            "System audio capture requires macOS 14.2 or later", 0};
}

void MacSoundPort::stop() { teardownCaptureSession(impl_->capture); }

void MacSoundPort::setChangeCallback(std::function<void()> changed) {
    impl_->removeListeners();
    {
        const std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->changed = std::move(changed);
        if (!impl_->changed) return;
        if (impl_->listenerQueue == nullptr) {
            impl_->listenerQueue = dispatch_queue_create("com.tinkernorth.satellite.sound.watch",
                                                         DISPATCH_QUEUE_SERIAL);
        }
    }

    std::weak_ptr<Impl> weak = impl_;
    const AudioObjectPropertyListenerBlock block =
        ^(UInt32 /*inNumberAddresses*/, const AudioObjectPropertyAddress* /*inAddresses*/) {
          if (const std::shared_ptr<Impl> strong = weak.lock()) strong->signalChanged();
        };

    const AudioObjectPropertyAddress defAddr = {
        kAudioHardwarePropertyDefaultOutputDevice,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain,
    };
    const AudioObjectPropertyAddress devAddr = {
        kAudioHardwarePropertyDevices,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain,
    };

    const OSStatus st1 = AudioObjectAddPropertyListenerBlock(kAudioObjectSystemObject, &defAddr,
                                                             impl_->listenerQueue, block);
    const OSStatus st2 = AudioObjectAddPropertyListenerBlock(kAudioObjectSystemObject, &devAddr,
                                                             impl_->listenerQueue, block);

    const std::lock_guard<std::mutex> lock(impl_->mutex);
    if (st1 == noErr) impl_->defaultDeviceListener = block;
    if (st2 == noErr) impl_->devicesListener = block;
}

} // namespace satellite::screen

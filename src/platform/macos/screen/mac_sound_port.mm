// SPDX-License-Identifier: LGPL-3.0-or-later
#if !__has_feature(objc_arc)
#error "compile the Objective-C++ sources with -fobjc-arc"
#endif

#include "platform/macos/screen/mac_sound_port.h"

#include "adapters/screen/mac_sound_resampler.h"
#include "core/spsc_ring.h"
#include "net/timed_wake.h"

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
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

namespace satellite::screen {

namespace {

constexpr size_t MAX_AUDIO_CHUNK_FRAMES = 4096U;
constexpr size_t MAX_AUDIO_CHUNK_SAMPLES = MAX_AUDIO_CHUNK_FRAMES * PC_SOUND_CHANNELS;
constexpr size_t AUDIO_RING_CAPACITY = 64U;

struct CapturedChunk {
    std::array<float, MAX_AUDIO_CHUNK_SAMPLES> samples{};
    size_t frames = 0U;
    std::chrono::steady_clock::time_point capturedAt{};
};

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

AudioObjectID translateSelfPidToAudioObject() noexcept {
    pid_t pid = getpid();
    const AudioObjectPropertyAddress addr = {
        kAudioHardwarePropertyTranslatePIDToProcessObject,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain,
    };
    AudioObjectID processObj = kAudioObjectUnknown;
    UInt32 outSize = sizeof(AudioObjectID);
    const OSStatus status = AudioObjectGetPropertyData(kAudioObjectSystemObject, &addr, sizeof(pid),
                                                       &pid, &outSize, &processObj);
    return status == noErr ? processObj : kAudioObjectUnknown;
}

bool queryTapFormat(AudioObjectID tapId, AudioStreamBasicDescription& outAsbd) noexcept {
    const AudioObjectPropertyAddress addr = {
        kAudioTapPropertyFormat,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain,
    };
    UInt32 size = sizeof(AudioStreamBasicDescription);
    std::memset(&outAsbd, 0, sizeof(outAsbd));
    return AudioObjectGetPropertyData(tapId, &addr, 0U, nullptr, &size, &outAsbd) == noErr;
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
        const bool hasRight = list->mNumberBuffers >= 2U && list->mBuffers[1].mData != nullptr &&
                              list->mBuffers[1].mDataByteSize >= frames * bytesPerSample;
        if (isFloat) {
            const auto* const left = static_cast<const float*>(first.mData);
            const auto* const right =
                hasRight ? static_cast<const float*>(list->mBuffers[1].mData) : left;
            for (size_t i = 0U; i < frames; ++i) {
                dst[2U * i] = left[i];
                dst[2U * i + 1U] = right[i];
            }
        } else {
            const auto* const left = static_cast<const int16_t*>(first.mData);
            const auto* const right =
                hasRight ? static_cast<const int16_t*>(list->mBuffers[1].mData) : left;
            constexpr float INV_I16 = 1.0F / 32768.0F;
            for (size_t i = 0U; i < frames; ++i) {
                dst[2U * i] = static_cast<float>(left[i]) * INV_I16;
                dst[2U * i + 1U] = static_cast<float>(right[i]) * INV_I16;
            }
        }
        return frames;
    }

    const uint32_t channels = std::max(first.mNumberChannels, 1U);
    const size_t availFrames = first.mDataByteSize / (size_t{bytesPerSample} * channels);
    const size_t frames = std::min(availFrames, maxFrames);
    if (isFloat) {
        const auto* const src = static_cast<const float*>(first.mData);
        for (size_t i = 0U; i < frames; ++i) {
            const float* const frame = src + i * channels;
            dst[2U * i] = frame[0];
            dst[2U * i + 1U] = (channels >= 2U) ? frame[1] : frame[0];
        }
    } else {
        const auto* const src = static_cast<const int16_t*>(first.mData);
        constexpr float INV_I16 = 1.0F / 32768.0F;
        for (size_t i = 0U; i < frames; ++i) {
            const int16_t* const frame = src + i * channels;
            dst[2U * i] = static_cast<float>(frame[0]) * INV_I16;
            dst[2U * i + 1U] = static_cast<float>((channels >= 2U) ? frame[1] : frame[0]) * INV_I16;
        }
    }
    return frames;
}

struct CaptureSession {
    AudioObjectID tapId = kAudioObjectUnknown;
    AudioDeviceID aggregateId = kAudioObjectUnknown;
    AudioDeviceIOProcID ioProcId = nullptr;
    AudioStreamBasicDescription format{};
    satellite::SpscRing<CapturedChunk, AUDIO_RING_CAPACITY> ring;
    satellite::TimedWake wake;
    std::atomic<bool> stopping{false};
    MacSoundResampler resampler;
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

void runSoundWorker(CaptureSession* session, ISoundSink* sink) noexcept {
    while (!session->stopping.load(std::memory_order_acquire)) {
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
        if (!drained) session->wake.wait(std::nullopt);
    }
}

void teardownCaptureSession(std::unique_ptr<CaptureSession>& session) {
    if (!session) return;
    session->stopping.store(true, std::memory_order_release);
    if (session->aggregateId != kAudioObjectUnknown && session->ioProcId != nullptr) {
        AudioDeviceStop(session->aggregateId, session->ioProcId);
        AudioDeviceDestroyIOProcID(session->aggregateId, session->ioProcId);
        session->ioProcId = nullptr;
    }
    if (session->aggregateId != kAudioObjectUnknown) {
        AudioHardwareDestroyAggregateDevice(session->aggregateId);
        session->aggregateId = kAudioObjectUnknown;
    }
    if (session->tapId != kAudioObjectUnknown) {
        AudioHardwareDestroyProcessTap(session->tapId);
        session->tapId = kAudioObjectUnknown;
    }
    session->wake.notify();
    if (session->worker.joinable()) session->worker.join();
    session.reset();
}

} // namespace

struct MacSoundPort::Impl {
    std::mutex mutex;
    std::function<void()> changed;
    std::atomic<bool> alive{true};
    dispatch_queue_t listenerQueue = nullptr;
    AudioObjectPropertyListenerBlock defaultDeviceListener = nil;
    AudioObjectPropertyListenerBlock devicesListener = nil;
    std::unique_ptr<CaptureSession> capture;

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

MacSoundPort::MacSoundPort() : impl_(std::make_shared<Impl>()) {}

MacSoundPort::~MacSoundPort() {
    impl_->alive.store(false, std::memory_order_release);
    impl_->removeListeners();
    MacSoundPort::stop();
}

SoundSupport MacSoundPort::support() {
    AudioDeviceID outputDevice = kAudioObjectUnknown;
    const OSStatus status = queryDefaultOutputDevice(outputDevice);
    if (status != noErr || outputDevice == kAudioObjectUnknown) {
        return {SoundReason::NoOutput, "no default audio output device", status, {}};
    }
    const std::string outputName = queryAudioObjectString(outputDevice, kAudioObjectPropertyName);
    return {SoundReason::None, {}, 0, outputName};
}

SoundStartResult MacSoundPort::start(ISoundSink& sink) {
    stop();
    @autoreleasepool {
        AudioDeviceID outputDevice = kAudioObjectUnknown;
        const OSStatus outStatus = queryDefaultOutputDevice(outputDevice);
        if (outStatus != noErr || outputDevice == kAudioObjectUnknown) {
            return {false, SoundReason::NoOutput, "no default audio output device", outStatus};
        }
        const std::string outputUid =
            queryAudioObjectString(outputDevice, kAudioDevicePropertyDeviceUID);
        if (outputUid.empty()) {
            return {false, SoundReason::NoOutput, "default audio output has no UID", 0};
        }

        auto session = std::make_unique<CaptureSession>();
        const AudioObjectID selfProc = translateSelfPidToAudioObject();
        NSArray<NSNumber*>* const excluded =
            (selfProc != kAudioObjectUnknown) ? @[ @(selfProc) ] : @[];
        CATapDescription* const tapDesc =
            [[CATapDescription alloc] initStereoGlobalTapButExcludeProcesses:excluded];
        tapDesc.UUID = [NSUUID UUID];
        tapDesc.name = @"Satellite System Audio Tap";
        tapDesc.muteBehavior = CATapUnmuted;
        tapDesc.privateTap = YES;

        const OSStatus tapStatus = AudioHardwareCreateProcessTap(tapDesc, &session->tapId);
        if (tapStatus != noErr || session->tapId == kAudioObjectUnknown) {
            return {false, mapCoreAudioReason(tapStatus), "AudioHardwareCreateProcessTap failed",
                    tapStatus};
        }

        const std::string tapUid = queryAudioObjectString(session->tapId, kAudioTapPropertyUID);
        AudioStreamBasicDescription tapFormat{};
        const bool hasTapFormat = queryTapFormat(session->tapId, tapFormat);

        NSString* const nsOutputUid = [NSString stringWithUTF8String:outputUid.c_str()];
        NSString* const nsTapUid = tapUid.empty() ? [tapDesc.UUID UUIDString]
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
            teardownCaptureSession(session);
            return {false, mapCoreAudioReason(aggStatus),
                    "AudioHardwareCreateAggregateDevice failed", aggStatus};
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
        if (!session->resampler.configure(inputRate, PC_SOUND_CHANNELS, MAX_AUDIO_CHUNK_FRAMES)) {
            teardownCaptureSession(session);
            return {false, SoundReason::CaptureFailed, "resampler configure failed", 0};
        }

        const OSStatus ioStatus = AudioDeviceCreateIOProcID(session->aggregateId, macSoundIoProc,
                                                            session.get(), &session->ioProcId);
        if (ioStatus != noErr || session->ioProcId == nullptr) {
            teardownCaptureSession(session);
            return {false, mapCoreAudioReason(ioStatus), "AudioDeviceCreateIOProcID failed",
                    ioStatus};
        }

        CaptureSession* const rawSession = session.get();
        ISoundSink* const rawSink = &sink;
        session->worker = std::thread(runSoundWorker, rawSession, rawSink);

        const OSStatus startStatus = AudioDeviceStart(session->aggregateId, session->ioProcId);
        if (startStatus != noErr) {
            teardownCaptureSession(session);
            return {false, mapCoreAudioReason(startStatus), "AudioDeviceStart failed", startStatus};
        }

        impl_->capture = std::move(session);
        return {true, SoundReason::None, {}, 0};
    }
}

void MacSoundPort::stop() { teardownCaptureSession(impl_->capture); }

void MacSoundPort::setChangeCallback(std::function<void()> changed) {
    impl_->removeListeners();
    {
        const std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->changed = std::move(changed);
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

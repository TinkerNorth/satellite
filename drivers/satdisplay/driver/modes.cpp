// SPDX-License-Identifier: MIT
#include "driver/modes.h"

#include "core/modes.h"

namespace satdisplay::driver {

namespace {

constexpr UINT32 VIDEO_STANDARD_UNSET = 255;

DISPLAYCONFIG_VIDEO_SIGNAL_INFO signalOf(const WireMode& mode, const bool monitorMode) {
    const SignalTiming timing = signalTimingOf(mode);
    DISPLAYCONFIG_VIDEO_SIGNAL_INFO signal{};
    signal.pixelRate = timing.pixelRate;
    signal.activeSize = {timing.width, timing.height};
    signal.totalSize = {timing.width, timing.height};
    signal.vSyncFreq = {timing.verticalRate.numerator, timing.verticalRate.denominator};
    signal.hSyncFreq = {timing.horizontalRate.numerator, timing.horizontalRate.denominator};
    signal.AdditionalSignalInfo.videoStandard = VIDEO_STANDARD_UNSET;
    signal.AdditionalSignalInfo.vSyncFreqDivider = monitorMode ? 0 : 1;
    signal.scanLineOrdering = DISPLAYCONFIG_SCANLINE_ORDERING_PROGRESSIVE;
    return signal;
}

IDDCX_BITS_PER_COMPONENT rgbBitsFor(const DisplaySpec& spec) {
    if (spec.hdr10 || spec.wideColor) {
        return IDDCX_BITS_PER_COMPONENT_8 | IDDCX_BITS_PER_COMPONENT_10;
    }
    return IDDCX_BITS_PER_COMPONENT_8;
}

} // namespace

NTSTATUS fillMonitorModes(const DisplaySpec& spec, const UINT capacity,
                          IDDCX_MONITOR_MODE* const modes, UINT& count, UINT& preferred) {
    count = spec.modeCount;
    preferred = 0;
    if (capacity == 0) { return STATUS_SUCCESS; }
    if (modes == nullptr || capacity < spec.modeCount) { return STATUS_BUFFER_TOO_SMALL; }
    for (UINT index = 0; index < spec.modeCount; ++index) {
        IDDCX_MONITOR_MODE& mode = modes[index];
        mode = IDDCX_MONITOR_MODE{};
        mode.Size = sizeof(mode);
        mode.Origin = IDDCX_MONITOR_MODE_ORIGIN_MONITORDESCRIPTOR;
        mode.MonitorVideoSignalInfo = signalOf(spec.modes[index], true);
    }
    return STATUS_SUCCESS;
}

NTSTATUS fillMonitorModes2(const DisplaySpec& spec, const UINT capacity,
                           IDDCX_MONITOR_MODE2* const modes, UINT& count, UINT& preferred) {
    count = spec.modeCount;
    preferred = 0;
    if (capacity == 0) { return STATUS_SUCCESS; }
    if (modes == nullptr || capacity < spec.modeCount) { return STATUS_BUFFER_TOO_SMALL; }
    const IDDCX_BITS_PER_COMPONENT rgbBits = rgbBitsFor(spec);
    for (UINT index = 0; index < spec.modeCount; ++index) {
        IDDCX_MONITOR_MODE2& mode = modes[index];
        mode = IDDCX_MONITOR_MODE2{};
        mode.Size = sizeof(mode);
        mode.Origin = IDDCX_MONITOR_MODE_ORIGIN_MONITORDESCRIPTOR;
        mode.MonitorVideoSignalInfo = signalOf(spec.modes[index], true);
        mode.BitsPerComponent.Rgb = rgbBits;
    }
    return STATUS_SUCCESS;
}

NTSTATUS fillTargetModes(const DisplaySpec& spec, const UINT capacity,
                         IDDCX_TARGET_MODE* const modes, UINT& count) {
    count = spec.modeCount;
    if (capacity == 0) { return STATUS_SUCCESS; }
    if (modes == nullptr || capacity < spec.modeCount) { return STATUS_BUFFER_TOO_SMALL; }
    for (UINT index = 0; index < spec.modeCount; ++index) {
        IDDCX_TARGET_MODE& mode = modes[index];
        mode = IDDCX_TARGET_MODE{};
        mode.Size = sizeof(mode);
        mode.TargetVideoSignalInfo.targetVideoSignalInfo = signalOf(spec.modes[index], false);
    }
    return STATUS_SUCCESS;
}

NTSTATUS fillTargetModes2(const DisplaySpec& spec, const UINT capacity,
                          IDDCX_TARGET_MODE2* const modes, UINT& count) {
    count = spec.modeCount;
    if (capacity == 0) { return STATUS_SUCCESS; }
    if (modes == nullptr || capacity < spec.modeCount) { return STATUS_BUFFER_TOO_SMALL; }
    const IDDCX_BITS_PER_COMPONENT rgbBits = rgbBitsFor(spec);
    for (UINT index = 0; index < spec.modeCount; ++index) {
        IDDCX_TARGET_MODE2& mode = modes[index];
        mode = IDDCX_TARGET_MODE2{};
        mode.Size = sizeof(mode);
        mode.TargetVideoSignalInfo.targetVideoSignalInfo = signalOf(spec.modes[index], false);
        mode.BitsPerComponent.Rgb = rgbBits;
    }
    return STATUS_SUCCESS;
}

} // namespace satdisplay::driver

// SPDX-License-Identifier: LGPL-3.0-or-later

// Virtual monitor arrival/departure, synthetic per-client 256-byte EDID with
// CTA-861 HDR Static Metadata block, IddCx 1.9/1.10 target mode publication
// (up to 4K@240Hz / 1000Hz respecting OS build limits + 10-bit PQ HDR10), and
// swap-chain + hardware-cursor binding for SatelliteVDisplay.dll.
#include "DeviceContext.h"
#include "HardwareCursor.h"
#include "SharedMemoryBridge.h"
#include "SwapChain.h"

#include <algorithm>
#include <array>
#include <cstring>

namespace satellite::vdisplay {

namespace {

uint8_t computeEdidChecksum(const uint8_t* block128) noexcept {
    uint32_t sum = 0U;
    for (size_t i = 0U; i < 127U; ++i) sum += block128[i];
    return static_cast<uint8_t>((256U - (sum & 0xFFU)) & 0xFFU);
}

void fillDisplayConfigSignal(DISPLAYCONFIG_VIDEO_SIGNAL_INFO& sig, uint32_t width, uint32_t height,
                             uint32_t refreshHz) noexcept {
    sig = {};
    sig.activeSize.cx = width;
    sig.activeSize.cy = height;
    // Minimal CVT-RBv2 blanking margins so high refresh rates (240..1000 Hz)
    // keep horizontal scan frequency as low as possible for pre-24H2 DWM.
    sig.totalSize.cx = width + 80U;
    sig.totalSize.cy = height + 16U;
    sig.hSyncFreq.Numerator = refreshHz * sig.totalSize.cy;
    sig.hSyncFreq.Denominator = 1U;
    sig.vSyncFreq.Numerator = refreshHz;
    sig.vSyncFreq.Denominator = 1U;
    sig.pixelRate =
        static_cast<UINT64>(sig.totalSize.cx) * sig.totalSize.cy * static_cast<UINT64>(refreshHz);
    // D3DKMDT_VSS_OTHER = 255 (standard indirect display custom CVT-RBv2 timing).
    constexpr UINT32 VIDEO_STANDARD_OTHER = 255U;
    sig.AdditionalSignalInfo.vSyncFreqDivider = 0U;
    sig.AdditionalSignalInfo.videoStandard = VIDEO_STANDARD_OTHER;
    sig.scanLineOrdering = DISPLAYCONFIG_SCANLINE_ORDERING_PROGRESSIVE;
}

IDDCX_TARGET_MODE2 makeTargetMode2(uint32_t width, uint32_t height, uint32_t refreshHz,
                                   bool hdr10) noexcept {
    IDDCX_TARGET_MODE2 mode{};
    mode.Size = sizeof(mode);
    fillDisplayConfigSignal(mode.TargetVideoSignalInfo.targetVideoSignalInfo, width, height,
                            refreshHz);
    mode.BitsPerComponent.Rgb = IDDCX_BITS_PER_COMPONENT_8;
    if (hdr10) {
        mode.BitsPerComponent.Rgb =
            static_cast<IDDCX_BITS_PER_COMPONENT>(static_cast<UINT>(IDDCX_BITS_PER_COMPONENT_8) |
                                                  static_cast<UINT>(IDDCX_BITS_PER_COMPONENT_10));
    }
    return mode;
}

std::vector<IDDCX_TARGET_MODE2> buildTargetModes(const DeviceContext* ctx) {
    std::vector<IDDCX_TARGET_MODE2> modes;
    if (ctx == nullptr) return modes;

    const bool hdr10Capable =
        (ctx->activeSpec.hdr10 != 0U) &&
        ((ctx->capabilitiesMask & satellite::screen::VDISPLAY_CAP_HDR10) != 0U);
    const uint32_t osBuild = ctx->osBuildNumber;

    const auto addMode = [&](uint32_t w, uint32_t h, uint32_t hz) {
        const uint32_t ceiling = satellite::screen::computeVirtualRefreshCeilingHz(
            satellite::screen::HostPlatform::Windows,
            satellite::screen::VirtualDisplayDriverId::Satellite, h, osBuild);
        const uint32_t clampedHz = std::clamp(hz, 30U, std::max(ceiling, 60U));
        for (const auto& existing : modes) {
            if (existing.TargetVideoSignalInfo.targetVideoSignalInfo.activeSize.cx == w &&
                existing.TargetVideoSignalInfo.targetVideoSignalInfo.activeSize.cy == h &&
                existing.TargetVideoSignalInfo.targetVideoSignalInfo.vSyncFreq.Numerator ==
                    clampedHz) {
                return;
            }
        }
        modes.push_back(makeTargetMode2(w, h, clampedHz, hdr10Capable));
    };

    // 1. Primary requested client mode first (exact WxH@virtualRefreshHz).
    const uint32_t reqW = std::max(ctx->activeSpec.width, satellite::screen::VDISPLAY_MIN_WIDTH);
    const uint32_t reqH = std::max(ctx->activeSpec.height, satellite::screen::VDISPLAY_MIN_HEIGHT);
    const uint32_t reqHz = std::max(ctx->activeSpec.refreshHz, 60U);
    addMode(reqW, reqH, reqHz);
    if (reqHz != 60U) addMode(reqW, reqH, 60U);

    // 2. Standard fallback / high-refresh modes up to 4K@240Hz / 1000Hz (clamped by OS build).
    constexpr uint32_t STANDARD_MODES[][3] = {
        {3840U, 2160U, 240U}, {3840U, 2160U, 120U}, {3840U, 2160U, 60U},  {2560U, 1440U, 240U},
        {2560U, 1440U, 120U}, {2560U, 1440U, 60U},  {1920U, 1080U, 240U}, {1920U, 1080U, 120U},
        {1920U, 1080U, 60U},  {1280U, 720U, 60U},
    };
    for (const auto& m : STANDARD_MODES) { addMode(m[0], m[1], m[2]); }
    return modes;
}

} // namespace

std::array<uint8_t, 256> buildSyntheticEdid(const VDisplayMonitorSpecRequest& spec) noexcept {
    std::array<uint8_t, 256> edid{};

    // --- Block 0: VESA EDID 1.4 Base Block ---
    constexpr uint8_t HEADER[8] = {0x00U, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0x00U};
    std::memcpy(edid.data(), HEADER, sizeof(HEADER));

    // Manufacturer ID "SAT" (S=19, A=1, T=20 -> 0x4C34 big-endian)
    edid[8] = 0x4CU;
    edid[9] = 0x34U;
    // Product code (little-endian): per-client stable identity (0x5600 | slot)
    const uint16_t productId =
        spec.clientProductId != 0U
            ? spec.clientProductId
            : satellite::screen::vdisplayEdidProductId(spec.clientIdentitySlot);
    edid[10] = static_cast<uint8_t>(productId & 0xFFU);
    edid[11] = static_cast<uint8_t>((productId >> 8U) & 0xFFU);
    // 32-bit serial number (little-endian): per-client stable identity (0x53415400 | slot)
    const uint32_t serial = spec.clientSerial != 0U
                                ? spec.clientSerial
                                : satellite::screen::vdisplayEdidSerial(spec.clientIdentitySlot);
    edid[12] = static_cast<uint8_t>(serial & 0xFFU);
    edid[13] = static_cast<uint8_t>((serial >> 8U) & 0xFFU);
    edid[14] = static_cast<uint8_t>((serial >> 16U) & 0xFFU);
    edid[15] = static_cast<uint8_t>((serial >> 24U) & 0xFFU);

    edid[16] = 1U;  // Manufacture week
    edid[17] = 36U; // Manufacture year: 1990 + 36 = 2026
    edid[18] = 1U;  // EDID 1.4
    edid[19] = 4U;
    // Digital input, 10 bits per primary color when HDR10, DisplayPort interface.
    edid[20] = spec.hdr10 != 0U ? 0xB5U : 0xA5U;
    edid[21] = 60U;   // Horizontal screen size (cm)
    edid[22] = 34U;   // Vertical screen size (cm)
    edid[23] = 120U;  // Gamma 2.2
    edid[24] = 0x0AU; // RGB 4:4:4, preferred timing mode includes native pixel format

    // BT.2020 chromaticity coordinates when HDR10, else sRGB/BT.709.
    if (spec.hdr10 != 0U) {
        edid[25] = 0xEEU;
        edid[26] = 0x91U;
        edid[27] = 0xB5U;
        edid[28] = 0x4AU;
        edid[29] = 0x2CU;
        edid[30] = 0xCCU;
        edid[31] = 0x21U;
        edid[32] = 0x0CU;
        edid[33] = 0x50U;
        edid[34] = 0x54U;
    } else {
        edid[25] = 0xEEU;
        edid[26] = 0x91U;
        edid[27] = 0xA3U;
        edid[28] = 0x54U;
        edid[29] = 0x4CU;
        edid[30] = 0x99U;
        edid[31] = 0x26U;
        edid[32] = 0x0FU;
        edid[33] = 0x50U;
        edid[34] = 0x54U;
    }

    // Detailed Timing Descriptor #1 (1920x1080@60 nominal baseline for EDID parsers).
    const uint32_t dtdW = std::min(std::max(spec.width, 640U), 4095U);
    const uint32_t dtdH = std::min(std::max(spec.height, 360U), 4095U);
    const uint32_t dtdBlankH = 80U;
    const uint32_t dtdBlankV = 16U;
    const uint64_t pixClk10k = std::min<uint64_t>(
        (static_cast<uint64_t>(dtdW + dtdBlankH) * (dtdH + dtdBlankV) * 60ULL) / 10000ULL,
        65535ULL);
    uint8_t* dtd = edid.data() + 54;
    dtd[0] = static_cast<uint8_t>(pixClk10k & 0xFFU);
    dtd[1] = static_cast<uint8_t>((pixClk10k >> 8U) & 0xFFU);
    dtd[2] = static_cast<uint8_t>(dtdW & 0xFFU);
    dtd[3] = static_cast<uint8_t>(dtdBlankH & 0xFFU);
    dtd[4] = static_cast<uint8_t>(((dtdW >> 4U) & 0xF0U) | ((dtdBlankH >> 8U) & 0x0FU));
    dtd[5] = static_cast<uint8_t>(dtdH & 0xFFU);
    dtd[6] = static_cast<uint8_t>(dtdBlankV & 0xFFU);
    dtd[7] = static_cast<uint8_t>(((dtdH >> 4U) & 0xF0U) | ((dtdBlankV >> 8U) & 0x0FU));
    dtd[8] = 16U;
    dtd[9] = 32U;
    dtd[10] = 0x35U;
    dtd[11] = 0x00U;
    dtd[12] = 0x58U;
    dtd[13] = 0x54U;
    dtd[14] = 0x21U;
    dtd[17] = 0x1EU;

    // Monitor Name Descriptor at offset 72: "SatelliteVD"
    uint8_t* nameDesc = edid.data() + 72;
    nameDesc[3] = 0xFCU;
    constexpr char NAME_TEXT[13] = {'S', 'a', 't', 'e', 'l',  'l', 'i',
                                    't', 'e', 'V', 'D', '\n', ' '};
    std::memcpy(nameDesc + 5, NAME_TEXT, sizeof(NAME_TEXT));

    // Display Range Limits Descriptor at offset 90 (24..1000 Hz capable).
    uint8_t* rangeDesc = edid.data() + 90;
    rangeDesc[3] = 0xFDU;
    rangeDesc[5] = 24U;  // min V-rate
    rangeDesc[6] = 255U; // max V-rate (EDID 8-bit ceiling; IddCx target modes supply higher)
    rangeDesc[7] = 15U;  // min H-rate kHz
    rangeDesc[8] = 255U; // max H-rate kHz
    rangeDesc[9] = 255U; // max pixel clock / 10 MHz
    rangeDesc[10] = 0x00U;

    // Dummy descriptor at offset 108.
    edid[111] = 0x10U;
    edid[126] = 1U; // 1 CTA-861 extension block follows
    edid[127] = computeEdidChecksum(edid.data());

    // --- Block 1: CTA-861-G Extension Block (Colorimetry + HDR Static Metadata) ---
    uint8_t* ext = edid.data() + 128;
    ext[0] = 0x02U; // CTA-861 extension tag
    ext[1] = 0x03U; // Revision 3
    ext[3] = 0x00U; // Basic support flags

    size_t pos = 4U;
    // Colorimetry Data Block (Extended Tag 0x05): BT.2020 RGB + YCbCr
    ext[pos++] = 0xE3U;                            // Extended tag block, length 3
    ext[pos++] = 0x05U;                            // Colorimetry
    ext[pos++] = spec.hdr10 != 0U ? 0xC0U : 0x00U; // BT2020_RGB | BT2020_YCC
    ext[pos++] = 0x00U;

    if (spec.hdr10 != 0U) {
        // HDR Static Metadata Data Block (Extended Tag 0x06): SDR + SMPTE ST 2084 PQ
        ext[pos++] = 0xE6U; // Extended tag block, length 6
        ext[pos++] = 0x06U; // HDR Static Metadata
        ext[pos++] = 0x05U; // EOTF: Traditional SDR (bit0) + SMPTE ST 2084 PQ (bit2)
        ext[pos++] = 0x01U; // Static Metadata Type 1 supported
        ext[pos++] = 0x8EU; // Desired max luminance (~1000 nits)
        ext[pos++] = 0x76U; // Desired max frame-average luminance (~400 nits)
        ext[pos++] = 0x00U; // Desired min luminance (~0.005 nits)
    }

    ext[2] = static_cast<uint8_t>(pos); // DTD start offset
    ext[127] = computeEdidChecksum(ext);
    return edid;
}

NTSTATUS createVirtualMonitor(DeviceContext* ctx, const VDisplayMonitorSpecRequest& spec) noexcept {
    if (ctx == nullptr || ctx->adapter == nullptr) return STATUS_INVALID_DEVICE_STATE;
    if (ctx->monitor != nullptr) { return updateVirtualMonitorMode(ctx, spec); }

    ctx->activeSpec = spec;
    std::array<uint8_t, 256> edid = buildSyntheticEdid(spec);

    IDDCX_MONITOR_INFO monInfo{};
    monInfo.Size = sizeof(monInfo);
    monInfo.MonitorType = DISPLAYCONFIG_OUTPUT_TECHNOLOGY_DISPLAYPORT_EXTERNAL;
    monInfo.ConnectorIndex = 0U;
    monInfo.MonitorDescription.Size = sizeof(monInfo.MonitorDescription);
    monInfo.MonitorDescription.Type = IDDCX_MONITOR_DESCRIPTION_TYPE_EDID;
    monInfo.MonitorDescription.DataSize = static_cast<UINT>(edid.size());
    monInfo.MonitorDescription.pData = edid.data();
    // Deterministic per-client container GUID derived from clientIdentitySlot.
    monInfo.MonitorContainerId = {
        0x53415456U,
        static_cast<uint16_t>(0x5600U | spec.clientIdentitySlot),
        0x4D4FU,
        {0x53U, 0x41U, 0x54U, 0x56U, 0x44U, 0x00U, 0x00U, spec.clientIdentitySlot}};

    WDF_OBJECT_ATTRIBUTES monAttrs;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&monAttrs, SatelliteMonitorContext);

    IDARG_IN_MONITORCREATE createIn{};
    createIn.ObjectAttributes = &monAttrs;
    createIn.pMonitorInfo = &monInfo;

    IDARG_OUT_MONITORCREATE createOut{};
    NTSTATUS status = IddCxMonitorCreate(ctx->adapter, &createIn, &createOut);
    if (!NT_SUCCESS(status)) return status;

    MonitorContext* monCtx = getMonitorContext(createOut.MonitorObject);
    if (monCtx != nullptr) {
        monCtx->deviceCtx = ctx;
        monCtx->connectorIndex = 0U;
    }

    IDARG_OUT_MONITORARRIVAL arrivalOut{};
    status = IddCxMonitorArrival(createOut.MonitorObject, &arrivalOut);
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(createOut.MonitorObject);
        return status;
    }

    ctx->monitor = createOut.MonitorObject;
    ctx->monitorConnected.store(true, std::memory_order_release);

    // Enable hardware cursor channel immediately after arrival. Signals
    // ctx->cursorDirtyEvent directly without touching ctx->swapChain.
    ctx->cursor = std::make_unique<HardwareCursorChannel>(ctx, ctx->cursorDirtyEvent);
    ctx->cursor->setSeparateChannel(spec.cursorSeparate != 0U);
    (void)ctx->cursor->start(ctx->monitor);
    return STATUS_SUCCESS;
}

NTSTATUS updateVirtualMonitorMode(DeviceContext* ctx,
                                  const VDisplayMonitorSpecRequest& spec) noexcept {
    if (ctx == nullptr || ctx->monitor == nullptr) return STATUS_INVALID_DEVICE_STATE;
    ctx->activeSpec = spec;
    if (ctx->cursor) { ctx->cursor->setSeparateChannel(spec.cursorSeparate != 0U); }

    std::vector<IDDCX_TARGET_MODE2> modes = buildTargetModes(ctx);
    if (modes.empty()) return STATUS_INVALID_PARAMETER;

    IDARG_IN_UPDATEMODES2 updateIn{};
    updateIn.Reason = IDDCX_UPDATE_REASON_OTHER;
    updateIn.TargetModeCount = static_cast<UINT>(modes.size());
    updateIn.pTargetModes = modes.data();
    return IddCxMonitorUpdateModes2(ctx->monitor, &updateIn);
}

void departVirtualMonitor(DeviceContext* ctx) noexcept {
    if (ctx == nullptr) return;
    // Detach members under lifecycleMtx and release the lock BEFORE stopping
    // worker threads or calling IddCxMonitorDeparture (which may synchronously
    // re-enter onMonitorUnassignSwapChain on the same thread).
    std::unique_ptr<SwapChainProcessor> sc;
    std::unique_ptr<HardwareCursorChannel> cur;
    IDDCX_MONITOR mon = nullptr;
    {
        std::lock_guard<std::mutex> lock(ctx->lifecycleMtx);
        sc = std::move(ctx->swapChain);
        cur = std::move(ctx->cursor);
        mon = ctx->monitor;
        ctx->monitor = nullptr;
        ctx->monitorConnected.store(false, std::memory_order_release);
    }
    if (sc) {
        sc->stop();
        sc.reset();
    }
    if (cur) {
        cur->stop();
        cur.reset();
    }
    if (mon != nullptr) { (void)IddCxMonitorDeparture(mon); }
}

NTSTATUS onParseMonitorDescription2(_In_ const IDARG_IN_PARSEMONITORDESCRIPTION2* pInArgs,
                                    _Out_ IDARG_OUT_PARSEMONITORDESCRIPTION* pOutArgs) {
    if (pInArgs == nullptr || pOutArgs == nullptr) return STATUS_INVALID_PARAMETER;
    pOutArgs->MonitorModeBufferOutputCount = 0U;
    pOutArgs->PreferredMonitorModeIdx = NO_PREFERRED_MODE;

    IDDCX_MONITOR_MODE2 preferred{};
    preferred.Size = sizeof(preferred);
    preferred.Origin = IDDCX_MONITOR_MODE_ORIGIN_MONITORDESCRIPTOR;
    fillDisplayConfigSignal(preferred.MonitorVideoSignalInfo, 1920U, 1080U, 60U);
    preferred.BitsPerComponent.Rgb =
        static_cast<IDDCX_BITS_PER_COMPONENT>(static_cast<UINT>(IDDCX_BITS_PER_COMPONENT_8) |
                                              static_cast<UINT>(IDDCX_BITS_PER_COMPONENT_10));

    if (pInArgs->MonitorModeBufferInputCount == 0U) {
        pOutArgs->MonitorModeBufferOutputCount = 1U;
        return STATUS_SUCCESS;
    }
    if (pInArgs->pMonitorModes != nullptr) {
        pInArgs->pMonitorModes[0] = preferred;
        pOutArgs->MonitorModeBufferOutputCount = 1U;
        pOutArgs->PreferredMonitorModeIdx = 0U;
        return STATUS_SUCCESS;
    }
    return STATUS_INVALID_PARAMETER;
}

NTSTATUS onMonitorGetDefaultDescriptionModes(
    _In_ IDDCX_MONITOR monitorObject, _In_ const IDARG_IN_GETDEFAULTDESCRIPTIONMODES* pInArgs,
    _Out_ IDARG_OUT_GETDEFAULTDESCRIPTIONMODES* pOutArgs) {
    if (pInArgs == nullptr || pOutArgs == nullptr) return STATUS_INVALID_PARAMETER;
    MonitorContext* monCtx = getMonitorContext(monitorObject);
    const uint32_t w = (monCtx != nullptr && monCtx->deviceCtx != nullptr &&
                        monCtx->deviceCtx->activeSpec.width >= 640U)
                           ? monCtx->deviceCtx->activeSpec.width
                           : 1920U;
    const uint32_t h = (monCtx != nullptr && monCtx->deviceCtx != nullptr &&
                        monCtx->deviceCtx->activeSpec.height >= 360U)
                           ? monCtx->deviceCtx->activeSpec.height
                           : 1080U;
    const uint32_t hz = (monCtx != nullptr && monCtx->deviceCtx != nullptr &&
                         monCtx->deviceCtx->activeSpec.refreshHz >= 30U)
                            ? monCtx->deviceCtx->activeSpec.refreshHz
                            : 60U;

    pOutArgs->DefaultMonitorModeBufferOutputCount = 1U;
    pOutArgs->PreferredMonitorModeIdx = 0U;
    if (pInArgs->DefaultMonitorModeBufferInputCount == 0U) return STATUS_SUCCESS;
    if (pInArgs->pDefaultMonitorModes == nullptr) return STATUS_INVALID_PARAMETER;

    IDDCX_MONITOR_MODE mode{};
    mode.Size = sizeof(mode);
    mode.Origin = IDDCX_MONITOR_MODE_ORIGIN_DRIVER;
    fillDisplayConfigSignal(mode.MonitorVideoSignalInfo, w, h, hz);
    pInArgs->pDefaultMonitorModes[0] = mode;
    return STATUS_SUCCESS;
}

NTSTATUS onMonitorQueryTargetModes2(_In_ IDDCX_MONITOR monitorObject,
                                    _In_ const IDARG_IN_QUERYTARGETMODES2* pInArgs,
                                    _Out_ IDARG_OUT_QUERYTARGETMODES* pOutArgs) {
    if (pInArgs == nullptr || pOutArgs == nullptr) return STATUS_INVALID_PARAMETER;
    MonitorContext* monCtx = getMonitorContext(monitorObject);
    if (monCtx == nullptr || monCtx->deviceCtx == nullptr) return STATUS_INVALID_DEVICE_STATE;

    const std::vector<IDDCX_TARGET_MODE2> modes = buildTargetModes(monCtx->deviceCtx);
    pOutArgs->TargetModeBufferOutputCount = static_cast<UINT>(modes.size());
    if (pInArgs->TargetModeBufferInputCount == 0U) return STATUS_SUCCESS;
    if (pInArgs->pTargetModes == nullptr || pInArgs->TargetModeBufferInputCount < modes.size()) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    std::memcpy(pInArgs->pTargetModes, modes.data(), modes.size() * sizeof(IDDCX_TARGET_MODE2));
    return STATUS_SUCCESS;
}

NTSTATUS onMonitorAssignSwapChain(_In_ IDDCX_MONITOR monitorObject,
                                  _In_ const IDARG_IN_SETSWAPCHAIN* pInArgs) {
    if (pInArgs == nullptr) return STATUS_INVALID_PARAMETER;
    MonitorContext* monCtx = getMonitorContext(monitorObject);
    if (monCtx == nullptr || monCtx->deviceCtx == nullptr) return STATUS_INVALID_DEVICE_STATE;
    DeviceContext* ctx = monCtx->deviceCtx;

    std::unique_ptr<SwapChainProcessor> oldSc;
    {
        std::lock_guard<std::mutex> lock(ctx->lifecycleMtx);
        oldSc = std::move(ctx->swapChain);
    }
    if (oldSc) {
        oldSc->stop();
        oldSc.reset();
    }

    auto nextSc = std::make_unique<SwapChainProcessor>(
        ctx, pInArgs->hSwapChain, pInArgs->hNextSurfaceAvailable, ctx->cursorDirtyEvent);
    const NTSTATUS st = nextSc->start();
    if (!NT_SUCCESS(st)) return st;

    std::lock_guard<std::mutex> lock(ctx->lifecycleMtx);
    ctx->swapChain = std::move(nextSc);
    return STATUS_SUCCESS;
}

NTSTATUS onMonitorUnassignSwapChain(_In_ IDDCX_MONITOR monitorObject) {
    MonitorContext* monCtx = getMonitorContext(monitorObject);
    if (monCtx == nullptr || monCtx->deviceCtx == nullptr) return STATUS_SUCCESS;
    DeviceContext* ctx = monCtx->deviceCtx;

    std::unique_ptr<SwapChainProcessor> oldSc;
    {
        std::lock_guard<std::mutex> lock(ctx->lifecycleMtx);
        oldSc = std::move(ctx->swapChain);
    }
    if (oldSc) {
        oldSc->stop();
        oldSc.reset();
    }
    return STATUS_SUCCESS;
}

} // namespace satellite::vdisplay

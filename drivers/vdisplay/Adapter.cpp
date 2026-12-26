// SPDX-License-Identifier: LGPL-3.0-or-later

// IddCx 1.9 / 1.10 adapter initialization, render-adapter LUID binding, and
// CommitModes2 handling for SatelliteVDisplay.dll.
#include "DeviceContext.h"
#include "SharedMemoryBridge.h"
#include "SwapChain.h"

namespace satellite::vdisplay {

NTSTATUS registerIddCxAdapter(DeviceContext* ctx) noexcept {
    if (ctx == nullptr || ctx->wdfDevice == nullptr) return STATUS_INVALID_PARAMETER;

    IDDCX_ADAPTER_CAPS adapterCaps{};
    adapterCaps.Size = sizeof(adapterCaps);
    adapterCaps.MaxMonitorsSupported = 1U;
    adapterCaps.EndPointDiagnostics.Size = sizeof(adapterCaps.EndPointDiagnostics);
    adapterCaps.EndPointDiagnostics.TransmissionType = IDDCX_TRANSMISSION_TYPE_OTHER;
    adapterCaps.EndPointDiagnostics.TransportType = IDDCX_TRANSPORT_TYPE_OTHER;
    adapterCaps.EndPointDiagnostics.pEndPointFriendlyName = L"Satellite Virtual Display";
    adapterCaps.EndPointDiagnostics.pEndPointManufacturerName = L"TinkerNorth";
    adapterCaps.EndPointDiagnostics.pEndPointModelName = L"SatelliteVDisplay";
    adapterCaps.EndPointDiagnostics.GammaSupport = IDDCX_FEATURE_IMPLEMENTATION_NONE;

    // Enable move-region hints and physically contiguous staging surfaces for
    // optimal zero-copy / low-latency DWM composition.
    adapterCaps.Flags = static_cast<IDDCX_ADAPTER_FLAGS>(
        static_cast<UINT>(IDDCX_ADAPTER_FLAGS_CAN_USE_MOVE_REGIONS) |
        static_cast<UINT>(IDDCX_ADAPTER_FLAGS_PREFER_PHYSICALLY_CONTIGUOUS));

    IDDCX_ENDPOINT_VERSION ver{};
    ver.Size = sizeof(ver);
    ver.MajorVer = SATELLITE_VDISPLAY_DRIVER_VERSION[0];
    ver.MinorVer = SATELLITE_VDISPLAY_DRIVER_VERSION[1];
    ver.Build = SATELLITE_VDISPLAY_DRIVER_VERSION[2];
    ver.SKU = SATELLITE_VDISPLAY_DRIVER_VERSION[3];
    adapterCaps.EndPointDiagnostics.pFirmwareVersion = &ver;
    adapterCaps.EndPointDiagnostics.pHardwareVersion = &ver;

    IDARG_IN_ADAPTER_INIT initArgs{};
    initArgs.WdfDevice = ctx->wdfDevice;
    initArgs.pCaps = &adapterCaps;
    initArgs.ObjectAttributes = WDF_NO_OBJECT_ATTRIBUTES;

    IDARG_OUT_ADAPTER_INIT initOut{};
    const NTSTATUS status = IddCxAdapterInitAsync(&initArgs, &initOut);
    if (NT_SUCCESS(status)) { ctx->adapter = initOut.AdapterObject; }
    return status;
}

NTSTATUS setAdapterRenderLuid(DeviceContext* ctx, LUID luid) noexcept {
    if (ctx == nullptr || ctx->adapter == nullptr) return STATUS_INVALID_DEVICE_STATE;
    ctx->renderAdapterLuid = luid;

    IDARG_IN_ADAPTERSETRENDERADAPTER renderArgs{};
    renderArgs.PreferredRenderAdapter = luid;
    IddCxAdapterSetRenderAdapter(ctx->adapter, &renderArgs);
    return STATUS_SUCCESS;
}

NTSTATUS EVT_IDD_CX_ADAPTER_INIT_FINISHED(_In_ IDDCX_ADAPTER adapterObject,
                                          _In_ const IDARG_IN_ADAPTER_INIT_FINISHED* pInArgs) {
    if (pInArgs == nullptr || !NT_SUCCESS(pInArgs->AdapterInitStatus)) {
        return pInArgs != nullptr ? pInArgs->AdapterInitStatus : STATUS_UNSUCCESSFUL;
    }
    UNREFERENCED_PARAMETER(adapterObject);
    return STATUS_SUCCESS;
}

NTSTATUS EVT_IDD_CX_ADAPTER_COMMIT_MODES2(_In_ IDDCX_ADAPTER /*adapterObject*/,
                                          _In_ const IDARG_IN_COMMITMODES2* pInArgs) {
    if (pInArgs == nullptr) return STATUS_INVALID_PARAMETER;
    for (UINT i = 0U; i < pInArgs->PathCount; ++i) {
        const IDDCX_PATH2& path = pInArgs->pPaths[i];
        if ((path.Flags & IDDCX_PATH_FLAGS_ACTIVE) == 0U || path.MonitorObject == nullptr) {
            continue;
        }
        MonitorContext* monCtx = getMonitorContext(path.MonitorObject);
        if (monCtx == nullptr || monCtx->deviceCtx == nullptr) continue;
        DeviceContext* ctx = monCtx->deviceCtx;
        ctx->activeSpec.width = path.TargetVideoSignalInfo.activeSize.cx;
        ctx->activeSpec.height = path.TargetVideoSignalInfo.activeSize.cy;
        if (path.TargetVideoSignalInfo.vSyncFreq.Denominator != 0U) {
            ctx->activeSpec.refreshHz = path.TargetVideoSignalInfo.vSyncFreq.Numerator /
                                        path.TargetVideoSignalInfo.vSyncFreq.Denominator;
        }
        ctx->activeSpec.hdr10 =
            (path.WireFormatInfo.ColorSpace == IDDCX_COLORSPACE_RGB_FULL_G2084_NONE_P2020) ? 1U
                                                                                           : 0U;
    }
    return STATUS_SUCCESS;
}

NTSTATUS EVT_IDD_CX_ADAPTER_COMMIT_MODES(_In_ IDDCX_ADAPTER /*adapterObject*/,
                                         _In_ const IDARG_IN_COMMITMODES* pInArgs) {
    if (pInArgs == nullptr) return STATUS_INVALID_PARAMETER;
    for (UINT i = 0U; i < pInArgs->PathCount; ++i) {
        const IDDCX_PATH& path = pInArgs->pPaths[i];
        if ((path.Flags & IDDCX_PATH_FLAGS_ACTIVE) == 0U || path.MonitorObject == nullptr) {
            continue;
        }
        MonitorContext* monCtx = getMonitorContext(path.MonitorObject);
        if (monCtx == nullptr || monCtx->deviceCtx == nullptr) continue;
        DeviceContext* ctx = monCtx->deviceCtx;
        ctx->activeSpec.width = path.TargetVideoSignalInfo.activeSize.cx;
        ctx->activeSpec.height = path.TargetVideoSignalInfo.activeSize.cy;
        if (path.TargetVideoSignalInfo.vSyncFreq.Denominator != 0U) {
            ctx->activeSpec.refreshHz = path.TargetVideoSignalInfo.vSyncFreq.Numerator /
                                        path.TargetVideoSignalInfo.vSyncFreq.Denominator;
        }
        ctx->activeSpec.hdr10 = 0U;
    }
    return STATUS_SUCCESS;
}

} // namespace satellite::vdisplay

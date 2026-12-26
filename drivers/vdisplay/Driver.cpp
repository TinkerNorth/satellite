// SPDX-License-Identifier: LGPL-3.0-or-later

// UMDF2 IddCx 1.9 / 1.10 driver entry point, device setup, broker IOCTL
// dispatch, and Layer-3 handle-close watchdog for SatelliteVDisplay.dll.
#include "DeviceContext.h"
#include "HardwareCursor.h"
#include "SharedMemoryBridge.h"
#include "SwapChain.h"

#include <cstring>

namespace satellite::vdisplay {

namespace {

using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOEXW*);

void populateDriverStatus(DeviceContext* ctx, VDisplayDriverStatusReply& reply) noexcept {
    reply = {};
    reply.structVersion = SATELLITE_VDISPLAY_IOCTL_VERSION;
    for (size_t i = 0U; i < 4U; ++i) {
        reply.driverVersion[i] = SATELLITE_VDISPLAY_DRIVER_VERSION[i];
    }
    reply.iddcxMajor = ctx->iddcxMajor;
    reply.iddcxMinor = ctx->iddcxMinor;
    reply.capabilitiesMask = ctx->capabilitiesMask;
    reply.adapterLuidLow = static_cast<uint32_t>(ctx->renderAdapterLuid.LowPart);
    reply.adapterLuidHigh = static_cast<int32_t>(ctx->renderAdapterLuid.HighPart);
    reply.activeWidth = ctx->activeSpec.width;
    reply.activeHeight = ctx->activeSpec.height;
    reply.activeRefreshHz = ctx->activeSpec.refreshHz;
    reply.monitorActive = ctx->monitorConnected.load(std::memory_order_acquire) ? 1U : 0U;
    reply.swapChainActive = (ctx->swapChain && ctx->swapChain->active()) ? 1U : 0U;
    reply.hdr10Active = (ctx->activeSpec.hdr10 != 0U && ctx->iddcxMinor >= 10U) ? 1U : 0U;
    reply.inDriverEncodeActive =
        ctx->inDriverEncodeEnabled.load(std::memory_order_acquire) ? 1U : 0U;
}

VOID EVT_WDF_FILE_CLEANUP(_In_ WDFFILEOBJECT fileObject) {
    WDFDEVICE device = WdfFileObjectGetDevice(fileObject);
    if (device == nullptr) return;
    DeviceContext* ctx = getDeviceContext(device);
    if (ctx != nullptr) { onBrokerHandleClosed(ctx); }
}

VOID EVT_WDF_FILE_CLOSE(_In_ WDFFILEOBJECT fileObject) {
    WDFDEVICE device = WdfFileObjectGetDevice(fileObject);
    if (device == nullptr) return;
    DeviceContext* ctx = getDeviceContext(device);
    if (ctx != nullptr) { onBrokerHandleClosed(ctx); }
}

VOID EVT_WDF_DEVICE_FILE_CREATE(_In_ WDFDEVICE device, _In_ WDFREQUEST request,
                                _In_ WDFFILEOBJECT /*fileObject*/) {
    DeviceContext* ctx = getDeviceContext(device);
    if (ctx != nullptr) { ctx->brokerHandleOpen.store(true, std::memory_order_release); }
    WdfRequestComplete(request, STATUS_SUCCESS);
}

VOID EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL(_In_ WDFQUEUE queue, _In_ WDFREQUEST request,
                                        _In_ size_t outputBufferLength,
                                        _In_ size_t inputBufferLength, _In_ ULONG ioControlCode) {
    WDFDEVICE device = WdfIoQueueGetDevice(queue);
    DeviceContext* ctx = getDeviceContext(device);
    if (ctx == nullptr) {
        WdfRequestComplete(request, STATUS_INVALID_DEVICE_STATE);
        return;
    }

    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    size_t bytesReturned = 0U;

    switch (ioControlCode) {
    case IOCTL_SATELLITE_VDISPLAY_ATTACH_IPC: {
        void* inBuf = nullptr;
        size_t inSize = 0U;
        if (inputBufferLength < sizeof(VDisplayAttachIpcRequest)) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        status = WdfRequestRetrieveInputBuffer(request, sizeof(VDisplayAttachIpcRequest), &inBuf,
                                               &inSize);
        if (!NT_SUCCESS(status) || inBuf == nullptr) break;
        const auto* req = static_cast<const VDisplayAttachIpcRequest*>(inBuf);
        if (req->structVersion != SATELLITE_VDISPLAY_IOCTL_VERSION) {
            status = STATUS_REVISION_MISMATCH;
            break;
        }
        std::lock_guard<std::mutex> lock(ctx->lifecycleMtx);
        ctx->inDriverEncodeEnabled.store((req->flags & VDISPLAY_ATTACH_FLAG_IN_DRIVER_ENCODE) != 0U,
                                         std::memory_order_release);
        ctx->realtimeGpuPrioEnabled.store(
            (req->flags & VDISPLAY_ATTACH_FLAG_REALTIME_GPU_PRIO) != 0U, std::memory_order_release);
        if (!ctx->bridge) { ctx->bridge = std::make_unique<SharedMemoryBridge>(); }
        status = ctx->bridge->attach(*req, ctx->capabilitiesMask, ctx);
        break;
    }

    case IOCTL_SATELLITE_VDISPLAY_CREATE_MONITOR: {
        void* inBuf = nullptr;
        size_t inSize = 0U;
        if (inputBufferLength < sizeof(VDisplayMonitorSpecRequest)) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        status = WdfRequestRetrieveInputBuffer(request, sizeof(VDisplayMonitorSpecRequest), &inBuf,
                                               &inSize);
        if (!NT_SUCCESS(status) || inBuf == nullptr) break;
        const auto* spec = static_cast<const VDisplayMonitorSpecRequest*>(inBuf);
        if (spec->structVersion != SATELLITE_VDISPLAY_IOCTL_VERSION) {
            status = STATUS_REVISION_MISMATCH;
            break;
        }
        std::lock_guard<std::mutex> lock(ctx->lifecycleMtx);
        if (spec->renderAdapterLuidLow != 0U || spec->renderAdapterLuidHigh != 0) {
            LUID luid{};
            luid.LowPart = spec->renderAdapterLuidLow;
            luid.HighPart = spec->renderAdapterLuidHigh;
            setAdapterRenderLuid(ctx, luid);
        }
        ctx->inDriverEncodeEnabled.store(spec->inDriverEncode != 0U, std::memory_order_release);
        status = createVirtualMonitor(ctx, *spec);
        break;
    }

    case IOCTL_SATELLITE_VDISPLAY_UPDATE_MODE: {
        void* inBuf = nullptr;
        size_t inSize = 0U;
        if (inputBufferLength < sizeof(VDisplayMonitorSpecRequest)) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        status = WdfRequestRetrieveInputBuffer(request, sizeof(VDisplayMonitorSpecRequest), &inBuf,
                                               &inSize);
        if (!NT_SUCCESS(status) || inBuf == nullptr) break;
        const auto* spec = static_cast<const VDisplayMonitorSpecRequest*>(inBuf);
        if (spec->structVersion != SATELLITE_VDISPLAY_IOCTL_VERSION) {
            status = STATUS_REVISION_MISMATCH;
            break;
        }
        std::lock_guard<std::mutex> lock(ctx->lifecycleMtx);
        status = updateVirtualMonitorMode(ctx, *spec);
        break;
    }

    case IOCTL_SATELLITE_VDISPLAY_DESTROY_MONITOR: {
        std::lock_guard<std::mutex> lock(ctx->lifecycleMtx);
        departVirtualMonitor(ctx);
        if (ctx->bridge) ctx->bridge->detach();
        status = STATUS_SUCCESS;
        break;
    }

    case IOCTL_SATELLITE_VDISPLAY_GET_STATUS: {
        void* outBuf = nullptr;
        size_t outSize = 0U;
        if (outputBufferLength < sizeof(VDisplayDriverStatusReply)) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        status = WdfRequestRetrieveOutputBuffer(request, sizeof(VDisplayDriverStatusReply), &outBuf,
                                                &outSize);
        if (!NT_SUCCESS(status) || outBuf == nullptr) break;
        std::lock_guard<std::mutex> lock(ctx->lifecycleMtx);
        VDisplayDriverStatusReply reply{};
        populateDriverStatus(ctx, reply);
        std::memcpy(outBuf, &reply, sizeof(reply));
        bytesReturned = sizeof(reply);
        status = STATUS_SUCCESS;
        break;
    }

    case IOCTL_SATELLITE_VDISPLAY_RESET_PIPELINE: {
        void* inBuf = nullptr;
        size_t inSize = 0U;
        if (inputBufferLength < sizeof(VDisplayResetRequest)) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        status =
            WdfRequestRetrieveInputBuffer(request, sizeof(VDisplayResetRequest), &inBuf, &inSize);
        if (!NT_SUCCESS(status) || inBuf == nullptr) break;
        const auto* resetReq = static_cast<const VDisplayResetRequest*>(inBuf);
        if (resetReq->structVersion != SATELLITE_VDISPLAY_IOCTL_VERSION) {
            status = STATUS_REVISION_MISMATCH;
            break;
        }
        std::lock_guard<std::mutex> lock(ctx->lifecycleMtx);
        if (ctx->swapChain) {
            ctx->swapChain->requestReset(static_cast<VDisplayResetKind>(resetReq->resetKind));
            status = STATUS_SUCCESS;
        } else {
            status = STATUS_DEVICE_NOT_READY;
        }
        break;
    }

    default:
        status = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }

    WdfRequestCompleteWithInformation(request, status, bytesReturned);
}

NTSTATUS EVT_WDF_DEVICE_D0_ENTRY(_In_ WDFDEVICE device, _In_ WDF_POWER_DEVICE_STATE /*prevState*/) {
    DeviceContext* ctx = getDeviceContext(device);
    if (ctx == nullptr) return STATUS_INVALID_DEVICE_STATE;
    std::lock_guard<std::mutex> lock(ctx->lifecycleMtx);
    if (ctx->adapter != nullptr) return STATUS_SUCCESS;
    return registerIddCxAdapter(ctx);
}

VOID EVT_WDF_OBJECT_CONTEXT_CLEANUP(_In_ WDFOBJECT object) {
    auto* ctx = getDeviceContext(object);
    if (ctx == nullptr) return;
    onBrokerHandleClosed(ctx);
    ctx->~DeviceContext();
}

NTSTATUS EVT_WDF_DRIVER_DEVICE_ADD(_In_ WDFDRIVER /*driver*/, _Inout_ PWDFDEVICE_INIT deviceInit) {
    WDF_PNPPOWER_EVENT_CALLBACKS pnpCallbacks;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnpCallbacks);
    pnpCallbacks.EvtDeviceD0Entry = EVT_WDF_DEVICE_D0_ENTRY;
    WdfDeviceInitSetPnpPowerEventCallbacks(deviceInit, &pnpCallbacks);

    // Layer-3 handle-close watchdog: the moment the broker closes its open
    // device handle (normal stop or crash), depart the virtual display so
    // Windows immediately restores physical displays.
    WDF_FILEOBJECT_CONFIG fileConfig;
    WDF_FILEOBJECT_CONFIG_INIT(&fileConfig, EVT_WDF_DEVICE_FILE_CREATE, EVT_WDF_FILE_CLOSE,
                               EVT_WDF_FILE_CLEANUP);
    WdfDeviceInitSetFileObjectConfig(deviceInit, &fileConfig, WDF_NO_OBJECT_ATTRIBUTES);

    IDDCX_CLIENT_CONFIG iddConfig;
    IDDCX_CLIENT_CONFIG_INIT(&iddConfig);
    iddConfig.EvtIddCxAdapterInitFinished = EVT_IDD_CX_ADAPTER_INIT_FINISHED;
    iddConfig.EvtIddCxAdapterCommitModes2 = EVT_IDD_CX_ADAPTER_COMMIT_MODES2;
    iddConfig.EvtIddCxParseMonitorDescription2 = EVT_IDD_CX_PARSE_MONITOR_DESCRIPTION2;
    iddConfig.EvtIddCxMonitorGetDefaultDescriptionModes =
        EVT_IDD_CX_MONITOR_GET_DEFAULT_DESCRIPTION_MODES;
    iddConfig.EvtIddCxMonitorQueryTargetModes2 = EVT_IDD_CX_MONITOR_QUERY_TARGET_MODES2;
    iddConfig.EvtIddCxMonitorAssignSwapChain = EVT_IDD_CX_MONITOR_ASSIGN_SWAPCHAIN;
    iddConfig.EvtIddCxMonitorUnassignSwapChain = EVT_IDD_CX_MONITOR_UNASSIGN_SWAPCHAIN;

    NTSTATUS status = IddCxDeviceInitConfig(deviceInit, &iddConfig);
    if (!NT_SUCCESS(status)) return status;

    WDF_OBJECT_ATTRIBUTES devAttrs;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&devAttrs, DeviceContext);
    devAttrs.EvtCleanupCallback = EVT_WDF_OBJECT_CONTEXT_CLEANUP;

    WDFDEVICE device = nullptr;
    status = WdfDeviceCreate(&deviceInit, &devAttrs, &device);
    if (!NT_SUCCESS(status)) return status;

    status = IddCxDeviceInitialize(device);
    if (!NT_SUCCESS(status)) return status;

    DeviceContext* rawCtx = getDeviceContext(device);
    new (rawCtx) DeviceContext();
    rawCtx->wdfDevice = device;
    rawCtx->osBuildNumber = queryWindowsBuildNumber();

    IDARG_OUT_GETVERSION verOut{};
    if (NT_SUCCESS(IddCxGetVersion(&verOut))) {
        rawCtx->iddcxMajor = (verOut.IddCxVersion >> 8U) & 0xFFU;
        rawCtx->iddcxMinor = verOut.IddCxVersion & 0xFFU;
    }

    rawCtx->capabilitiesMask = satellite::screen::VDISPLAY_CAP_IN_DRIVER_ENCODE |
                               satellite::screen::VDISPLAY_CAP_REALTIME_GPU_PRIO |
                               satellite::screen::VDISPLAY_CAP_HW_CURSOR;
    if (rawCtx->iddcxMajor > 1U || (rawCtx->iddcxMajor == 1U && rawCtx->iddcxMinor >= 10U)) {
        rawCtx->capabilitiesMask |= satellite::screen::VDISPLAY_CAP_HDR10;
    }
    if (rawCtx->osBuildNumber >= satellite::screen::WIN11_24H2_BUILD) {
        rawCtx->capabilitiesMask |= satellite::screen::VDISPLAY_CAP_REFRESH_1000HZ;
    }

    WDF_IO_QUEUE_CONFIG queueConfig;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queueConfig, WdfIoQueueDispatchSequential);
    queueConfig.EvtIoDeviceControl = EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL;

    WDFQUEUE queue = nullptr;
    status = WdfIoQueueCreate(device, &queueConfig, WDF_NO_OBJECT_ATTRIBUTES, &queue);
    if (!NT_SUCCESS(status)) return status;

    status = WdfDeviceCreateDeviceInterface(device, &GUID_DEVINTERFACE_SATELLITE_VDISPLAY, nullptr);
    return status;
}

} // namespace

uint32_t queryWindowsBuildNumber() noexcept {
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (ntdll == nullptr) return 0U;
    auto* rtlGetVersion = reinterpret_cast<RtlGetVersionFn>(GetProcAddress(ntdll, "RtlGetVersion"));
    if (rtlGetVersion == nullptr) return 0U;
    OSVERSIONINFOEXW info{};
    info.dwOSVersionInfoSize = sizeof(info);
    if (rtlGetVersion(&info) != 0) return 0U;
    return static_cast<uint32_t>(info.dwBuildNumber);
}

void onBrokerHandleClosed(DeviceContext* ctx) noexcept {
    if (ctx == nullptr) return;
    ctx->brokerHandleOpen.store(false, std::memory_order_release);
    std::lock_guard<std::mutex> lock(ctx->lifecycleMtx);
    departVirtualMonitor(ctx);
    if (ctx->bridge) { ctx->bridge->detach(); }
}

} // namespace satellite::vdisplay

extern "C" NTSTATUS DriverEntry(_In_ PDRIVER_OBJECT driverObject,
                                _In_ PUNICODE_STRING registryPath) {
    WDF_DRIVER_CONFIG config;
    WDF_DRIVER_CONFIG_INIT(&config, satellite::vdisplay::EVT_WDF_DRIVER_DEVICE_ADD);

    WDF_OBJECT_ATTRIBUTES attrs;
    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);

    return WdfDriverCreate(driverObject, registryPath, &attrs, &config, WDF_NO_HANDLE);
}

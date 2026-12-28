// SPDX-License-Identifier: MIT
#include "driver/device.h"
#include "driver/modes.h"
#include "driver/monitor.h"
#include "driver/trace.h"

#include <new>
#include <span>

using satdisplay::driver::attributesWith;
using satdisplay::driver::Device;
using satdisplay::driver::DeviceContext;
using satdisplay::driver::deviceContext;
using satdisplay::driver::DriverContext;
using satdisplay::driver::driverContext;
using satdisplay::driver::Monitor;
using satdisplay::driver::monitorContext;

namespace {

Device* deviceOf(const WDFDEVICE device) { return deviceContext(device)->device; }

Device* theDevice() {
    return driverContext(WdfGetDriver())->device.load(std::memory_order_acquire);
}

Monitor* monitorOf(const IDDCX_MONITOR monitor) { return monitorContext(monitor)->monitor; }

void forgetDevice(const WDFOBJECT object) {
    DeviceContext* const context = deviceContext(object);
    Device* const device = context->device;
    context->device = nullptr;
    if (device == nullptr) { return; }
    Device* expected = device;
    driverContext(WdfGetDriver())->device.compare_exchange_strong(expected, nullptr);
    delete device;
}

void deviceIoControl(const WDFDEVICE device, const WDFREQUEST request, const size_t, const size_t,
                     const ULONG) {
    deviceOf(device)->take(request);
}

NTSTATUS adapterInitFinished(const IDDCX_ADAPTER adapter,
                             const IDARG_IN_ADAPTER_INIT_FINISHED* const in) {
    if (Device* const device = theDevice(); device != nullptr) {
        device->adapterStarted(adapter, in->AdapterInitStatus);
    }
    return STATUS_SUCCESS;
}

NTSTATUS commitModes(const IDDCX_ADAPTER, const IDARG_IN_COMMITMODES* const) {
    return STATUS_SUCCESS;
}

NTSTATUS commitModes2(const IDDCX_ADAPTER, const IDARG_IN_COMMITMODES2* const in) {
    if (in == nullptr) { return STATUS_INVALID_PARAMETER; }
    for (UINT i = 0; i < in->PathCount; ++i) {
        const IDDCX_PATH2& path = in->pPaths[i];
        const IDDCX_COLOR_SPACE cs = path.WireFormatInfo.ColorSpace;
        if (cs != IDDCX_COLOR_SPACE_UNINITIALIZED && cs != IDDCX_COLOR_SPACE_G22_P709 &&
            cs != IDDCX_COLOR_SPACE_G2084_P2020 && cs != IDDCX_COLOR_SPACE_G22_P709_WCG) {
            return STATUS_INVALID_PARAMETER;
        }
    }
    return STATUS_SUCCESS;
}

NTSTATUS queryTargetInfo(const IDDCX_ADAPTER, const IDARG_IN_QUERYTARGET_INFO* const in,
                         IDARG_OUT_QUERYTARGET_INFO* const out) {
    if (in == nullptr || out == nullptr) { return STATUS_INVALID_PARAMETER; }
    out->TargetCaps = IDDCX_TARGET_CAPS_NONE;
    out->DitheringSupport = {};
    const Device* const device = theDevice();
    if (device == nullptr) { return STATUS_SUCCESS; }
    if (const auto spec = device->specAt(in->ConnectorIndex)) {
        if (spec->hdr10) {
            out->TargetCaps =
                IDDCX_TARGET_CAPS_WIDE_COLOR_SPACE | IDDCX_TARGET_CAPS_HIGH_COLOR_SPACE;
            out->DitheringSupport.Rgb = IDDCX_BITS_PER_COMPONENT_10;
        } else if (spec->wideColor) {
            out->TargetCaps = IDDCX_TARGET_CAPS_WIDE_COLOR_SPACE;
            out->DitheringSupport.Rgb = IDDCX_BITS_PER_COMPONENT_8;
        }
    }
    return STATUS_SUCCESS;
}

NTSTATUS setDefaultHdrMetaData(const IDDCX_MONITOR,
                               const IDARG_IN_MONITOR_SET_DEFAULT_HDR_METADATA* const) {
    return STATUS_SUCCESS;
}

NTSTATUS parseMonitorDescription(const IDARG_IN_PARSEMONITORDESCRIPTION* const in,
                                 IDARG_OUT_PARSEMONITORDESCRIPTION* const out) {
    const Device* const device = theDevice();
    const IDDCX_MONITOR_DESCRIPTION& description = in->MonitorDescription;
    if (device == nullptr || description.Type != IDDCX_MONITOR_DESCRIPTION_TYPE_EDID ||
        description.pData == nullptr) {
        return STATUS_INVALID_PARAMETER;
    }
    const auto spec = device->specOf(std::span<const std::uint8_t>(
        static_cast<const std::uint8_t*>(description.pData), description.DataSize));
    if (!spec) {
        TraceLoggingWrite(g_trace, "DescriptionNotOurs");
        return STATUS_INVALID_PARAMETER;
    }
    return satdisplay::driver::fillMonitorModes(
        *spec, in->MonitorModeBufferInputCount, in->pMonitorModes,
        out->MonitorModeBufferOutputCount, out->PreferredMonitorModeIdx);
}

NTSTATUS parseMonitorDescription2(const IDARG_IN_PARSEMONITORDESCRIPTION2* const in,
                                  IDARG_OUT_PARSEMONITORDESCRIPTION* const out) {
    const Device* const device = theDevice();
    const IDDCX_MONITOR_DESCRIPTION& description = in->MonitorDescription;
    if (device == nullptr || description.Type != IDDCX_MONITOR_DESCRIPTION_TYPE_EDID ||
        description.pData == nullptr) {
        return STATUS_INVALID_PARAMETER;
    }
    const auto spec = device->specOf(std::span<const std::uint8_t>(
        static_cast<const std::uint8_t*>(description.pData), description.DataSize));
    if (!spec) {
        TraceLoggingWrite(g_trace, "DescriptionNotOurs");
        return STATUS_INVALID_PARAMETER;
    }
    return satdisplay::driver::fillMonitorModes2(
        *spec, in->MonitorModeBufferInputCount, in->pMonitorModes,
        out->MonitorModeBufferOutputCount, out->PreferredMonitorModeIdx);
}

NTSTATUS defaultDescriptionModes(const IDDCX_MONITOR monitor,
                                 const IDARG_IN_GETDEFAULTDESCRIPTIONMODES* const in,
                                 IDARG_OUT_GETDEFAULTDESCRIPTIONMODES* const out) {
    const Monitor* const known = monitorOf(monitor);
    if (known == nullptr) { return STATUS_INVALID_PARAMETER; }
    return satdisplay::driver::fillMonitorModes(
        known->spec(), in->DefaultMonitorModeBufferInputCount, in->pDefaultMonitorModes,
        out->DefaultMonitorModeBufferOutputCount, out->PreferredMonitorModeIdx);
}

NTSTATUS queryTargetModes(const IDDCX_MONITOR monitor, const IDARG_IN_QUERYTARGETMODES* const in,
                          IDARG_OUT_QUERYTARGETMODES* const out) {
    const Monitor* const known = monitorOf(monitor);
    if (known == nullptr) { return STATUS_INVALID_PARAMETER; }
    return satdisplay::driver::fillTargetModes(known->spec(), in->TargetModeBufferInputCount,
                                               in->pTargetModes, out->TargetModeBufferOutputCount);
}

NTSTATUS queryTargetModes2(const IDDCX_MONITOR monitor, const IDARG_IN_QUERYTARGETMODES2* const in,
                           IDARG_OUT_QUERYTARGETMODES* const out) {
    const Monitor* const known = monitorOf(monitor);
    if (known == nullptr) { return STATUS_INVALID_PARAMETER; }
    return satdisplay::driver::fillTargetModes2(known->spec(), in->TargetModeBufferInputCount,
                                                in->pTargetModes,
                                                out->TargetModeBufferOutputCount);
}

NTSTATUS assignSwapChain(const IDDCX_MONITOR monitor, const IDARG_IN_SETSWAPCHAIN* const in) {
    Monitor* const known = monitorOf(monitor);
    return known == nullptr ? STATUS_GRAPHICS_INDIRECT_DISPLAY_ABANDON_SWAPCHAIN
                            : known->assign(*in);
}

NTSTATUS unassignSwapChain(const IDDCX_MONITOR monitor) {
    if (Monitor* const known = monitorOf(monitor); known != nullptr) { known->unassign(); }
    return STATUS_SUCCESS;
}

NTSTATUS d0Entry(const WDFDEVICE device, const WDF_POWER_DEVICE_STATE) {
    return deviceOf(device)->startAdapter();
}

void selfManagedIoCleanup(const WDFDEVICE device) {
    if (Device* const ours = deviceOf(device); ours != nullptr) { ours->stop(); }
}

IDD_CX_CLIENT_CONFIG clientConfig() {
    IDD_CX_CLIENT_CONFIG config;
    IDD_CX_CLIENT_CONFIG_INIT(&config);
    config.EvtIddCxDeviceIoControl = deviceIoControl;
    config.EvtIddCxAdapterInitFinished = adapterInitFinished;
    config.EvtIddCxAdapterCommitModes = commitModes;
    config.EvtIddCxAdapterCommitModes2 = commitModes2;
    config.EvtIddCxAdapterQueryTargetInfo = queryTargetInfo;
    config.EvtIddCxParseMonitorDescription = parseMonitorDescription;
    config.EvtIddCxParseMonitorDescription2 = parseMonitorDescription2;
    config.EvtIddCxMonitorGetDefaultDescriptionModes = defaultDescriptionModes;
    config.EvtIddCxMonitorQueryTargetModes = queryTargetModes;
    config.EvtIddCxMonitorQueryTargetModes2 = queryTargetModes2;
    config.EvtIddCxMonitorSetDefaultHdrMetaData = setDefaultHdrMetaData;
    config.EvtIddCxMonitorAssignSwapChain = assignSwapChain;
    config.EvtIddCxMonitorUnassignSwapChain = unassignSwapChain;
    return config;
}

NTSTATUS createDevice(PWDFDEVICE_INIT init, WDFDEVICE& device) {
    WDF_PNPPOWER_EVENT_CALLBACKS power;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&power);
    power.EvtDeviceD0Entry = d0Entry;
    power.EvtDeviceSelfManagedIoCleanup = selfManagedIoCleanup;
    WdfDeviceInitSetPnpPowerEventCallbacks(init, &power);
    IDD_CX_CLIENT_CONFIG config = clientConfig();
    const NTSTATUS configured = IddCxDeviceInitConfig(init, &config);
    if (!NT_SUCCESS(configured)) { return configured; }
    WDF_OBJECT_ATTRIBUTES attributes = attributesWith(satdisplay::driver::DEVICE_CONTEXT_TYPE);
    attributes.EvtCleanupCallback = forgetDevice;
    return WdfDeviceCreate(&init, &attributes, &device);
}

NTSTATUS deviceAdd(const WDFDRIVER, PWDFDEVICE_INIT init) {
    WDFDEVICE device = nullptr;
    NTSTATUS status = createDevice(init, device);
    if (!NT_SUCCESS(status)) { return status; }
    auto* const ours = new (std::nothrow) Device(device);
    if (ours == nullptr) { return STATUS_INSUFFICIENT_RESOURCES; }
    deviceContext(device)->device = ours;
    status = ours->start();
    if (!NT_SUCCESS(status)) { return status; }
    const GUID interfaceGuid{
        satdisplay::DEVICE_INTERFACE.data1,
        satdisplay::DEVICE_INTERFACE.data2,
        satdisplay::DEVICE_INTERFACE.data3,
        {satdisplay::DEVICE_INTERFACE.data4[0], satdisplay::DEVICE_INTERFACE.data4[1],
         satdisplay::DEVICE_INTERFACE.data4[2], satdisplay::DEVICE_INTERFACE.data4[3],
         satdisplay::DEVICE_INTERFACE.data4[4], satdisplay::DEVICE_INTERFACE.data4[5],
         satdisplay::DEVICE_INTERFACE.data4[6], satdisplay::DEVICE_INTERFACE.data4[7]}};
    status = WdfDeviceCreateDeviceInterface(device, &interfaceGuid, nullptr);
    if (!NT_SUCCESS(status)) { return status; }
    driverContext(WdfGetDriver())->device.store(ours, std::memory_order_release);
    return IddCxDeviceInitialize(device);
}

void driverUnload(const WDFDRIVER) { TraceLoggingUnregister(g_trace); }

} // namespace

extern "C" NTSTATUS DriverEntry(PDRIVER_OBJECT driverObject, PUNICODE_STRING registryPath) {
    TraceLoggingRegister(g_trace);
    WDF_DRIVER_CONFIG config;
    WDF_DRIVER_CONFIG_INIT(&config, deviceAdd);
    config.EvtDriverUnload = driverUnload;
    WDF_OBJECT_ATTRIBUTES attributes = attributesWith(satdisplay::driver::DRIVER_CONTEXT_TYPE);
    WDFDRIVER driver = nullptr;
    const NTSTATUS created =
        WdfDriverCreate(driverObject, registryPath, &attributes, &config, &driver);
    if (NT_SUCCESS(created)) {
        new (driverContext(driver)) DriverContext{};
    } else {
        TraceLoggingUnregister(g_trace);
    }
    TraceLoggingWrite(g_trace, "DriverEntry", TraceLoggingNTStatus(created));
    return created;
}

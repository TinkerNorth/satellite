// SPDX-License-Identifier: MIT
#pragma once

#include <windows.h>

#include <wdf.h>

#include <IddCx.h>

#include <atomic>

namespace satdisplay::driver {

class Device;
class Monitor;

struct DriverContext {
    std::atomic<Device*> device{nullptr};
};

struct DeviceContext {
    Device* device;
};

struct MonitorContext {
    Monitor* monitor;
};

extern const WDF_OBJECT_CONTEXT_TYPE_INFO DRIVER_CONTEXT_TYPE;
extern const WDF_OBJECT_CONTEXT_TYPE_INFO DEVICE_CONTEXT_TYPE;
extern const WDF_OBJECT_CONTEXT_TYPE_INFO MONITOR_CONTEXT_TYPE;

WDF_OBJECT_ATTRIBUTES attributesWith(const WDF_OBJECT_CONTEXT_TYPE_INFO& type);
DriverContext* driverContext(WDFDRIVER driver);
DeviceContext* deviceContext(WDFOBJECT device);
MonitorContext* monitorContext(WDFOBJECT monitor);

} // namespace satdisplay::driver

// SPDX-License-Identifier: MIT
#include "driver/wdf.h"

namespace satdisplay::driver {

const WDF_OBJECT_CONTEXT_TYPE_INFO DRIVER_CONTEXT_TYPE{sizeof(WDF_OBJECT_CONTEXT_TYPE_INFO),
                                                       "DriverContext", sizeof(DriverContext),
                                                       &DRIVER_CONTEXT_TYPE, nullptr};
const WDF_OBJECT_CONTEXT_TYPE_INFO DEVICE_CONTEXT_TYPE{sizeof(WDF_OBJECT_CONTEXT_TYPE_INFO),
                                                       "DeviceContext", sizeof(DeviceContext),
                                                       &DEVICE_CONTEXT_TYPE, nullptr};
const WDF_OBJECT_CONTEXT_TYPE_INFO MONITOR_CONTEXT_TYPE{sizeof(WDF_OBJECT_CONTEXT_TYPE_INFO),
                                                        "MonitorContext", sizeof(MonitorContext),
                                                        &MONITOR_CONTEXT_TYPE, nullptr};

WDF_OBJECT_ATTRIBUTES attributesWith(const WDF_OBJECT_CONTEXT_TYPE_INFO& type) {
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ContextTypeInfo = type.UniqueType;
    return attributes;
}

DriverContext* driverContext(const WDFDRIVER driver) {
    return static_cast<DriverContext*>(
        WdfObjectGetTypedContextWorker(driver, DRIVER_CONTEXT_TYPE.UniqueType));
}

DeviceContext* deviceContext(const WDFOBJECT device) {
    return static_cast<DeviceContext*>(
        WdfObjectGetTypedContextWorker(device, DEVICE_CONTEXT_TYPE.UniqueType));
}

MonitorContext* monitorContext(const WDFOBJECT monitor) {
    return static_cast<MonitorContext*>(
        WdfObjectGetTypedContextWorker(monitor, MONITOR_CONTEXT_TYPE.UniqueType));
}

} // namespace satdisplay::driver

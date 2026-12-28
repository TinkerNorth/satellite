// SPDX-License-Identifier: MIT
#include "driver/display_stack.h"

#include "driver/monitor.h"
#include "driver/trace.h"

#include <algorithm>
#include <cstring>
#include <new>
#include <system_error>

namespace satdisplay::driver {

namespace {

constexpr DWORD STOP_WAIT_MS = 5'000;

GUID windowsGuid(const Guid& guid) {
    GUID out{};
    out.Data1 = guid.data1;
    out.Data2 = guid.data2;
    out.Data3 = guid.data3;
    std::memcpy(out.Data4, guid.data4.data(), guid.data4.size());
    return out;
}

void forgetMonitor(const WDFOBJECT object) {
    MonitorContext* const context = monitorContext(object);
    delete context->monitor;
    context->monitor = nullptr;
}

} // namespace

DisplayStack::~DisplayStack() {
    for (const HANDLE event : {posted_, finished_, stop_}) {
        if (event != nullptr) { CloseHandle(event); }
    }
}

bool DisplayStack::start() {
    posted_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    finished_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    stop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (posted_ == nullptr || finished_ == nullptr || stop_ == nullptr) { return false; }
    try {
        thread_ = std::thread(&DisplayStack::serve, this);
    } catch (const std::system_error&) { return false; }
    return true;
}

bool DisplayStack::stop() {
    if (!thread_.joinable()) { return true; }
    SetEvent(stop_);
    if (WaitForSingleObject(thread_.native_handle(), STOP_WAIT_MS) != WAIT_OBJECT_0) {
        TraceLoggingWrite(g_trace, "DisplayStackStuckAtStop");
        thread_.detach();
        return false;
    }
    thread_.join();
    return true;
}

void DisplayStack::adapterReady(const IDDCX_ADAPTER adapter) {
    adapter_.store(adapter, std::memory_order_release);
}

bool DisplayStack::adapterIsReady() const {
    return adapter_.load(std::memory_order_acquire) != nullptr;
}

bool DisplayStack::busy() const { return busy_.load(std::memory_order_acquire); }

void DisplayStack::serve() {
    const std::array<HANDLE, 2> waits{posted_, stop_};
    while (WaitForMultipleObjects(static_cast<DWORD>(waits.size()), waits.data(), FALSE,
                                  INFINITE) == WAIT_OBJECT_0) {
        result_ = job_ == Job::Arrive ? doArrive() : doDepart();
        SetEvent(finished_);
    }
}

StackResult DisplayStack::run(const DWORD timeoutMs) {
    SetEvent(posted_);
    if (WaitForSingleObject(finished_, timeoutMs) == WAIT_OBJECT_0) { return result_; }
    busy_.store(true, std::memory_order_release);
    TraceLoggingWrite(g_trace, "DisplayStackCallTimedOut",
                      TraceLoggingBool(job_ == Job::Arrive, "Arrival"));
    return {Outcome::TimedOut, {}, 0};
}

StackResult DisplayStack::arrive(const DisplaySpec& spec, const DWORD timeoutMs) {
    if (busy()) { return {Outcome::TimedOut, {}, 0}; }
    job_ = Job::Arrive;
    spec_ = spec;
    return run(timeoutMs);
}

StackResult DisplayStack::depart(const Departure& departure, const DWORD timeoutMs) {
    if (busy()) { return {Outcome::TimedOut, {}, 0}; }
    job_ = Job::Depart;
    departure_ = departure;
    return run(timeoutMs);
}

std::optional<LateResult> DisplayStack::late() {
    if (!busy() || WaitForSingleObject(finished_, 0) != WAIT_OBJECT_0) { return std::nullopt; }
    busy_.store(false, std::memory_order_release);
    const bool arrival = job_ == Job::Arrive;
    return LateResult{arrival, arrival ? spec_.displayId : departure_.displayId,
                      arrival ? spec_.generation : departure_.generation, result_};
}

StackResult DisplayStack::create(Monitor* const monitor, IDDCX_MONITOR& object) {
    IDDCX_MONITOR_INFO info{};
    info.Size = sizeof(info);
    info.MonitorType = DISPLAYCONFIG_OUTPUT_TECHNOLOGY_DISPLAYPORT_EXTERNAL;
    info.ConnectorIndex = spec_.connectorIndex;
    info.MonitorDescription.Size = sizeof(info.MonitorDescription);
    info.MonitorDescription.Type = IDDCX_MONITOR_DESCRIPTION_TYPE_EDID;
    info.MonitorDescription.DataSize = static_cast<UINT>(spec_.edid.size());
    info.MonitorDescription.pData = spec_.edid.data();
    info.MonitorContainerId = windowsGuid(spec_.containerId);
    WDF_OBJECT_ATTRIBUTES attributes = attributesWith(MONITOR_CONTEXT_TYPE);
    attributes.EvtCleanupCallback = forgetMonitor;
    IDARG_IN_MONITORCREATE in{};
    in.ObjectAttributes = &attributes;
    in.pMonitorInfo = &info;
    IDARG_OUT_MONITORCREATE out{};
    const NTSTATUS created =
        IddCxMonitorCreate(adapter_.load(std::memory_order_acquire), &in, &out);
    if (!NT_SUCCESS(created)) {
        TraceLoggingWrite(g_trace, "MonitorCreateFailed", TraceLoggingNTStatus(created));
        delete monitor;
        return {Outcome::Failed, {}, 0};
    }
    monitorContext(out.MonitorObject)->monitor = monitor;
    object = out.MonitorObject;
    return {Outcome::Done, {}, 0};
}

StackResult DisplayStack::doArrive() {
    if (!adapterIsReady()) { return {Outcome::Failed, {}, 0}; }
    auto* const monitor =
        new (std::nothrow) Monitor(spec_, frames::mailboxOf(mailboxes_, spec_.connectorIndex));
    if (monitor == nullptr) { return {Outcome::Failed, {}, 0}; }
    published_.publish(spec_);
    IDDCX_MONITOR object{};
    if (create(monitor, object).outcome != Outcome::Done) {
        published_.unpublish(spec_.connectorIndex);
        return {Outcome::Failed, {}, 0};
    }
    IDARG_OUT_MONITORARRIVAL arrival{};
    const NTSTATUS arrived = IddCxMonitorArrival(object, &arrival);
    if (!NT_SUCCESS(arrived)) {
        TraceLoggingWrite(g_trace, "MonitorArrivalFailed", TraceLoggingNTStatus(arrived));
        WdfObjectDelete(object);
        published_.unpublish(spec_.connectorIndex);
        return {Outcome::Failed, {}, 0};
    }
    tracked_[spec_.connectorIndex] = Tracked{object, spec_.displayId, spec_.generation};
    return {Outcome::Done, arrival.OsAdapterLuid, arrival.OsTargetId};
}

StackResult DisplayStack::doDepart() {
    const auto found =
        std::find_if(tracked_.begin(), tracked_.end(), [this](const Tracked& tracked) {
            return tracked.object != nullptr && tracked.displayId == departure_.displayId &&
                   tracked.generation == departure_.generation;
        });
    if (found == tracked_.end()) { return {Outcome::Done, {}, 0}; }
    Monitor* const monitor = monitorContext(found->object)->monitor;
    if (monitor != nullptr && !monitor->quiesce()) { return {Outcome::Refused, {}, 0}; }
    const auto object = reinterpret_cast<WDFOBJECT>(found->object);
    WdfObjectReference(object);
    const NTSTATUS departed = IddCxMonitorDeparture(found->object);
    WdfObjectDereference(object);
    if (!NT_SUCCESS(departed)) {
        TraceLoggingWrite(g_trace, "MonitorDepartureFailed", TraceLoggingNTStatus(departed));
        return {Outcome::Failed, {}, 0};
    }
    const auto connector = static_cast<std::uint32_t>(found - tracked_.begin());
    mailboxes_->connectors[connector].end(RingEnd::DisplayGone);
    published_.unpublish(connector);
    *found = Tracked{};
    return {Outcome::Done, {}, 0};
}

} // namespace satdisplay::driver

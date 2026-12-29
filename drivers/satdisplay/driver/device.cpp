// SPDX-License-Identifier: MIT
#include "driver/device.h"

#include "driver/trace.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <new>
#include <system_error>

namespace satdisplay::driver {

namespace {

constexpr DWORD ARRIVAL_TIMEOUT_MS = 5'000;
constexpr DWORD DEPARTURE_TIMEOUT_MS = 3'000;
constexpr DWORD TICK_MS = 1'000;
constexpr ULONGLONG HUNDRED_NANOSECONDS_PER_MILLISECOND = 10'000;
constexpr wchar_t RESERVATIONS_VALUE[] = L"ConnectorReservations";
constexpr UINT ENDPOINT_MINOR_VERSION = 2;

Millis unbiasedNow() {
    ULONGLONG hundredNanoseconds = 0;
    QueryUnbiasedInterruptTime(&hundredNanoseconds);
    return hundredNanoseconds / HUNDRED_NANOSECONDS_PER_MILLISECOND;
}

template <typename Request> bool readRequest(const WDFREQUEST request, Request& out) {
    void* buffer = nullptr;
    size_t length = 0;
    if (!NT_SUCCESS(WdfRequestRetrieveInputBuffer(request, sizeof(Request), &buffer, &length)) ||
        length != sizeof(Request)) {
        return false;
    }
    std::memcpy(&out, buffer, sizeof(Request));
    return true;
}

template <typename Reply> void complete(const WDFREQUEST request, const Reply& reply) {
    void* buffer = nullptr;
    if (!NT_SUCCESS(WdfRequestRetrieveOutputBuffer(request, sizeof(Reply), &buffer, nullptr))) {
        WdfRequestComplete(request, STATUS_BUFFER_TOO_SMALL);
        return;
    }
    std::memcpy(buffer, &reply, sizeof(Reply));
    WdfRequestCompleteWithInformation(request, STATUS_SUCCESS, sizeof(Reply));
}

template <typename Reply>
Reply withStatus(const ReplyStatus status, const Invalid detail = Invalid::None) {
    Reply reply{};
    reply.header.status = wire(status);
    reply.header.detail = wire(detail);
    return reply;
}

AdapterLuid ourLuid(const LUID luid) { return AdapterLuid{luid.LowPart, luid.HighPart}; }

struct GrantJob {
    const frames::FrameRing* ring;
    ULONG processId;
    FramesReply* reply;
    bool granted;
};

void grantAsRequestor(const WDFREQUEST, const PVOID context) {
    auto* const job = static_cast<GrantJob*>(context);
    const HANDLE process = OpenProcess(PROCESS_DUP_HANDLE, FALSE, job->processId);
    if (process == nullptr) {
        TraceLoggingWrite(g_trace, "FramesProcessNotOpened",
                          TraceLoggingWinError(GetLastError(), "Error"));
        return;
    }
    job->granted = job->ring->grant(process, *job->reply);
    if (!job->granted) {
        TraceLoggingWrite(g_trace, "FramesNotGranted",
                          TraceLoggingWinError(GetLastError(), "Error"));
    }
    CloseHandle(process);
}

bool grantTo(const WDFREQUEST request, const frames::FrameRing& ring, FramesReply& reply) {
    GrantJob job{&ring, WdfRequestGetRequestorProcessId(request), &reply, false};
    const NTSTATUS impersonated =
        WdfRequestImpersonate(request, SecurityImpersonation, grantAsRequestor, &job);
    if (!NT_SUCCESS(impersonated)) {
        TraceLoggingWrite(g_trace, "FramesImpersonationFailed", TraceLoggingNTStatus(impersonated));
    }
    return NT_SUCCESS(impersonated) && job.granted;
}

class ReservationsValue {
  public:
    ReservationsValue() {
        name_.Buffer = text_.data();
        name_.Length = static_cast<USHORT>((text_.size() - 1) * sizeof(wchar_t));
        name_.MaximumLength = static_cast<USHORT>(text_.size() * sizeof(wchar_t));
    }
    ReservationsValue(const ReservationsValue&) = delete;
    ReservationsValue& operator=(const ReservationsValue&) = delete;
    PCUNICODE_STRING name() const { return &name_; }

  private:
    std::array<wchar_t, std::size(RESERVATIONS_VALUE)> text_ = std::to_array(RESERVATIONS_VALUE);
    UNICODE_STRING name_{};
};

WDFKEY openState(const ACCESS_MASK access) {
    WDFKEY key = nullptr;
    const NTSTATUS opened = WdfDriverOpenPersistentStateRegistryKey(WdfGetDriver(), access,
                                                                    WDF_NO_OBJECT_ATTRIBUTES, &key);
    return NT_SUCCESS(opened) ? key : nullptr;
}

} // namespace

Device::Device(const WDFDEVICE device)
    : device_(device), mailboxes_(frames::makeMailboxes()),
      stack_(mailboxes_ != nullptr ? new (std::nothrow) DisplayStack(mailboxes_) : nullptr),
      book_(loadReservations()), persisted_(book_.reservations()) {}

Device::~Device() {
    stop();
    if (!stackStuck_) { delete stack_; }
    for (const HANDLE event : {wake_, stop_}) {
        if (event != nullptr) { CloseHandle(event); }
    }
}

NTSTATUS Device::start() {
    if (stack_ == nullptr) { return STATUS_INSUFFICIENT_RESOURCES; }
    WDF_IO_QUEUE_CONFIG config;
    WDF_IO_QUEUE_CONFIG_INIT(&config, WdfIoQueueDispatchManual);
    const NTSTATUS queued = WdfIoQueueCreate(device_, &config, WDF_NO_OBJECT_ATTRIBUTES, &queue_);
    if (!NT_SUCCESS(queued)) { return queued; }
    wake_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    stop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (wake_ == nullptr || stop_ == nullptr || !stack_->start()) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    try {
        control_ = std::thread(&Device::serve, this);
    } catch (const std::system_error&) { return STATUS_INSUFFICIENT_RESOURCES; }
    return STATUS_SUCCESS;
}

void Device::stop() {
    if (control_.joinable()) {
        SetEvent(stop_);
        control_.join();
    }
    if (stack_ != nullptr && !stackStopped_) {
        stackStopped_ = true;
        stackStuck_ = !stack_->stop();
    }
    endRings();
}

void Device::endRings() {
    if (mailboxes_ == nullptr) { return; }
    for (frames::RingMailbox& mailbox : mailboxes_->connectors) {
        mailbox.end(RingEnd::DisplayGone);
    }
}

NTSTATUS Device::startAdapter() {
    if (adapterStarting_) { return STATUS_SUCCESS; }
    IDDCX_ENDPOINT_VERSION version{};
    version.Size = sizeof(version);
    version.MinorVer = ENDPOINT_MINOR_VERSION;
    IDDCX_ADAPTER_CAPS caps{};
    caps.Size = sizeof(caps);
    // IddCx 1.10 HDR10 & Wide Color Gamut: advertise FP16 processing capability so
    // Windows enables 10-bit PQ HDR10 on monitors whose target modes report 10 bpc.
    caps.Flags = IDDCX_ADAPTER_FLAGS_CAN_PROCESS_FP16;
    caps.MaxMonitorsSupported = MAX_DISPLAYS;
    caps.EndPointDiagnostics.Size = sizeof(caps.EndPointDiagnostics);
    caps.EndPointDiagnostics.GammaSupport = IDDCX_FEATURE_IMPLEMENTATION_NONE;
    caps.EndPointDiagnostics.TransmissionType = IDDCX_TRANSMISSION_TYPE_WIRED_OTHER;
    caps.EndPointDiagnostics.pEndPointFriendlyName = L"Satellite Display Adapter";
    caps.EndPointDiagnostics.pEndPointManufacturerName = L"TinkerNorth";
    caps.EndPointDiagnostics.pEndPointModelName = L"SatelliteDisplay";
    caps.EndPointDiagnostics.pHardwareVersion = &version;
    caps.EndPointDiagnostics.pFirmwareVersion = &version;
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    IDARG_IN_ADAPTER_INIT in{};
    in.WdfDevice = device_;
    in.pCaps = &caps;
    in.ObjectAttributes = &attributes;
    IDARG_OUT_ADAPTER_INIT out{};
    const NTSTATUS started = IddCxAdapterInitAsync(&in, &out);
    adapterStarting_ = NT_SUCCESS(started);
    TraceLoggingWrite(g_trace, "AdapterInitAsync", TraceLoggingNTStatus(started));
    return started;
}

void Device::adapterStarted(const IDDCX_ADAPTER adapter, const NTSTATUS status) {
    TraceLoggingWrite(g_trace, "AdapterInitFinished", TraceLoggingNTStatus(status));
    if (NT_SUCCESS(status) && stack_ != nullptr) { stack_->adapterReady(adapter); }
}

void Device::take(const WDFREQUEST request) {
    const NTSTATUS forwarded = WdfRequestForwardToIoQueue(request, queue_);
    if (!NT_SUCCESS(forwarded)) {
        WdfRequestComplete(request, forwarded);
        return;
    }
    SetEvent(wake_);
}

std::optional<DisplaySpec> Device::specOf(const std::span<const std::uint8_t> edid) const {
    return stack_ == nullptr ? std::nullopt : stack_->published().find(edid);
}

std::optional<DisplaySpec> Device::specAt(const std::uint32_t connector) const {
    return stack_ == nullptr ? std::nullopt : stack_->published().at(connector);
}

void Device::serve() {
    const std::array<HANDLE, 2> waits{wake_, stop_};
    for (;;) {
        const DWORD woke =
            WaitForMultipleObjects(static_cast<DWORD>(waits.size()), waits.data(), FALSE, TICK_MS);
        if (woke != WAIT_OBJECT_0 && woke != WAIT_TIMEOUT) { return; }
        serveRequests();
        tick();
    }
}

void Device::serveRequests() {
    WDFREQUEST request = nullptr;
    while (WaitForSingleObject(stop_, 0) == WAIT_TIMEOUT &&
           NT_SUCCESS(WdfIoQueueRetrieveNextRequest(queue_, &request))) {
        handle(request);
    }
}

template <typename Request, typename Reply>
void Device::answer(const WDFREQUEST request, Reply (Device::* const reply)(const Request&)) {
    Request in{};
    if (!readRequest(request, in)) {
        WdfRequestComplete(request, STATUS_INVALID_PARAMETER);
        return;
    }
    complete(request, (this->*reply)(in));
}

void Device::handle(const WDFREQUEST request) {
    WDF_REQUEST_PARAMETERS parameters;
    WDF_REQUEST_PARAMETERS_INIT(&parameters);
    WdfRequestGetParameters(request, &parameters);
    switch (parameters.Parameters.DeviceIoControl.IoControlCode) {
    case IOCTL_VERSION:
        answer(request, &Device::version);
        return;
    case IOCTL_CREATE:
        answer(request, &Device::create);
        return;
    case IOCTL_REMOVE:
        answer(request, &Device::remove);
        return;
    case IOCTL_FEED:
        answer(request, &Device::feed);
        return;
    case IOCTL_RELEASE:
        answer(request, &Device::release);
        return;
    case IOCTL_RECLAIM:
        answer(request, &Device::reclaim);
        return;
    case IOCTL_QUERY:
        answer(request, &Device::query);
        return;
    case IOCTL_FRAMES_OPEN:
        openFrames(request);
        return;
    case IOCTL_FRAMES_CLOSE:
        answer(request, &Device::closeFrames);
        return;
    default:
        WdfRequestComplete(request, STATUS_INVALID_DEVICE_REQUEST);
        return;
    }
}

bool Device::healthy() const { return stack_->adapterIsReady() && !stack_->busy(); }

VersionReply Device::version(const VersionRequest& request) {
    if (const Invalid invalid = validate(request); invalid != Invalid::None) {
        return withStatus<VersionReply>(ReplyStatus::InvalidRequest, invalid);
    }
    VersionReply reply{};
    reply.healthy = healthy() ? 1U : 0U;
    return reply;
}

DisplayReply Device::create(const CreateRequest& request) {
    if (const Invalid invalid = validate(request); invalid != Invalid::None) {
        return withStatus<DisplayReply>(ReplyStatus::InvalidRequest, invalid);
    }
    if (!stack_->adapterIsReady()) {
        return withStatus<DisplayReply>(ReplyStatus::AdapterNotReady);
    }
    if (stack_->busy()) { return withStatus<DisplayReply>(ReplyStatus::DriverUnhealthy); }
    const Admission admission = book_.create(request, unbiasedNow());
    if (admission.status != ReplyStatus::Ok || !admission.arrive) {
        return withStatus<DisplayReply>(admission.status);
    }
    persist();
    return bringUp(*admission.arrive);
}

DisplayReply Device::bringUp(const DisplaySpec& spec) {
    const StackResult result = stack_->arrive(spec, ARRIVAL_TIMEOUT_MS);
    if (result.outcome == Outcome::Done) {
        book_.arrived(spec.displayId, spec.generation, ourLuid(result.adapter), result.targetId);
        return book_.describe(spec.displayId);
    }
    if (result.outcome == Outcome::TimedOut) {
        return withStatus<DisplayReply>(ReplyStatus::DisplayStackTimedOut);
    }
    book_.arrivalFailed(spec.displayId, spec.generation);
    return withStatus<DisplayReply>(ReplyStatus::DisplayStackFailed);
}

StatusReply Device::remove(const RemoveRequest& request) {
    if (const Invalid invalid = validate(request); invalid != Invalid::None) {
        return withStatus<StatusReply>(ReplyStatus::InvalidRequest, invalid);
    }
    if (const ReplyStatus status = book_.remove(request); status != ReplyStatus::Ok) {
        return withStatus<StatusReply>(status);
    }
    return departNow(request.displayId) ? StatusReply{}
                                        : withStatus<StatusReply>(ReplyStatus::DisplayStackFailed);
}

StatusReply Device::feed(const FeedRequest& request) {
    if (const Invalid invalid = validate(request); invalid != Invalid::None) {
        return withStatus<StatusReply>(ReplyStatus::InvalidRequest, invalid);
    }
    return withStatus<StatusReply>(book_.feed(request, unbiasedNow()));
}

StatusReply Device::release(const ReleaseRequest& request) {
    if (const Invalid invalid = validate(request); invalid != Invalid::None) {
        return withStatus<StatusReply>(ReplyStatus::InvalidRequest, invalid);
    }
    const ReplyStatus status = book_.release(request);
    if (status == ReplyStatus::Ok) { runDepartures(); }
    return withStatus<StatusReply>(status);
}

DisplayReply Device::reclaim(const ReclaimRequest& request) {
    if (const Invalid invalid = validate(request); invalid != Invalid::None) {
        return withStatus<DisplayReply>(ReplyStatus::InvalidRequest, invalid);
    }
    const Reclaimed reclaimed = book_.reclaim(request, unbiasedNow());
    return reclaimed.status == ReplyStatus::Ok ? reclaimed.reply
                                               : withStatus<DisplayReply>(reclaimed.status);
}

QueryReply Device::query(const QueryRequest& request) {
    if (const Invalid invalid = validate(request); invalid != Invalid::None) {
        return withStatus<QueryReply>(ReplyStatus::InvalidRequest, invalid);
    }
    return book_.query();
}

void Device::openFrames(const WDFREQUEST request) {
    FramesOpenRequest in{};
    if (!readRequest(request, in)) {
        WdfRequestComplete(request, STATUS_INVALID_PARAMETER);
        return;
    }
    complete(request, framesFor(request, in));
}

FramesReply Device::framesFor(const WDFREQUEST request, const FramesOpenRequest& in) {
    if (const Invalid invalid = validate(in); invalid != Invalid::None) {
        return withStatus<FramesReply>(ReplyStatus::InvalidRequest, invalid);
    }
    const FrameAccess access =
        book_.frameAccess(in.leaseId, in.displayId, in.capability, unbiasedNow());
    if (access.status != ReplyStatus::Ok) { return withStatus<FramesReply>(access.status); }
    frames::RingMailbox& mailbox = mailboxes_->connectors[access.connectorIndex];
    const std::optional<frames::ShownFrames> shown = mailbox.shown();
    if (!shown) { return withStatus<FramesReply>(ReplyStatus::DisplayNotShown); }
    const std::shared_ptr<frames::FrameRing> ring =
        shown->onGpu ? frames::FrameRing::make(shown->shape, nextRing_++) : nullptr;
    FramesReply reply{};
    if (ring == nullptr || !grantTo(request, *ring, reply)) {
        return withStatus<FramesReply>(ReplyStatus::FramesUnavailable);
    }
    mailbox.offer(ring);
    TraceLoggingWrite(g_trace, "FramesOpened", TraceLoggingUInt64(reply.ringGeneration, "Ring"),
                      TraceLoggingUInt32(reply.width, "Width"),
                      TraceLoggingUInt32(reply.height, "Height"));
    return reply;
}

StatusReply Device::closeFrames(const FramesCloseRequest& request) {
    if (const Invalid invalid = validate(request); invalid != Invalid::None) {
        return withStatus<StatusReply>(ReplyStatus::InvalidRequest, invalid);
    }
    const FrameAccess access =
        book_.frameAccess(request.leaseId, request.displayId, request.capability, unbiasedNow());
    if (access.status != ReplyStatus::Ok) { return withStatus<StatusReply>(access.status); }
    mailboxes_->connectors[access.connectorIndex].close(request.ringGeneration);
    return StatusReply{};
}

bool Device::departNow(const std::uint64_t displayId) {
    runDepartures();
    const QueryReply state = book_.query();
    return std::none_of(
        state.displays.begin(), state.displays.begin() + state.count,
        [displayId](const DisplayState& display) { return display.displayId == displayId; });
}

void Device::runDepartures() {
    for (const Departure& departure : book_.departures()) {
        if (stack_->busy() || WaitForSingleObject(stop_, 0) == WAIT_OBJECT_0) { return; }
        if (stack_->depart(departure, DEPARTURE_TIMEOUT_MS).outcome == Outcome::Done) {
            book_.departed(departure.displayId, departure.generation);
        }
    }
}

void Device::collectLate() {
    const std::optional<LateResult> late = stack_->late();
    if (!late) { return; }
    const bool done = late->result.outcome == Outcome::Done;
    if (!late->arrival) {
        if (done) { book_.departed(late->displayId, late->generation); }
        return;
    }
    if (done) {
        book_.arrived(late->displayId, late->generation, ourLuid(late->result.adapter),
                      late->result.targetId);
    } else {
        book_.arrivalFailed(late->displayId, late->generation);
    }
}

void Device::tick() {
    collectLate();
    book_.expire(unbiasedNow());
    runDepartures();
}

void Device::persist() {
    if (book_.reservations() == persisted_) { return; }
    const WDFKEY key = openState(KEY_SET_VALUE);
    if (key == nullptr) { return; }
    auto bytes = reservationBytes(book_.reservations());
    const ReservationsValue value;
    const NTSTATUS written = WdfRegistryAssignValue(key, value.name(), REG_BINARY,
                                                    static_cast<ULONG>(bytes.size()), bytes.data());
    WdfRegistryClose(key);
    if (NT_SUCCESS(written)) { persisted_ = book_.reservations(); }
}

Reservations Device::loadReservations() const {
    const WDFKEY key = openState(KEY_QUERY_VALUE);
    if (key == nullptr) { return {}; }
    std::array<std::uint8_t, RESERVATION_BYTES> bytes{};
    ULONG length = 0;
    ULONG type = 0;
    const ReservationsValue value;
    const NTSTATUS read = WdfRegistryQueryValue(key, value.name(), static_cast<ULONG>(bytes.size()),
                                                bytes.data(), &length, &type);
    WdfRegistryClose(key);
    if (!NT_SUCCESS(read) || type != REG_BINARY) { return {}; }
    return reservationsFrom(std::span<const std::uint8_t>(bytes.data(), length))
        .value_or(Reservations{});
}

} // namespace satdisplay::driver

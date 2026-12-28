// SPDX-License-Identifier: MIT
#pragma once

#include "core/lease_book.h"
#include "driver/display_stack.h"
#include "driver/wdf.h"
#include "frames/ring_mailbox.h"

#include <memory>
#include <span>
#include <thread>

namespace satdisplay::driver {

class Device {
  public:
    explicit Device(WDFDEVICE device);
    ~Device();

    Device(const Device&) = delete;
    Device& operator=(const Device&) = delete;

    NTSTATUS start();
    void stop();
    NTSTATUS startAdapter();
    void adapterStarted(IDDCX_ADAPTER adapter, NTSTATUS status);
    void take(WDFREQUEST request);
    std::optional<DisplaySpec> specOf(std::span<const std::uint8_t> edid) const;
    std::optional<DisplaySpec> specAt(std::uint32_t connector) const;

  private:
    void serve();
    void serveRequests();
    void handle(WDFREQUEST request);
    template <typename Request, typename Reply>
    void answer(WDFREQUEST request, Reply (Device::*reply)(const Request&));

    VersionReply version(const VersionRequest& request);
    DisplayReply create(const CreateRequest& request);
    StatusReply remove(const RemoveRequest& request);
    StatusReply feed(const FeedRequest& request);
    StatusReply release(const ReleaseRequest& request);
    DisplayReply reclaim(const ReclaimRequest& request);
    QueryReply query(const QueryRequest& request);
    void openFrames(WDFREQUEST request);
    FramesReply framesFor(WDFREQUEST request, const FramesOpenRequest& in);
    StatusReply closeFrames(const FramesCloseRequest& request);
    void endRings();

    DisplayReply bringUp(const DisplaySpec& spec);
    bool departNow(std::uint64_t displayId);
    void runDepartures();
    void collectLate();
    void tick();
    bool healthy() const;
    void persist();
    Reservations loadReservations() const;

    WDFDEVICE device_;
    WDFQUEUE queue_{};
    const std::shared_ptr<frames::FrameMailboxes> mailboxes_;
    DisplayStack* const stack_;
    LeaseBook book_;
    Reservations persisted_{};
    HANDLE wake_{nullptr};
    HANDLE stop_{nullptr};
    std::thread control_;
    std::uint64_t nextRing_{1};
    bool adapterStarting_{};
    bool stackStopped_{};
    bool stackStuck_{};
};

} // namespace satdisplay::driver

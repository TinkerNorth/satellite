// SPDX-License-Identifier: LGPL-3.0-or-later

// Windows integration test for WindowsVirtualDisplayPort (via TestTransport
// backed by real unnamed Win32 shared-memory sections and events) and
// VDisplayPictureAdapter's lock-free AU ring drain, hardware cursor section,
// Layer-1 frame-delivered notifications, and 6-level recovery transitions.
#ifdef _WIN32

#include "broker_protocol.h"
#include "core/screen/vdisplay_wire.h"
#include "platform/windows/screen/vdisplay_broker_client.h"
#include "platform/windows/screen/vdisplay_picture_adapter.h"
#include "test_util.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <span>
#include <string>
#include <thread>
#include <vector>

using namespace satellite::screen;
using namespace satellite::screen::win;
using namespace satellite::vdisplay;

namespace {

class RecordingPictureSink final : public IPictureSink {
  public:
    void queueOrder(const PictureOrder& order) noexcept {
        pendingOrder_ = order;
        hasOrder_.store(true, std::memory_order_release);
    }

    std::optional<PictureOrder> takeOrder(bool /*fresh*/) noexcept override {
        if (!hasOrder_.exchange(false, std::memory_order_acq_rel)) return std::nullopt;
        return pendingOrder_;
    }

    void onPicture(const EncodedPicture& picture) noexcept override {
        const size_t idx = frameCount_.load(std::memory_order_relaxed);
        if (idx == 0U) {
            const size_t n = std::min(picture.annexB.size(), firstFrameBuf_.size());
            if (n > 0U) std::memcpy(firstFrameBuf_.data(), picture.annexB.data(), n);
            firstFrameLen_.store(n, std::memory_order_release);
        }
        lastHdr10_.store(picture.hdr10, std::memory_order_release);
        lastCaptureWaitUs_.store(picture.captureWaitUs, std::memory_order_release);
        lastEncodeUs_.store(picture.encodeUs, std::memory_order_release);
        const size_t total = frameCount_.fetch_add(1U, std::memory_order_acq_rel) + 1U;
        if (stopAfterFrames_ > 0U && total >= stopAfterFrames_ && stopFlag_ != nullptr) {
            stopFlag_->store(true, std::memory_order_release);
        }
    }

    void onCannot() noexcept override { cannotCount_.fetch_add(1U, std::memory_order_relaxed); }
    void onLeftOut() noexcept override { leftOutCount_.fetch_add(1U, std::memory_order_relaxed); }
    void onBlocked(bool) noexcept override {}
    void onFailed(PictureStage, int64_t code) noexcept override {
        lastErrorCode_.store(code, std::memory_order_release);
    }

    void stopAfter(size_t n, std::atomic<bool>* flag) noexcept {
        stopAfterFrames_ = n;
        stopFlag_ = flag;
    }

    size_t frameCount() const noexcept { return frameCount_.load(std::memory_order_acquire); }
    std::vector<uint8_t> firstFrameBytes() const {
        const size_t n = firstFrameLen_.load(std::memory_order_acquire);
        return {firstFrameBuf_.begin(), firstFrameBuf_.begin() + static_cast<ptrdiff_t>(n)};
    }
    bool lastHdr10() const noexcept { return lastHdr10_.load(std::memory_order_acquire); }
    uint32_t lastCaptureWaitUs() const noexcept {
        return lastCaptureWaitUs_.load(std::memory_order_acquire);
    }
    uint32_t lastEncodeUs() const noexcept { return lastEncodeUs_.load(std::memory_order_acquire); }

  private:
    PictureOrder pendingOrder_{};
    std::atomic<bool> hasOrder_{false};
    std::atomic<size_t> frameCount_{0U};
    std::array<uint8_t, 64> firstFrameBuf_{};
    std::atomic<size_t> firstFrameLen_{0U};
    std::atomic<bool> lastHdr10_{false};
    std::atomic<uint32_t> lastCaptureWaitUs_{0U};
    std::atomic<uint32_t> lastEncodeUs_{0U};
    size_t stopAfterFrames_ = 0U;
    std::atomic<bool>* stopFlag_ = nullptr;
    std::atomic<uint32_t> cannotCount_{0U};
    std::atomic<uint32_t> leftOutCount_{0U};
    std::atomic<int64_t> lastErrorCode_{0};
};

struct InMemoryVDisplayIpc {
    static constexpr uint32_t TEST_SLOTS = 4U;
    static constexpr uint32_t TEST_SLOT_PAYLOAD = 64U * 1024U;
    size_t ringBytes = 0U;

    UniqueHandle controlMap;
    UniqueHandle ringMap;
    UniqueHandle cursorMap;
    UniqueHandle orderEvent;
    UniqueHandle auReadyEvent;
    UniqueHandle cursorEvent;

    VDisplayControlBlock* control = nullptr;
    uint8_t* ring = nullptr;
    uint8_t* cursor = nullptr;

    bool create() {
        ringBytes = vdisplayAuRingBytes(TEST_SLOTS, TEST_SLOT_PAYLOAD);
        controlMap.reset(CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0U,
                                            static_cast<DWORD>(VDISPLAY_CONTROL_SECTION_BYTES),
                                            nullptr));
        ringMap.reset(CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0U,
                                         static_cast<DWORD>(ringBytes), nullptr));
        cursorMap.reset(CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0U,
                                           static_cast<DWORD>(VDISPLAY_CURSOR_SECTION_BYTES),
                                           nullptr));
        orderEvent.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
        auReadyEvent.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
        cursorEvent.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
        if (!controlMap || !ringMap || !cursorMap || !orderEvent || !auReadyEvent || !cursorEvent) {
            return false;
        }
        void* const controlRaw = MapViewOfFile(controlMap.get(), FILE_MAP_ALL_ACCESS, 0U, 0U,
                                               VDISPLAY_CONTROL_SECTION_BYTES);
        ring = static_cast<uint8_t*>(
            MapViewOfFile(ringMap.get(), FILE_MAP_ALL_ACCESS, 0U, 0U, ringBytes));
        cursor = static_cast<uint8_t*>(MapViewOfFile(cursorMap.get(), FILE_MAP_ALL_ACCESS, 0U, 0U,
                                                     VDISPLAY_CURSOR_SECTION_BYTES));
        if (controlRaw == nullptr || ring == nullptr || cursor == nullptr) return false;

        std::memset(controlRaw, 0, VDISPLAY_CONTROL_SECTION_BYTES);
        control = static_cast<VDisplayControlBlock*>(controlRaw);
        std::memset(ring, 0, ringBytes);
        std::memset(cursor, 0, VDISPLAY_CURSOR_SECTION_BYTES);

        const uint32_t ver[4] = {1U, 0U, 0U, 100U};
        initControlBlock(*control, ver,
                         VDISPLAY_CAP_IN_DRIVER_ENCODE | VDISPLAY_CAP_HDR10 |
                             VDISPLAY_CAP_HW_CURSOR);
        if (!initAuRing(std::span<uint8_t>(ring, ringBytes), TEST_SLOTS, TEST_SLOT_PAYLOAD)) {
            return false;
        }

        VDisplayStatusSnapshot st{};
        st.state = VDISPLAY_STATE_STREAMING;
        st.activeWidth = 1920U;
        st.activeHeight = 1080U;
        st.activeRefreshHz = 120U;
        writeDriverStatus(control->status, st);
        return true;
    }

    MappedVDisplayIpc view() const noexcept {
        MappedVDisplayIpc m;
        m.control = control;
        m.auRing = ring;
        m.auRingBytes = ringBytes;
        m.cursorSection = cursor;
        m.orderEvent = orderEvent.get();
        m.auReadyEvent = auReadyEvent.get();
        m.cursorEvent = cursorEvent.get();
        m.ownedHandles = false;
        return m;
    }

    ~InMemoryVDisplayIpc() {
        if (control != nullptr) UnmapViewOfFile(control);
        if (ring != nullptr) UnmapViewOfFile(ring);
        if (cursor != nullptr) UnmapViewOfFile(cursor);
    }
};

void testVirtualDisplayPortAndLockFreeAuRing() {
    TEST("WindowsVirtualDisplayPort + VDisplayPictureAdapter drain AUs and cursor updates");
    InMemoryVDisplayIpc ipc;
    EXPECT(ipc.create());

    WindowsVirtualDisplayPort port;
    WindowsVirtualDisplayPort::TestTransport transport;
    transport.roundTrip = [](const std::string& reqJson) -> std::string {
        const auto req = parseBrokerRequest(reqJson);
        BrokerResponse resp;
        if (req) resp.requestId = req->requestId;
        resp.ok = true;
        resp.driverInstalled = true;
        resp.driverHealthy = true;
        resp.driverVersion = "1.0.0.100";
        resp.inDriverEncode = true;
        resp.hdr10Supported = true;
        resp.maxRefreshHz = 240U;
        resp.displayId = "disp:cafebabe";
        resp.activeWidth = req ? req->width : 1920U;
        resp.activeHeight = req ? req->height : 1080U;
        resp.activeRefreshHz = req ? req->refreshHz : 120U;
        return serializeBrokerResponse(resp);
    };
    transport.mapSections = [&ipc](MappedVDisplayIpc& outIpc) -> bool {
        outIpc = ipc.view();
        return true;
    };
    port.setTestTransport(std::move(transport));

    const VirtualDisplayDriverInfo info = port.probeDriver();
    EXPECT(info.installed);
    EXPECT_EQ(info.id, VirtualDisplayDriverId::Satellite);
    EXPECT(info.inDriverEncode);

    VirtualDisplayStartSpec spec;
    spec.strategy = DisplayStrategy::VirtualDriverEncode;
    spec.mode.width = 1920U;
    spec.mode.height = 1080U;
    spec.mode.streamFps = 60U;
    spec.mode.virtualRefreshHz = 120U;
    spec.mode.hdr10 = true;

    std::string err;
    const VirtualDisplayState st = port.startVirtualDisplay(spec, err);
    EXPECT(st.active);
    EXPECT_EQ(st.displayId, "disp:cafebabe");
    EXPECT(port.mappedIpc().valid());

    PictureStart startSpec;
    startSpec.video.codec = VideoCodec::Hevc;
    startSpec.video.width = 1920U;
    startSpec.video.height = 1080U;
    startSpec.video.fps = 60U;
    startSpec.video.hdr10 = true;
    startSpec.displayStrategy = DisplayStrategy::VirtualDriverEncode;
    startSpec.cursorChannel = true;

    VDisplayPictureAdapter adapter;
    EXPECT(adapter.prepare(port.mappedIpc(), startSpec));

    RecordingPictureSink sink;
    std::atomic<bool> stopFlag{false};
    sink.stopAfter(1U, &stopFlag);

    PictureOrder order;
    order.kind = PictureOrderKind::Keyframe;
    order.frame = 7U;
    order.refFrame = 0U;
    order.bitsPerSecond = 15'000'000ULL;
    sink.queueOrder(order);

    const std::vector<uint8_t> fakeHevcAu = {0x00, 0x00, 0x00, 0x01, 0x26, 0x01, 0xAF, 0xDE};
    std::atomic<uint64_t> deliveredCallbackCount{0ULL};
    std::atomic<uint32_t> cursorCallbackCount{0U};

    // Simulated driver thread: waits for order in VDisplayOrderMailbox, publishes
    // cursor shape + encoded AU into lock-free VDisplayAuRing, and signals events.
    std::thread fakeDriver([&]() {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (std::chrono::steady_clock::now() < deadline &&
               !stopFlag.load(std::memory_order_acquire)) {
            VDisplayOrderSnapshot snap{};
            if (readOrderMailbox(ipc.control->order, snap) && snap.orderId != 0U) {
                const std::vector<uint8_t> cursorPixels(size_t{4} * size_t{4} * size_t{4}, 0xFFU);
                VDisplayCursorSnapshot cur{};
                cur.shapeGen = 1U;
                cur.visible = true;
                cur.kind = 1U;
                cur.x = 123;
                cur.y = 456;
                cur.width = 4U;
                cur.height = 4U;
                cur.pitch = 16U;
                cur.shapeBytes = static_cast<uint32_t>(cursorPixels.size());
                writeCursorSection(std::span<uint8_t>(ipc.cursor, VDISPLAY_CURSOR_SECTION_BYTES),
                                   cur, cursorPixels);
                SetEvent(ipc.cursorEvent.get());

                VDisplayAuSlotHeader hdr{};
                hdr.orderId = snap.orderId;
                hdr.frame = snap.frame;
                hdr.refFrame = 0U;
                hdr.captureWaitUs = 450U;
                hdr.encodeUs = 1200U;
                hdr.flags = VDISPLAY_AU_FLAG_KEYFRAME | VDISPLAY_AU_FLAG_HDR10;
                hdr.payloadBytes = static_cast<uint32_t>(fakeHevcAu.size());
                pushAuRing(std::span<uint8_t>(ipc.ring, ipc.ringBytes), hdr, fakeHevcAu);
                SetEvent(ipc.auReadyEvent.get());
                return;
            }
            WaitForSingleObject(ipc.orderEvent.get(), 10U);
        }
    });

    UniqueHandle localOrderEv(CreateEventW(nullptr, FALSE, TRUE, nullptr));
    const VDisplayLoopOutcome outcome = adapter.runLoop(
        port, sink, localOrderEv.get(), stopFlag,
        [&](uint64_t total) { deliveredCallbackCount.store(total, std::memory_order_release); },
        [&](const VDisplayCursorUpdate& u) {
            if (u.meta.visible && u.meta.x == 123 && u.meta.y == 456) {
                cursorCallbackCount.fetch_add(1U, std::memory_order_relaxed);
            }
        });

    fakeDriver.join();
    port.stopVirtualDisplay();

    EXPECT_EQ(outcome, VDisplayLoopOutcome::Stopped);
    EXPECT_EQ(sink.frameCount(), size_t{1U});
    EXPECT(sink.firstFrameBytes() == fakeHevcAu);
    EXPECT(sink.lastHdr10());
    EXPECT_EQ(sink.lastCaptureWaitUs(), 450U);
    EXPECT_EQ(sink.lastEncodeUs(), 1200U);
    EXPECT_EQ(deliveredCallbackCount.load(std::memory_order_acquire), 1ULL);
    EXPECT(cursorCallbackCount.load(std::memory_order_relaxed) >= 1U);
}

void testRecoveryOnDriverDeparture() {
    TEST("driver FAILED status transitions VDisplayPictureAdapter to FallbackToPhysicalMirror");
    InMemoryVDisplayIpc ipc;
    EXPECT(ipc.create());

    VDisplayStatusSnapshot failed{};
    failed.state = VDISPLAY_STATE_FAILED;
    failed.lastErrorCode = static_cast<int64_t>(E_FAIL);
    writeDriverStatus(ipc.control->status, failed);

    WindowsVirtualDisplayPort port;
    WindowsVirtualDisplayPort::TestTransport transport;
    transport.roundTrip = [](const std::string& reqJson) -> std::string {
        const auto req = parseBrokerRequest(reqJson);
        BrokerResponse resp;
        if (req) resp.requestId = req->requestId;
        resp.ok = true;
        resp.driverInstalled = true;
        resp.driverHealthy = true;
        resp.inDriverEncode = true;
        resp.displayId = "disp:cafebabe";
        return serializeBrokerResponse(resp);
    };
    transport.mapSections = [&ipc](MappedVDisplayIpc& outIpc) -> bool {
        outIpc = ipc.view();
        return true;
    };
    port.setTestTransport(std::move(transport));

    VirtualDisplayStartSpec spec;
    spec.strategy = DisplayStrategy::Auto;
    std::string err;
    EXPECT(port.startVirtualDisplay(spec, err).active);

    PictureStart startSpec;
    startSpec.displayStrategy = DisplayStrategy::Auto;
    VDisplayPictureAdapter adapter;
    EXPECT(adapter.prepare(port.mappedIpc(), startSpec));

    RecordingPictureSink sink;
    std::atomic<bool> stopFlag{false};
    UniqueHandle localOrderEv(CreateEventW(nullptr, FALSE, TRUE, nullptr));
    const VDisplayLoopOutcome outcome = adapter.runLoop(port, sink, localOrderEv.get(), stopFlag);
    port.stopVirtualDisplay();

    EXPECT_EQ(outcome, VDisplayLoopOutcome::FallbackToPhysicalMirror);
}

} // namespace

int main() {
    return satellite::test::runMain("test_vdisplay_adapter", [] {
        testVirtualDisplayPortAndLockFreeAuRing();
        testRecoveryOnDriverDeparture();
    });
}

#else

int main() { return 0; }

#endif

// SPDX-License-Identifier: LGPL-3.0-or-later

#include "core/byte_order.h"
#include "gamestream/gs_control_server.h"
#include "gamestream/gs_host.h"
#include "net/net_compat.h"
#include "test_util.h"

#include <array>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string>
#include <vector>

using namespace satellite::gamestream;

namespace {

thread_local bool g_countAllocs = false;
thread_local size_t g_allocCount = 0U;

struct NoAllocScope {
    NoAllocScope() noexcept {
        g_allocCount = 0U;
        g_countAllocs = true;
    }
    ~NoAllocScope() noexcept { g_countAllocs = false; }
    size_t count() const noexcept { return g_allocCount; }
};

void* gsAlloc(size_t size) noexcept {
    if (g_countAllocs) { ++g_allocCount; }
    return std::malloc(size == 0U ? 1U : size);
}

void* gsOrThrow(void* p) {
    if (p == nullptr) { throw std::bad_alloc(); }
    return p;
}

void (*volatile const gsFree)(void*) = std::free;

} // namespace

void* operator new(size_t sz) { return gsOrThrow(gsAlloc(sz)); }
void* operator new[](size_t sz) { return gsOrThrow(gsAlloc(sz)); }
void* operator new(size_t sz, const std::nothrow_t&) noexcept { return gsAlloc(sz); }
void* operator new[](size_t sz, const std::nothrow_t&) noexcept { return gsAlloc(sz); }
void operator delete(void* p) noexcept { gsFree(p); }
void operator delete[](void* p) noexcept { gsFree(p); }
void operator delete(void* p, size_t) noexcept { gsFree(p); }
void operator delete[](void* p, size_t) noexcept { gsFree(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { gsFree(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept { gsFree(p); }

namespace {

void putF32Le(uint8_t* dst, float v) noexcept {
    uint32_t raw = 0U;
    std::memcpy(&raw, &v, sizeof(raw));
    satellite::writeLE32(dst, raw);
}

size_t buildInputHeader(uint8_t* out, uint32_t inputType, size_t bodyLen) noexcept {
    const size_t dataSize = 4U + bodyLen;
    satellite::writeLE16(out + 0, PKT_INPUT_DATA);
    satellite::writeLE16(out + 2, static_cast<uint16_t>(4U + dataSize));
    satellite::writeBE32(out + 4, static_cast<uint32_t>(dataSize));
    satellite::writeLE32(out + 8, inputType);
    return 12U;
}

std::vector<uint8_t> wrapEnetReliable(uint16_t peerId, uint8_t channel, uint16_t relSeq,
                                      const uint8_t* payload, size_t len) {
    std::vector<uint8_t> out(4U + 6U + len, 0U);
    satellite::writeBE16(out.data() + 0,
                         static_cast<uint16_t>(peerId | ENET_HEADER_FLAG_SENT_TIME));
    satellite::writeBE16(out.data() + 2, 123U);
    out[4] = static_cast<uint8_t>(ENET_CMD_SEND_RELIABLE | ENET_CMD_FLAG_ACKNOWLEDGE);
    out[5] = channel;
    satellite::writeBE16(out.data() + 6, relSeq);
    satellite::writeBE16(out.data() + 8, static_cast<uint16_t>(len));
    std::memcpy(out.data() + 10, payload, len);
    return out;
}

std::vector<uint8_t> buildEnetConnect(uint16_t clientPeerId, uint32_t connectId,
                                      uint32_t connectData) {
    std::vector<uint8_t> out(4U + 48U, 0U);
    satellite::writeBE16(out.data() + 0, static_cast<uint16_t>(ENET_PEER_ID_UNALLOCATED |
                                                               ENET_HEADER_FLAG_SENT_TIME));
    satellite::writeBE16(out.data() + 2, 1U);
    uint8_t* cmd = out.data() + 4;
    cmd[0] = static_cast<uint8_t>(ENET_CMD_CONNECT | ENET_CMD_FLAG_ACKNOWLEDGE);
    cmd[1] = 0xFFU;
    satellite::writeBE16(cmd + 2, 1U);
    satellite::writeBE16(cmd + 4, clientPeerId);
    satellite::writeBE32(cmd + 40, connectId);
    satellite::writeBE32(cmd + 44, connectData);
    return out;
}

class RecordingInputBridge final : public IGameStreamInputBridge {
  public:
    void onGamepad(const GamepadState& s) noexcept override {
        lastGamepad = s;
        ++gamepadCount;
    }
    void onControllerArrival(const ControllerArrivalEvent& e) noexcept override {
        lastArrival = e;
        ++arrivalCount;
    }
    void onControllerTouchpad(const ControllerTouchpadEvent& e) noexcept override {
        lastCtrlTouch = e;
        ++ctrlTouchCount;
    }
    void onControllerMotion(const ControllerMotionEvent& e) noexcept override {
        lastMotion = e;
        ++motionCount;
    }
    void onControllerBattery(const ControllerBatteryEvent& e) noexcept override {
        lastBattery = e;
        ++batteryCount;
    }
    void onKeyboard(const KeyboardEvent& e) noexcept override {
        lastKey = e;
        ++keyCount;
    }
    void onUtf8Text(const Utf8TextEvent& e) noexcept override {
        lastUtf8 = e;
        ++utf8Count;
    }
    void onRelativeMouse(const RelativeMouseEvent& e) noexcept override {
        lastRelMouse = e;
        ++relMouseCount;
    }
    void onAbsoluteMouse(const AbsoluteMouseEvent& e) noexcept override {
        lastAbsMouse = e;
        ++absMouseCount;
    }
    void onMouseButton(const MouseButtonEvent& e) noexcept override {
        lastMouseBtn = e;
        ++mouseBtnCount;
    }
    void onMouseScroll(const MouseScrollEvent& e) noexcept override {
        lastScroll = e;
        ++scrollCount;
    }
    void onTouch(const TouchEvent& e) noexcept override {
        lastTouch = e;
        ++touchCount;
    }
    void onPen(const PenEvent& e) noexcept override {
        lastPen = e;
        ++penCount;
    }
    void onClipboardSet(std::string_view utf8) noexcept override {
        const size_t n = std::min<size_t>(utf8.size(), clipboardBuf.size());
        std::memcpy(clipboardBuf.data(), utf8.data(), n);
        clipboardLen = n;
        ++clipboardCount;
    }
    size_t readClipboard(char*, size_t) noexcept override { return 0U; }

    GamepadState lastGamepad{};
    ControllerArrivalEvent lastArrival{};
    ControllerTouchpadEvent lastCtrlTouch{};
    ControllerMotionEvent lastMotion{};
    ControllerBatteryEvent lastBattery{};
    KeyboardEvent lastKey{};
    Utf8TextEvent lastUtf8{};
    RelativeMouseEvent lastRelMouse{};
    AbsoluteMouseEvent lastAbsMouse{};
    MouseButtonEvent lastMouseBtn{};
    MouseScrollEvent lastScroll{};
    TouchEvent lastTouch{};
    PenEvent lastPen{};
    std::array<char, 128> clipboardBuf{};
    size_t clipboardLen = 0U;

    int gamepadCount = 0;
    int arrivalCount = 0;
    int ctrlTouchCount = 0;
    int motionCount = 0;
    int batteryCount = 0;
    int keyCount = 0;
    int utf8Count = 0;
    int relMouseCount = 0;
    int absMouseCount = 0;
    int mouseBtnCount = 0;
    int scrollCount = 0;
    int touchCount = 0;
    int penCount = 0;
    int clipboardCount = 0;
};

class RecordingMediaBridge final : public IGameStreamMediaBridge {
  public:
    bool startSession(const LaunchRequest&) override { return true; }
    bool applyStreamParams(const RtspSessionParams&) override { return true; }
    void stopSession() override {}
    uint32_t currentAppId() const override { return 0U; }
    void onVideoFeedback(const VideoFeedbackEvent& ev) noexcept override {
        lastFeedback = ev;
        ++feedbackCount;
    }
    VideoFeedbackEvent lastFeedback{};
    int feedbackCount = 0;
};

struct OutboundCapture {
    struct Datagram {
        std::array<uint8_t, 2048> buf{};
        size_t len = 0U;
        uint8_t operator[](size_t i) const noexcept { return buf[i]; }
        const uint8_t* data() const noexcept { return buf.data(); }
        size_t size() const noexcept { return len; }
    };
    struct List {
        std::array<Datagram, 64> slots{};
        size_t count = 0U;
        size_t size() const noexcept { return count; }
        void clear() noexcept { count = 0U; }
        const Datagram& operator[](size_t i) const noexcept { return slots[i]; }
    };
    List datagrams;
    static void sink(void* user, const uint8_t* data, size_t len) noexcept {
        auto* self = static_cast<OutboundCapture*>(user);
        if (self->datagrams.count >= self->datagrams.slots.size() || len > 2048U) { return; }
        auto& slot = self->datagrams.slots[self->datagrams.count++];
        if (len > 0U) { std::memcpy(slot.buf.data(), data, len); }
        slot.len = len;
    }
};

struct ZeroAllocSink {
    size_t count = 0U;
    static void sink(void* user, const uint8_t*, size_t) noexcept {
        ++static_cast<ZeroAllocSink*>(user)->count;
    }
};

} // namespace

int main() {
    return satellite::test::runMain("test_gamestream_control", [] {
        std::array<uint8_t, 16> riKey{};
        for (size_t i = 0; i < 16U; ++i) { riKey[i] = static_cast<uint8_t>(0x70U + i); }

        {
            TEST("ENet Connect/VerifyConnect, SS_ENC_CONTROL_V2, and all 15 input sub-types");
            RecordingInputBridge input;
            RecordingMediaBridge media;
            GameStreamVideoSender video;
            VideoSenderConfig vcfg;
            EXPECT(video.configure(vcfg));

            ControlSession session(&input, &media, &video);
            ControlSessionConfig cfg;
            cfg.riKey = riKey;
            cfg.connectData = 0xDEADBEEFU;
            cfg.initialPermissions = PERM_ALL;
            cfg.encryptControl = true;
            cfg.preferredCipherMode = ControlCipherMode::SunshineV2;
            EXPECT(session.configure(cfg));

            OutboundCapture outCap;
            session.setPacketSink(&OutboundCapture::sink, &outCap);

            // Wrong connectData rejected.
            const auto badConn = buildEnetConnect(7U, 101U, 0xBAD00000U);
            EXPECT(!session.handleEnetDatagram(badConn.data(), badConn.size()));
            EXPECT(!session.isEnetConnected());

            // Valid ENet CONNECT -> VERIFY_CONNECT reply.
            const auto goodConn = buildEnetConnect(7U, 101U, 0xDEADBEEFU);
            EXPECT(session.handleEnetDatagram(goodConn.data(), goodConn.size()));
            EXPECT(session.isEnetConnected());
            EXPECT_EQ(outCap.datagrams.size(), size_t{1});
            EXPECT_EQ(static_cast<uint8_t>(outCap.datagrams[0][4] & ENET_CMD_MASK),
                      ENET_CMD_VERIFY_CONNECT);

            ControlCipher clientCipher;
            EXPECT(clientCipher.setKey(riKey));
            uint32_t cliSeq = 1U;
            uint16_t relSeq = 2U;

            const auto sendEncryptedViaEnet = [&](const uint8_t* plain, size_t len) {
                std::array<uint8_t, 1024> enc{};
                const size_t encLen =
                    clientCipher.seal(cliSeq++, 'C', ControlCipherMode::SunshineV2, plain, len,
                                      enc.data(), enc.size());
                EXPECT(encLen > 0U);
                const auto enet =
                    wrapEnetReliable(0U, CTRL_CHANNEL_GENERIC, relSeq++, enc.data(), encLen);
                EXPECT(session.handleEnetDatagram(enet.data(), enet.size()));
            };

            // 1. Multi-Controller (0x0000000C) with extended 32-bit buttons
            {
                std::array<uint8_t, 64> p{};
                const size_t off = buildInputHeader(p.data(), INPUT_CONTROLLER_MULTI, 26U);
                satellite::writeLE16(p.data() + off + 2, 2U);      // slot 2
                satellite::writeLE16(p.data() + off + 4, 0x0005U); // activeMask
                satellite::writeLE16(p.data() + off + 8, 0x1001U); // A + DpadUp
                p[off + 10] = 200U;
                p[off + 11] = 150U;
                satellite::writeLE16(p.data() + off + 12, static_cast<uint16_t>(int16_t{-1234}));
                satellite::writeLE16(p.data() + off + 14, static_cast<uint16_t>(int16_t{5678}));
                satellite::writeLE16(p.data() + off + 22, 0x0015U); // paddles + touchpad click
                sendEncryptedViaEnet(p.data(), off + 26U);
                EXPECT_EQ(input.gamepadCount, 1);
                EXPECT_EQ(input.lastGamepad.slot, uint8_t{2});
                EXPECT_EQ(input.lastGamepad.buttons, 0x00151001U);
                EXPECT_EQ(input.lastGamepad.leftTrigger, uint8_t{200});
                EXPECT_EQ(input.lastGamepad.leftX, int16_t{-1234});
            }

            // 2. Controller Arrival, Touchpad, Motion, Battery
            {
                std::array<uint8_t, 64> p{};
                size_t off = buildInputHeader(p.data(), INPUT_CONTROLLER_ARRIVAL, 8U);
                p[off + 0] = 1U;
                p[off + 1] = 2U; // PlayStation
                p[off + 2] = 0xFFU;
                satellite::writeLE32(p.data() + off + 4, 0x0000F7FFU);
                sendEncryptedViaEnet(p.data(), off + 8U);
                EXPECT_EQ(input.arrivalCount, 1);
                EXPECT_EQ(input.lastArrival.type, uint8_t{2});

                off = buildInputHeader(p.data(), INPUT_CONTROLLER_TOUCH, 20U);
                p[off + 0] = 1U;
                p[off + 1] = 1U;
                satellite::writeLE32(p.data() + off + 4, 9U);
                putF32Le(p.data() + off + 8, 0.25F);
                putF32Le(p.data() + off + 12, 0.75F);
                putF32Le(p.data() + off + 16, 1.0F);
                sendEncryptedViaEnet(p.data(), off + 20U);
                EXPECT_EQ(input.ctrlTouchCount, 1);
                EXPECT_EQ(input.lastCtrlTouch.pointerId, 9U);

                off = buildInputHeader(p.data(), INPUT_CONTROLLER_MOTION, 16U);
                p[off + 0] = 1U;
                p[off + 1] = 2U; // gyro
                putF32Le(p.data() + off + 4, 1.5F);
                putF32Le(p.data() + off + 8, -2.5F);
                putF32Le(p.data() + off + 12, 3.0F);
                sendEncryptedViaEnet(p.data(), off + 16U);
                EXPECT_EQ(input.motionCount, 1);
                EXPECT_EQ(input.lastMotion.motionType, uint8_t{2});

                off = buildInputHeader(p.data(), INPUT_CONTROLLER_BATTERY, 4U);
                p[off + 0] = 1U;
                p[off + 1] = 3U; // charging
                p[off + 2] = 88U;
                sendEncryptedViaEnet(p.data(), off + 4U);
                EXPECT_EQ(input.batteryCount, 1);
                EXPECT_EQ(input.lastBattery.percentage, uint8_t{88});
            }

            // 3. Keyboard, UTF-8, Rel/Abs Mouse, Buttons, V/H Scroll, Touch, Pen, Clipboard
            {
                std::array<uint8_t, 64> p{};
                size_t off = buildInputHeader(p.data(), INPUT_KEYBOARD_DOWN, 6U);
                p[off + 0] = 0U;
                satellite::writeLE16(p.data() + off + 1, 0x8041U); // 'A'
                p[off + 3] = 0x01U;                                // Shift
                sendEncryptedViaEnet(p.data(), off + 6U);
                EXPECT_EQ(input.keyCount, 1);
                EXPECT_EQ(input.lastKey.vkCode, uint16_t{0x41});
                EXPECT(input.lastKey.down);

                const char text[] = "Hi!";
                off = buildInputHeader(p.data(), INPUT_UTF8_TEXT, 3U);
                std::memcpy(p.data() + off, text, 3U);
                sendEncryptedViaEnet(p.data(), off + 3U);
                EXPECT_EQ(input.utf8Count, 1);
                EXPECT_EQ(input.lastUtf8.length, uint8_t{3});

                off = buildInputHeader(p.data(), INPUT_MOUSE_MOVE_REL, 4U);
                satellite::writeBE16(p.data() + off + 0, static_cast<uint16_t>(int16_t{-42}));
                satellite::writeBE16(p.data() + off + 2, static_cast<uint16_t>(int16_t{19}));
                sendEncryptedViaEnet(p.data(), off + 4U);
                EXPECT_EQ(input.relMouseCount, 1);
                EXPECT_EQ(input.lastRelMouse.dx, int16_t{-42});

                off = buildInputHeader(p.data(), INPUT_MOUSE_MOVE_ABS, 10U);
                satellite::writeBE16(p.data() + off + 0, 500U);
                satellite::writeBE16(p.data() + off + 2, 300U);
                satellite::writeBE16(p.data() + off + 6, 1920U);
                satellite::writeBE16(p.data() + off + 8, 1080U);
                sendEncryptedViaEnet(p.data(), off + 10U);
                EXPECT_EQ(input.absMouseCount, 1);
                EXPECT_EQ(input.lastAbsMouse.refWidth, int16_t{1920});

                off = buildInputHeader(p.data(), INPUT_MOUSE_BUTTON_DOWN, 1U);
                p[off] = 1U;
                sendEncryptedViaEnet(p.data(), off + 1U);
                EXPECT_EQ(input.mouseBtnCount, 1);
                EXPECT(input.lastMouseBtn.down);

                off = buildInputHeader(p.data(), INPUT_MOUSE_HSCROLL, 2U);
                satellite::writeBE16(p.data() + off, static_cast<uint16_t>(int16_t{120}));
                sendEncryptedViaEnet(p.data(), off + 2U);
                EXPECT_EQ(input.scrollCount, 1);
                EXPECT(input.lastScroll.horizontal);
                EXPECT_EQ(input.lastScroll.delta, int16_t{120});

                off = buildInputHeader(p.data(), INPUT_MULTI_TOUCH, 24U);
                p[off + 0] = 1U;
                satellite::writeLE32(p.data() + off + 4, 5U);
                putF32Le(p.data() + off + 8, 0.5F);
                putF32Le(p.data() + off + 12, 0.5F);
                putF32Le(p.data() + off + 16, 0.8F);
                sendEncryptedViaEnet(p.data(), off + 24U);
                EXPECT_EQ(input.touchCount, 1);

                off = buildInputHeader(p.data(), INPUT_PEN, 24U);
                p[off + 0] = 1U;
                p[off + 1] = 1U; // pen
                p[off + 3] = 35U;
                putF32Le(p.data() + off + 4, 0.4F);
                putF32Le(p.data() + off + 8, 0.6F);
                putF32Le(p.data() + off + 12, 0.9F);
                sendEncryptedViaEnet(p.data(), off + 24U);
                EXPECT_EQ(input.penCount, 1);
                EXPECT_EQ(input.lastPen.tilt, uint8_t{35});

                const char clip[] = "copied-text";
                off = buildInputHeader(p.data(), INPUT_CLIPBOARD_SET, sizeof(clip) - 1U);
                std::memcpy(p.data() + off, clip, sizeof(clip) - 1U);
                sendEncryptedViaEnet(p.data(), off + sizeof(clip) - 1U);
                EXPECT_EQ(input.clipboardCount, 1);
                EXPECT_EQ(std::string_view(input.clipboardBuf.data(), input.clipboardLen),
                          std::string_view("copied-text"));
            }

            // 4. Client -> Host 0x5502 Frame FEC Status updates VideoSender ABR & MediaBridge!
            {
                std::array<uint8_t, 32> fec{};
                satellite::writeLE16(fec.data() + 0, PKT_FRAME_FEC_STATUS);
                satellite::writeLE16(fec.data() + 2, 28U);
                satellite::writeLE32(fec.data() + 4, 77U);  // frameIndex
                satellite::writeLE16(fec.data() + 14, 12U); // totalData
                satellite::writeLE16(fec.data() + 18, 12U); // receivedData
                sendEncryptedViaEnet(fec.data(), 32U);
                EXPECT_EQ(media.feedbackCount, 1);
                EXPECT(video.abrSnapshot().hasConfirmedLtrFrame);
                EXPECT_EQ(video.abrSnapshot().lastConfirmedLtrFrame, 77U);
            }

            // 5. Outbound rumble, trigger rumble, adaptive triggers 0x5503, player LEDs 0x5504,
            //    RGB LED 0x5502, and HDR10 metadata 0x010E round-trip encrypted over ENet!
            outCap.datagrams.clear();
            EXPECT(session.queueRumble(RumbleFeedback{0U, 0x4000U, 0x8000U}));
            EXPECT(session.queueTriggerRumble(TriggerRumbleFeedback{0U, 0x1111U, 0x2222U}));
            AdaptiveTriggerFeedback trig;
            trig.slot = 0U;
            trig.eventFlags = 0x0CU;
            trig.leftBlock = {0x02U, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
            trig.rightBlock = {0x06U, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1};
            EXPECT(session.queueAdaptiveTriggers(trig));
            EXPECT(session.queuePlayerLeds(PlayerLedsFeedback{0U, 0x04U}));
            EXPECT(session.queueRgbLed(RgbLedFeedback{0U, 10U, 20U, 30U}));
            HdrMetadata hdr;
            hdr.maxDisplayLuminance = 1000U;
            hdr.maxContentLightLevel = 800U;
            EXPECT(session.queueHdrMode(true, hdr));

            EXPECT_EQ(session.drainOutbound(), size_t{6});
            EXPECT_EQ(outCap.datagrams.size(), size_t{6});

            // Decrypt and inspect Adaptive Triggers (index 2) and HDR Mode (index 5).
            const auto extractPlaintext = [&](const OutboundCapture::Datagram& dgram) {
                const uint8_t cmdType = dgram[4] & ENET_CMD_MASK;
                const size_t hdrLen = (cmdType == ENET_CMD_SEND_RELIABLE) ? 10U : 12U;
                std::array<uint8_t, 512> pt{};
                size_t ptLen = 0U;
                uint32_t seq = 0U;
                EXPECT(clientCipher.open('H', ControlCipherMode::SunshineV2, dgram.data() + hdrLen,
                                         dgram.size() - hdrLen, pt.data(), pt.size(), ptLen, seq));
                return std::vector<uint8_t>(pt.data(), pt.data() + ptLen);
            };

            const auto trigPt = extractPlaintext(outCap.datagrams[2]);
            EXPECT_EQ(satellite::readLE16(trigPt.data()), PKT_ADAPTIVE_TRIGGERS);
            EXPECT_EQ(trigPt[6], uint8_t{0x0CU});
            EXPECT_EQ(trigPt[7], uint8_t{0x02U});
            EXPECT_EQ(trigPt[18], uint8_t{0x06U});

            const auto hdrPt = extractPlaintext(outCap.datagrams[5]);
            EXPECT_EQ(satellite::readLE16(hdrPt.data()), PKT_HDR_MODE);
            EXPECT_EQ(hdrPt[4], uint8_t{1});
            EXPECT_EQ(satellite::readLE16(hdrPt.data() + 21), uint16_t{1000});
            EXPECT_EQ(satellite::readLE16(hdrPt.data() + 25), uint16_t{800});
        }

        {
            TEST("atomic per-client permissions gate input & Wolf 16B IV auto-detection works");
            RecordingInputBridge input;
            ControlSession session(&input, nullptr, nullptr);
            ControlSessionConfig cfg;
            cfg.riKey = riKey;
            cfg.initialPermissions = PERM_VIEW_ONLY;
            cfg.encryptControl = true;
            cfg.preferredCipherMode = ControlCipherMode::SunshineV2;
            EXPECT(session.configure(cfg));

            ControlCipher wolfClient;
            EXPECT(wolfClient.setKey(riKey));

            std::array<uint8_t, 64> p{};
            const size_t off = buildInputHeader(p.data(), INPUT_MOUSE_MOVE_REL, 4U);
            satellite::writeBE16(p.data() + off, 10U);
            satellite::writeBE16(p.data() + off + 2, 20U);

            std::array<uint8_t, 256> enc{};
            const size_t encLen = wolfClient.seal(1U, 'C', ControlCipherMode::WolfCompat, p.data(),
                                                  off + 4U, enc.data(), enc.size());
            EXPECT(encLen > 0U);

            // Wolf 16B IV auto-detected, but PERM_VIEW_ONLY drops the mouse move!
            EXPECT(session.handleControlPacket(enc.data(), encLen));
            EXPECT(session.activeCipherMode() == ControlCipherMode::WolfCompat);
            EXPECT_EQ(input.relMouseCount, 0);
            EXPECT_EQ(session.droppedPermissionInputs(), uint64_t{1});

            // Tampered GCM tag fails cleanly.
            enc[encLen - 1U] ^= 0xAAU;
            EXPECT(!session.handleControlPacket(enc.data(), encLen));

            // Grant PERM_MOUSE_INPUT atomically -> next packet goes straight through!
            session.setPermissions(PERM_VIEW_ONLY | PERM_MOUSE_INPUT);
            const size_t encLen2 = wolfClient.seal(2U, 'C', ControlCipherMode::WolfCompat, p.data(),
                                                   off + 4U, enc.data(), enc.size());
            EXPECT(session.handleControlPacket(enc.data(), encLen2));
            EXPECT_EQ(input.relMouseCount, 1);
        }

        {
            TEST("ZERO heap allocations on ControlSession hot-path RX & TX");
            RecordingInputBridge input;
            ControlSession session(&input, nullptr, nullptr);
            ControlSessionConfig cfg;
            cfg.riKey = riKey;
            cfg.initialPermissions = PERM_ALL;
            cfg.encryptControl = true;
            EXPECT(session.configure(cfg));
            ZeroAllocSink sink;
            session.setPacketSink(&ZeroAllocSink::sink, &sink);

            ControlCipher clientCipher;
            EXPECT(clientCipher.setKey(riKey));
            std::array<uint8_t, 64> plain{};
            const size_t off = buildInputHeader(plain.data(), INPUT_MOUSE_MOVE_REL, 4U);
            satellite::writeBE16(plain.data() + off, 5U);
            satellite::writeBE16(plain.data() + off + 2, 7U);

            std::array<uint8_t, 256> enc{};
            std::array<uint8_t, 256> enet{};
            size_t hotPathAllocs = 0U;
            {
                NoAllocScope guard;
                for (uint32_t seq = 1U; seq <= 50U; ++seq) {
                    const size_t el =
                        clientCipher.seal(seq, 'C', ControlCipherMode::SunshineV2, plain.data(),
                                          off + 4U, enc.data(), enc.size());
                    // Build ENet unreliable packet on stack (zero allocs).
                    satellite::writeBE16(enet.data() + 0, 0U);
                    enet[2] = ENET_CMD_SEND_UNRELIABLE;
                    enet[3] = CTRL_CHANNEL_MOUSE;
                    satellite::writeBE16(enet.data() + 4, 1U);
                    satellite::writeBE16(enet.data() + 6, static_cast<uint16_t>(seq));
                    satellite::writeBE16(enet.data() + 8, static_cast<uint16_t>(el));
                    std::memcpy(enet.data() + 10, enc.data(), el);

                    EXPECT(session.handleEnetDatagram(enet.data(), 10U + el));
                    EXPECT(session.queueRumble(RumbleFeedback{0U, 1000U, 2000U}));
                    EXPECT_EQ(session.drainOutbound(), size_t{1});
                }
                hotPathAllocs = guard.count();
            }
            EXPECT_EQ(hotPathAllocs, size_t{0});
            EXPECT_EQ(input.relMouseCount, 50);
            EXPECT_EQ(sink.count, size_t{50});
        }

        {
            TEST("GameStreamHost defaults OFF, binds only when enabled, and tears down cleanly");
            GameStreamHostOptions opts;
            opts.bindHost = "127.0.0.1";
            opts.enableMdns = false;
            opts.useEphemeralPortsForTest = true;
            opts.identity.hostName = "Test-Host";

            GameStreamHost host(opts, nullptr, nullptr, nullptr);
            EXPECT(host.start());
            EXPECT(!host.isEnabled());
            EXPECT_EQ(host.httpPort(), uint16_t{0});
            EXPECT_EQ(host.httpsPort(), uint16_t{0});
            EXPECT(!host.openPairingWindow("1234")); // Refused while disabled!

            EXPECT(host.setEnabled(true));
            EXPECT(host.isEnabled());
            EXPECT(host.httpPort() > 0U);
            EXPECT(host.httpsPort() > 0U);
            EXPECT(host.rtspPort() > 0U);
            EXPECT(host.videoPort() > 0U);
            EXPECT(host.controlPort() > 0U);
            EXPECT(host.audioPort() > 0U);
            EXPECT(host.openPairingWindow("1234"));

            EXPECT(host.setEnabled(false));
            EXPECT(!host.isEnabled());
            EXPECT_EQ(host.httpPort(), uint16_t{0});
            EXPECT_EQ(host.rtspPort(), uint16_t{0});
            host.stop();
        }

        {
            TEST("live UDP GameStreamControlServer 1ms loop handles ENet + encrypted rumble");
            RecordingInputBridge input;
            ControlSession session(&input, nullptr, nullptr);
            ControlSessionConfig cfg;
            cfg.riKey = riKey;
            cfg.connectData = 0x12345678U;
            cfg.initialPermissions = PERM_ALL;
            cfg.encryptControl = true;
            EXPECT(session.configure(cfg));

            GameStreamControlServer server(session);
            EXPECT(server.start("127.0.0.1", 0U));
            const uint16_t port = server.boundPort();
            EXPECT(port > 0U);

            SOCKET cli = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            EXPECT(cli != INVALID_SOCKET);
            netSetRecvTimeoutMs(cli, 500U);

            sockaddr_in dst{};
            dst.sin_family = AF_INET;
            dst.sin_port = htons(port);
            ::inet_pton(AF_INET, "127.0.0.1", &dst.sin_addr);

            // 1) Send ENet CONNECT over live UDP -> receive VERIFY_CONNECT.
            const auto conn = buildEnetConnect(3U, 999U, 0x12345678U);
            EXPECT(::sendto(cli, reinterpret_cast<const char*>(conn.data()),
                            static_cast<int>(conn.size()), 0,
                            reinterpret_cast<const sockaddr*>(&dst),
                            sizeof(dst)) == static_cast<int>(conn.size()));
            std::array<uint8_t, 512> rx{};
            const int n1 = ::recvfrom(cli, reinterpret_cast<char*>(rx.data()),
                                      static_cast<int>(rx.size()), 0, nullptr, nullptr);
            EXPECT(n1 >= 48);
            EXPECT_EQ(static_cast<uint8_t>(rx[4] & ENET_CMD_MASK), ENET_CMD_VERIFY_CONNECT);

            // 2) Queue outbound rumble -> 1 ms wake loop transmits encrypted ENet datagram
            // promptly.
            EXPECT(session.queueRumble(RumbleFeedback{0U, 0x3333U, 0x4444U}));
            const int n2 = ::recvfrom(cli, reinterpret_cast<char*>(rx.data()),
                                      static_cast<int>(rx.size()), 0, nullptr, nullptr);
            EXPECT(n2 > 12);

            ControlCipher clientCipher;
            EXPECT(clientCipher.setKey(riKey));
            std::array<uint8_t, 256> pt{};
            size_t ptLen = 0U;
            uint32_t seq = 0U;
            EXPECT(clientCipher.open('H', ControlCipherMode::SunshineV2, rx.data() + 12,
                                     static_cast<size_t>(n2 - 12), pt.data(), pt.size(), ptLen,
                                     seq));
            EXPECT_EQ(satellite::readLE16(pt.data()), PKT_RUMBLE_DATA);
            EXPECT_EQ(satellite::readLE16(pt.data() + 10), uint16_t{0x3333});
            EXPECT_EQ(satellite::readLE16(pt.data() + 12), uint16_t{0x4444});

            closesocket(cli);
            server.stop();
        }
    });
}

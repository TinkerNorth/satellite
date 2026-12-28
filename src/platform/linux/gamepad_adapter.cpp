// SPDX-License-Identifier: LGPL-3.0-or-later
#include "gamepad_adapter.h"

#include "core/hid_key_map.h"
#include "core/screen/display_rect_mailbox.h"
#include "core/touchpad_codec.h"
#include "core/types.h"
#include "core/bits.h"
#include "core/checked_io.h"

#include <fcntl.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace bits = satellite::bits;

// Forward-declared to avoid pulling app/app_state.h (httplib + net_compat.h)
// into this TU. Defined in platform/linux/globals.cpp.
void logMsg(LogLevel level, const std::string& source, const std::string& message);

// Pre-5.0 input-event-codes.h lacks the hi-res wheel axes.
#ifndef REL_WHEEL_HI_RES
#define REL_WHEEL_HI_RES 0x0b
#endif
#ifndef REL_HWHEEL_HI_RES
#define REL_HWHEEL_HI_RES 0x0c
#endif

// Headers older than the grip keys (Ubuntu 24.04's are 6.8's) lack them; the
// values are kernel ABI.
#ifndef BTN_GRIPL
#define BTN_GRIPL 0x224
#define BTN_GRIPR 0x225
#define BTN_GRIPL2 0x226
#define BTN_GRIPR2 0x227
#endif

namespace {

constexpr uint16_t XBOX_VID = 0x045e;
constexpr uint16_t XBOX_PID = 0x028e;
constexpr uint16_t DS4_VID = 0x054c;
constexpr uint16_t DS4_PID = 0x05c4;
constexpr uint16_t DUALSENSE_VID = 0x054c;
constexpr uint16_t DUALSENSE_PID = 0x0ce6;
constexpr uint16_t DUALSENSE_EDGE_PID = 0x0df2;
constexpr uint16_t SWITCHPRO_VID = 0x057e;
constexpr uint16_t SWITCHPRO_PID = 0x2009;
// Linux Foundation virtual input VID + Satellite virtual peripheral PIDs so
// Steam Input / libinput never mistake our virtual mouse/keyboard for a DS4!
constexpr uint16_t VIRTUAL_INPUT_VID = 0x1d6b;
constexpr uint16_t VIRTUAL_POINTER_PID = 0x0001;
constexpr uint16_t VIRTUAL_KEYBOARD_PID = 0x0002;
constexpr uint16_t VIRTUAL_ABS_POINTER_PID = 0x0003;

std::pair<uint16_t, uint16_t> vidPidForIdentity(GamepadIdentity identity) noexcept {
    switch (identity) {
    case GamepadIdentity::Xbox:
        return {XBOX_VID, XBOX_PID};
    case GamepadIdentity::DS4:
        return {DS4_VID, DS4_PID};
    case GamepadIdentity::DualSense:
        return {DUALSENSE_VID, DUALSENSE_PID};
    case GamepadIdentity::DualSenseEdge:
        return {DUALSENSE_VID, DUALSENSE_EDGE_PID};
    case GamepadIdentity::SwitchPro:
        return {SWITCHPRO_VID, SWITCHPRO_PID};
    }
    return {DS4_VID, DS4_PID};
}

void setUinputPhys(int fd, const std::string& phys) noexcept {
    (void)::ioctl(fd, UI_SET_PHYS, phys.c_str());
}

// Buttons exposed on the Xbox/DS4/DualSense profiles (evdev codes).
constexpr int BUTTONS[] = {BTN_A,      BTN_B,     BTN_X,    BTN_Y,      BTN_TL,    BTN_TR,
                           BTN_SELECT, BTN_START, BTN_MODE, BTN_THUMBL, BTN_THUMBR};

// Switch Pro: 14 contiguous evdev codes 0x130-0x13d, so SDL numbers them
// js0..js13 by ascending code, and SDL's Linux database row for 057e:2009 names
// each index's source; submitSwitch writes the sources in the row's order, so
// misc1 (the Capture button) is b4, which is BTN_Y. The row, the same in SDL3
// src/joystick/SDL_gamepad_db.h and SDL2 src/joystick/SDL_gamecontrollerdb.h
// (Linux section):
//   030000007e0500000920000011810000,Nintendo Switch Pro Controller,a:b0,b:b1,
//   back:b9,dpdown:h0.4,dpleft:h0.8,dpright:h0.2,dpup:h0.1,guide:b11,
//   leftshoulder:b5,leftstick:b12,lefttrigger:b7,leftx:a0,lefty:a1,misc1:b4,
//   rightshoulder:b6,rightstick:b13,righttrigger:b8,rightx:a2,righty:a3,
//   start:b10,x:b3,y:b2,hint:!SDL_GAMECONTROLLER_USE_BUTTON_LABELS:=1,
// The node is BUS_USB with version 0x0001 where the row has 0x8111; SDL takes
// the row on its version-less pass (SDL3 SDL_gamepad.c "Try without version
// match", SDL2 SDL_gamecontroller.c "Try again, ignoring the version").
constexpr int SWITCH_BUTTONS[] = {BTN_A,      BTN_B,     BTN_C,    BTN_X,     BTN_Y,
                                  BTN_Z,      BTN_TL,    BTN_TR,   BTN_TL2,   BTN_TR2,
                                  BTN_SELECT, BTN_START, BTN_MODE, BTN_THUMBL};
constexpr int SWITCH_TRIGGER_ON = 30; // ZL/ZR are digital; press past the XInput threshold.

// The DualSense Edge's back buttons, as the keys SDL3's evdev mapping
// (SDL_sysjoystick_linux.c) reads as its four paddles when no database row
// claims the pad. SDL's Linux database has no USB row for the Edge (its one row
// is Bluetooth and maps no paddles), so SDL3 maps this BUS_USB node itself
// unless a user's or distribution's row claims it; SDL2's evdev mapping reads
// no paddles from these keys. Unverified on hardware: no Linux Edge has met a
// game yet.
struct PaddleKey {
    uint32_t extButton;
    int code;
};
constexpr PaddleKey EDGE_PADDLE_KEYS[] = {
    {EXT_BUTTON_RIGHT_PADDLE1, BTN_GRIPR},
    {EXT_BUTTON_LEFT_PADDLE1, BTN_GRIPL},
    {EXT_BUTTON_RIGHT_PADDLE2, BTN_GRIPR2},
    {EXT_BUTTON_LEFT_PADDLE2, BTN_GRIPL2},
};

inline bool isValidSerial(uint32_t serial) {
    return serial >= 1 && serial <= MAX_BACKEND_CONTROLLERS;
}

// Configure one absolute axis via UI_ABS_SETUP (kernel >= 4.5).
bool setupAbs(int fd, uint16_t code, int32_t min, int32_t max, int32_t flat, int32_t fuzz) {
    struct uinput_abs_setup abs{};
    abs.code = code;
    abs.absinfo.minimum = min;
    abs.absinfo.maximum = max;
    abs.absinfo.flat = flat;
    abs.absinfo.fuzz = fuzz;
    return ::ioctl(fd, UI_ABS_SETUP, &abs) == 0;
}

// For INPUT_PROP_ACCELEROMETER the kernel ABI reads resolution as units/g
// (ABS_X/Y/Z) and units/(deg/s) (ABS_RX/RY/RZ), letting consumers convert raw
// int16 wire values back to physical units.
bool setupAbsRes(int fd, uint16_t code, int32_t min, int32_t max, int32_t resolution) {
    struct uinput_abs_setup abs{};
    abs.code = code;
    abs.absinfo.minimum = min;
    abs.absinfo.maximum = max;
    abs.absinfo.resolution = resolution;
    return ::ioctl(fd, UI_ABS_SETUP, &abs) == 0;
}

// Tear down one uinput node and close its fd. close() destroys the device
// synchronously even when UI_DEV_DESTROY fails, so removal is confirmed
// either way; a refusal still says something about the kernel or the node, so
// it is logged rather than lost.
void destroyUinputNode(int fd, const std::string& node) {
    if (::ioctl(fd, UI_DEV_DESTROY) != 0) {
        const int err = errno;
        logMsg(LogLevel::WARN, "uinput",
               "UI_DEV_DESTROY on the " + node + ": " + std::strerror(err));
    }
    ::close(fd);
}

std::string nodeName(const char* kind, uint32_t serial) {
    return std::string(kind) + " node of serial " + std::to_string(serial);
}

// Complete one force-feedback handshake (UI_END_FF_UPLOAD / UI_END_FF_ERASE).
// The kernel keeps the request pending until it is acked, and rejects future
// uploads on a pad whose ack it never got, so a failure here is the reason a
// game later reports "no haptics".
void endFfRequest(int fd, unsigned long request, void* arg, const char* what, uint32_t serial) {
    if (::ioctl(fd, request, arg) != 0) {
        const int err = errno;
        logMsg(LogLevel::WARN, "uinput",
               std::string(what) + " ack for serial " + std::to_string(serial) +
                   " failed: " + std::strerror(err));
    }
}

uint32_t packLinuxMouseButtons(const MouseButtons& b) noexcept {
    return (b.left ? 1U : 0U) | (b.right ? 2U : 0U) | (b.middle ? 4U : 0U) | (b.back ? 8U : 0U) |
           (b.forward ? 16U : 0U);
}

MouseButtons unpackLinuxMouseButtons(uint32_t mask) noexcept {
    MouseButtons b;
    b.left = (mask & 1U) != 0U;
    b.right = (mask & 2U) != 0U;
    b.middle = (mask & 4U) != 0U;
    b.back = (mask & 8U) != 0U;
    b.forward = (mask & 16U) != 0U;
    return b;
}

} // namespace

GamepadAdapter::~GamepadAdapter() {
    closeBus();
    const int relFd = relMouseFd_.exchange(-1, std::memory_order_acq_rel);
    const int absFd = absMouseFd_.exchange(-1, std::memory_order_acq_rel);
    const int kbdFd = keyboardFd_.exchange(-1, std::memory_order_acq_rel);
    if (relFd >= 0) destroyUinputNode(relFd, "pointer node");
    if (absFd >= 0) destroyUinputNode(absFd, "absolute pointer node");
    if (kbdFd >= 0) destroyUinputNode(kbdFd, "keyboard node");
}

void GamepadAdapter::ensureInputDevicesOpen() {
    if (::access("/dev/uinput", W_OK) != 0) return;
    std::lock_guard<TrackedMutex> lk(mtx_);
    if (relMouseFd_.load(std::memory_order_relaxed) < 0) {
        relMouseFd_.store(openRelMouseUinputDevice(), std::memory_order_release);
    }
    if (absMouseFd_.load(std::memory_order_relaxed) < 0) {
        absMouseFd_.store(openAbsMouseUinputDevice(), std::memory_order_release);
    }
    if (keyboardFd_.load(std::memory_order_relaxed) < 0) {
        keyboardFd_.store(openKeyboardUinputDevice(), std::memory_order_release);
    }
}

bool GamepadAdapter::ensureBusOpen() {
    // "Bus" here is just the uinput node; per-device fds open per plugin.
    if (::access("/dev/uinput", W_OK) != 0) return false;
    // Pre-open the virtual pointer/keyboard uinput nodes on cold open so hot
    // input threads never invoke open("/dev/uinput") + UI_DEV_CREATE.
    ensureInputDevicesOpen();
    busOpen_.store(true, std::memory_order_release);
    return true;
}

void GamepadAdapter::closeBus() {
    for (uint32_t serial = 1; serial <= MAX_BACKEND_CONTROLLERS; serial++) unplugDevice(serial);
    busOpen_.store(false, std::memory_order_release);
}

bool GamepadAdapter::isBusOpen() const { return busOpen_.load(std::memory_order_acquire); }

namespace {

// The evdev capability set every pad identity shares: the xpad button/axis
// layout (the Switch Pro's own button set and digital ZL/ZR aside) plus
// FF_RUMBLE, without which the kernel rejects every UI_FF_UPLOAD with
// -EOPNOTSUPP and SDL/Steam Input report the pad as "no haptics".
bool applyPadCapabilities(int fd, GamepadIdentity identity) {
    const bool sw = identity == GamepadIdentity::SwitchPro;
    const bool paddles = identity == GamepadIdentity::DualSenseEdge;
    for (int ev : {EV_KEY, EV_ABS, EV_SYN, EV_FF}) {
        if (::ioctl(fd, UI_SET_EVBIT, ev) < 0) return false;
    }
    if (::ioctl(fd, UI_SET_FFBIT, FF_RUMBLE) < 0) return false;

    if (sw) {
        for (int btn : SWITCH_BUTTONS) {
            if (::ioctl(fd, UI_SET_KEYBIT, btn) < 0) return false;
        }
    } else {
        for (int btn : BUTTONS) {
            if (::ioctl(fd, UI_SET_KEYBIT, btn) < 0) return false;
        }
    }
    if (paddles) {
        for (const auto& key : EDGE_PADDLE_KEYS) {
            if (::ioctl(fd, UI_SET_KEYBIT, key.code) < 0) return false;
        }
    }

    for (int ax : {ABS_X, ABS_Y, ABS_RX, ABS_RY, ABS_HAT0X, ABS_HAT0Y}) {
        if (::ioctl(fd, UI_SET_ABSBIT, ax) < 0) return false;
    }
    // Switch Pro's ZL/ZR are digital buttons, not analog axes.
    if (!sw) {
        for (int ax : {ABS_Z, ABS_RZ}) {
            if (::ioctl(fd, UI_SET_ABSBIT, ax) < 0) return false;
        }
    }

    // range/flat/fuzz matches xpad driver defaults.
    if (!setupAbs(fd, ABS_X, -32768, 32767, 128, 16)) return false;
    if (!setupAbs(fd, ABS_Y, -32768, 32767, 128, 16)) return false;
    if (!setupAbs(fd, ABS_RX, -32768, 32767, 128, 16)) return false;
    if (!setupAbs(fd, ABS_RY, -32768, 32767, 128, 16)) return false;
    if (!sw) {
        if (!setupAbs(fd, ABS_Z, 0, 255, 0, 0)) return false;
        if (!setupAbs(fd, ABS_RZ, 0, 255, 0, 0)) return false;
    }
    return setupAbs(fd, ABS_HAT0X, -1, 1, 0, 0) && setupAbs(fd, ABS_HAT0Y, -1, 1, 0, 0);
}

// VID/PID + name pick the identity SDL2/Steam Input recognize; the evdev
// button/axis set is shared (they remap face buttons per their own DB).
// Upper-case hex, as the lightbar proxy file has always carried it.
std::string upperHexColour(uint8_t r, uint8_t g, uint8_t b) {
    static constexpr char DIGITS[] = "0123456789ABCDEF";
    std::string out;
    for (const uint8_t c : {r, g, b}) {
        out.push_back(DIGITS[bits::highNibble(c)]);
        out.push_back(DIGITS[bits::lowNibble(c)]);
    }
    return out;
}

// The node's name, cut to the kernel's UINPUT_MAX_NAME_SIZE as the kernel
// would keep it.
void setNodeName(struct uinput_setup& usetup, const std::string& name) {
    const size_t n = std::min(name.size(), sizeof(usetup.name) - 1);
    std::memcpy(usetup.name, name.data(), n);
    usetup.name[n] = '\0';
}

struct uinput_setup padSetupFor(GamepadIdentity identity, uint32_t serial) {
    struct uinput_setup usetup{};
    usetup.id.bustype = BUS_USB;
    const char* name = nullptr;
    switch (identity) {
    case GamepadIdentity::DS4:
        usetup.id.vendor = DS4_VID;
        usetup.id.product = DS4_PID;
        usetup.id.version = 0x0100;
        name = "Satellite Virtual DualShock 4";
        break;
    case GamepadIdentity::DualSense:
        usetup.id.vendor = DUALSENSE_VID;
        usetup.id.product = DUALSENSE_PID;
        usetup.id.version = 0x0100;
        name = "Satellite Virtual DualSense";
        break;
    case GamepadIdentity::DualSenseEdge:
        usetup.id.vendor = DUALSENSE_VID;
        usetup.id.product = DUALSENSE_EDGE_PID;
        usetup.id.version = 0x0100;
        name = "Satellite Virtual DualSense Edge";
        break;
    case GamepadIdentity::SwitchPro:
        usetup.id.vendor = SWITCHPRO_VID;
        usetup.id.product = SWITCHPRO_PID;
        usetup.id.version = 0x0001;
        name = "Satellite Virtual Switch Pro Controller";
        break;
    default:
        usetup.id.vendor = XBOX_VID;
        usetup.id.product = XBOX_PID;
        usetup.id.version = 0x0110;
        name = "Satellite Virtual Xbox 360 Pad";
        break;
    }
    usetup.ff_effects_max = 16; // matches the in-tree xpad driver
    setNodeName(usetup, std::string(name) + " #" + std::to_string(serial));
    return usetup;
}

// The clickpad's evdev capability set: an indirect pointer whose whole
// surface is one button (BUTTONPAD, as libinput treats the DS4 trackpad),
// ABS_X/Y mirroring finger 0 and the ABS_MT_* two-finger stream, at the DS4's
// native resolution; ABS_MT_SLOT caps at the two-contact pad.
bool applyTouchpadCapabilities(int fd) {
    for (int ev : {EV_KEY, EV_ABS, EV_SYN}) {
        if (::ioctl(fd, UI_SET_EVBIT, ev) < 0) return false;
    }
    for (int prop : {INPUT_PROP_POINTER, INPUT_PROP_BUTTONPAD}) {
        if (::ioctl(fd, UI_SET_PROPBIT, prop) < 0) return false;
    }
    for (int btn : {BTN_TOUCH, BTN_TOOL_FINGER, BTN_TOOL_DOUBLETAP, BTN_LEFT}) {
        if (::ioctl(fd, UI_SET_KEYBIT, btn) < 0) return false;
    }
    for (int ax :
         {ABS_X, ABS_Y, ABS_MT_SLOT, ABS_MT_TRACKING_ID, ABS_MT_POSITION_X, ABS_MT_POSITION_Y}) {
        if (::ioctl(fd, UI_SET_ABSBIT, ax) < 0) return false;
    }
    return setupAbs(fd, ABS_X, 0, DS4_TOUCHPAD_RES_X - 1, 0, 0) &&
           setupAbs(fd, ABS_Y, 0, DS4_TOUCHPAD_RES_Y - 1, 0, 0) &&
           setupAbs(fd, ABS_MT_SLOT, 0, 1, 0, 0) &&
           setupAbs(fd, ABS_MT_TRACKING_ID, 0, 65535, 0, 0) &&
           setupAbs(fd, ABS_MT_POSITION_X, 0, DS4_TOUCHPAD_RES_X - 1, 0, 0) &&
           setupAbs(fd, ABS_MT_POSITION_Y, 0, DS4_TOUCHPAD_RES_Y - 1, 0, 0);
}

// The motion node: accelerometer and gyro axes only.
bool applyMotionCapabilities(int fd) {
    for (int ev : {EV_ABS, EV_SYN}) {
        if (::ioctl(fd, UI_SET_EVBIT, ev) < 0) return false;
    }
    // INPUT_PROP_ACCELEROMETER marks ABS_X/Y/Z + RX/RY/RZ as accel+gyro, not
    // stick axes; same convention as hid-playstation's DualSense motion node.
    if (::ioctl(fd, UI_SET_PROPBIT, INPUT_PROP_ACCELEROMETER) < 0) return false;
    for (int ax : {ABS_X, ABS_Y, ABS_Z, ABS_RX, ABS_RY, ABS_RZ}) {
        if (::ioctl(fd, UI_SET_ABSBIT, ax) < 0) return false;
    }
    // Accel ABS_X/Y/Z: resolution ~8192 units/g (wire LSB = 4/32767 g).
    // Gyro ABS_RX/RY/RZ: ~16 units/(deg/s) (wire LSB = 2000/32767 deg/s).
    return setupAbsRes(fd, ABS_X, -32768, 32767, 8192) &&
           setupAbsRes(fd, ABS_Y, -32768, 32767, 8192) &&
           setupAbsRes(fd, ABS_Z, -32768, 32767, 8192) &&
           setupAbsRes(fd, ABS_RX, -32768, 32767, 16) &&
           setupAbsRes(fd, ABS_RY, -32768, 32767, 16) && setupAbsRes(fd, ABS_RZ, -32768, 32767, 16);
}

// The relative pointer: motion, 2D wheel and five buttons.
bool applyRelMouseCapabilities(int fd) {
    for (int ev : {EV_REL, EV_KEY, EV_SYN}) {
        if (::ioctl(fd, UI_SET_EVBIT, ev) < 0) return false;
    }
    for (int rel : {REL_X, REL_Y, REL_WHEEL, REL_WHEEL_HI_RES, REL_HWHEEL, REL_HWHEEL_HI_RES}) {
        if (::ioctl(fd, UI_SET_RELBIT, rel) < 0) return false;
    }
    for (int btn : {BTN_LEFT, BTN_RIGHT, BTN_MIDDLE, BTN_SIDE, BTN_EXTRA}) {
        if (::ioctl(fd, UI_SET_KEYBIT, btn) < 0) return false;
    }
    return true;
}

bool applyAbsMouseCapabilities(int fd) {
    for (int ev : {EV_ABS, EV_REL, EV_KEY, EV_SYN}) {
        if (::ioctl(fd, UI_SET_EVBIT, ev) < 0) return false;
    }
    (void)::ioctl(fd, UI_SET_PROPBIT, INPUT_PROP_DIRECT);
    for (int ax : {ABS_X, ABS_Y}) {
        if (::ioctl(fd, UI_SET_ABSBIT, ax) < 0) return false;
    }
    for (int rel : {REL_WHEEL, REL_WHEEL_HI_RES, REL_HWHEEL, REL_HWHEEL_HI_RES}) {
        if (::ioctl(fd, UI_SET_RELBIT, rel) < 0) return false;
    }
    for (int btn : {BTN_LEFT, BTN_RIGHT, BTN_MIDDLE, BTN_SIDE, BTN_EXTRA}) {
        if (::ioctl(fd, UI_SET_KEYBIT, btn) < 0) return false;
    }
    return setupAbs(fd, ABS_X, 0, 65535, 0, 0) && setupAbs(fd, ABS_Y, 0, 65535, 0, 0);
}

bool applyKeyboardCapabilities(int fd) {
    for (int ev : {EV_KEY, EV_SYN}) {
        if (::ioctl(fd, UI_SET_EVBIT, ev) < 0) return false;
    }
    for (int code = KEY_ESC; code <= KEY_RIGHTMETA; ++code) {
        if (::ioctl(fd, UI_SET_KEYBIT, code) < 0) return false;
    }
    return true;
}

} // namespace

int GamepadAdapter::openUinputDevice(uint32_t serial, GamepadIdentity identity) {
    // O_RDWR (not O_WRONLY): the reader thread reads FF_UPLOAD/FF_ERASE/EV_FF back.
    const int fd = ::open("/dev/uinput", O_RDWR | O_NONBLOCK);
    if (fd < 0) return -1;
    const struct uinput_setup usetup = padSetupFor(identity, serial);
    setUinputPhys(fd, "satellite/virt-pad-" + std::to_string(serial));
    const bool created = applyPadCapabilities(fd, identity) &&
                         ::ioctl(fd, UI_DEV_SETUP, &usetup) == 0 && ::ioctl(fd, UI_DEV_CREATE) == 0;
    if (created) return fd;
    ::close(fd);
    return -1;
}

int GamepadAdapter::openMotionUinputDevice(uint32_t serial, GamepadIdentity identity) {
    // Output-only node (no FF readback), so O_WRONLY suffices.
    // Match parent gamepad's exact VID/PID and UI_SET_PHYS so SDL3, Steam Input,
    // and hid-playstation pair the IMU sibling with the right controller node.
    const int fd = ::open("/dev/uinput", O_WRONLY | O_NONBLOCK);
    if (fd < 0) return -1;
    const auto [vid, pid] = vidPidForIdentity(identity);
    struct uinput_setup usetup{};
    usetup.id.bustype = BUS_USB;
    usetup.id.vendor = vid;
    usetup.id.product = pid;
    usetup.id.version = 0x0100;
    setNodeName(usetup, "Satellite Virtual DualShock 4 Motion Sensors #" + std::to_string(serial));
    setUinputPhys(fd, "satellite/virt-pad-" + std::to_string(serial));
    const bool created = applyMotionCapabilities(fd) && ::ioctl(fd, UI_DEV_SETUP, &usetup) == 0 &&
                         ::ioctl(fd, UI_DEV_CREATE) == 0;
    if (created) return fd;
    ::close(fd);
    return -1;
}

int GamepadAdapter::openTouchpadUinputDevice(uint32_t serial, GamepadIdentity identity) {
    // Output-only node (no FF readback), so O_WRONLY suffices.
    // Match parent gamepad's exact VID/PID and UI_SET_PHYS for SDL3/Steam Input pairing.
    const int fd = ::open("/dev/uinput", O_WRONLY | O_NONBLOCK);
    if (fd < 0) return -1;
    const auto [vid, pid] = vidPidForIdentity(identity);
    struct uinput_setup usetup{};
    usetup.id.bustype = BUS_USB;
    usetup.id.vendor = vid;
    usetup.id.product = pid;
    usetup.id.version = 0x0100;
    setNodeName(usetup, "Satellite Virtual DualShock 4 Touchpad #" + std::to_string(serial));
    setUinputPhys(fd, "satellite/virt-pad-" + std::to_string(serial));
    const bool created = applyTouchpadCapabilities(fd) && ::ioctl(fd, UI_DEV_SETUP, &usetup) == 0 &&
                         ::ioctl(fd, UI_DEV_CREATE) == 0;
    if (created) return fd;
    ::close(fd);
    return -1;
}

int GamepadAdapter::openRelMouseUinputDevice() {
    const int fd = ::open("/dev/uinput", O_WRONLY | O_NONBLOCK);
    if (fd < 0) return -1;
    struct uinput_setup usetup{};
    usetup.id.bustype = BUS_VIRTUAL;
    usetup.id.vendor = VIRTUAL_INPUT_VID;
    usetup.id.product = VIRTUAL_POINTER_PID;
    usetup.id.version = 0x0100;
    setNodeName(usetup, "Satellite Virtual Pointer");
    setUinputPhys(fd, "satellite/virt-pointer");
    const bool created = applyRelMouseCapabilities(fd) && ::ioctl(fd, UI_DEV_SETUP, &usetup) == 0 &&
                         ::ioctl(fd, UI_DEV_CREATE) == 0;
    if (created) return fd;
    ::close(fd);
    return -1;
}

int GamepadAdapter::openAbsMouseUinputDevice() {
    const int fd = ::open("/dev/uinput", O_WRONLY | O_NONBLOCK);
    if (fd < 0) return -1;
    struct uinput_setup usetup{};
    usetup.id.bustype = BUS_VIRTUAL;
    usetup.id.vendor = VIRTUAL_INPUT_VID;
    usetup.id.product = VIRTUAL_ABS_POINTER_PID;
    usetup.id.version = 0x0100;
    setNodeName(usetup, "Satellite Virtual Absolute Pointer");
    setUinputPhys(fd, "satellite/virt-abs-pointer");
    const bool created = applyAbsMouseCapabilities(fd) && ::ioctl(fd, UI_DEV_SETUP, &usetup) == 0 &&
                         ::ioctl(fd, UI_DEV_CREATE) == 0;
    if (created) return fd;
    ::close(fd);
    return -1;
}

int GamepadAdapter::openKeyboardUinputDevice() {
    const int fd = ::open("/dev/uinput", O_WRONLY | O_NONBLOCK);
    if (fd < 0) return -1;
    struct uinput_setup usetup{};
    usetup.id.bustype = BUS_VIRTUAL;
    usetup.id.vendor = VIRTUAL_INPUT_VID;
    usetup.id.product = VIRTUAL_KEYBOARD_PID;
    usetup.id.version = 0x0100;
    setNodeName(usetup, "Satellite Virtual Keyboard");
    setUinputPhys(fd, "satellite/virt-kbd");
    const bool created = applyKeyboardCapabilities(fd) && ::ioctl(fd, UI_DEV_SETUP, &usetup) == 0 &&
                         ::ioctl(fd, UI_DEV_CREATE) == 0;
    if (created) return fd;
    ::close(fd);
    return -1;
}

bool GamepadAdapter::pluginDevice(uint32_t serial, GamepadIdentity identity) {
    if (!isValidSerial(serial)) return false;
    if (!busOpen_.load(std::memory_order_acquire)) return false;
    Device& dev = devices_[serial];
    if (dev.plugged.load(std::memory_order_acquire)) return false;
    int fd = openUinputDevice(serial, identity);
    if (fd < 0) return false;
    dev.fd = fd;
    dev.identity = identity;
    dev.touchTrackingId = 0;
    dev.touchSlotId[0] = -1;
    dev.touchSlotId[1] = -1;

    // DS4/DualSense/Edge have an IMU + touchpad; Switch Pro has an IMU, no touchpad.
    const bool ds4Family = identity == GamepadIdentity::DS4 ||
                           identity == GamepadIdentity::DualSense ||
                           identity == GamepadIdentity::DualSenseEdge;
    const bool hasMotion = ds4Family || identity == GamepadIdentity::SwitchPro;
    if (hasMotion) {
        // Best-effort: on failure the gamepad still works and the sample is
        // still cached by SessionService; only the evdev node is missing.
        dev.motionFd = openMotionUinputDevice(serial, identity);
        if (dev.motionFd < 0) {
            // Log so a too-old kernel / missing permission / exhausted /tmp
            // doesn't look like "no game subscribed". Pairs with motionBackendOk().
            satellite::io::stderrWritten(
                std::fprintf(stderr,
                             "satellite: failed to open motion uinput device for serial=%u; "
                             "motion samples will be cached but not forwarded\n",
                             serial));
        }
    }
    if (ds4Family) { dev.touchFd = openTouchpadUinputDevice(serial, identity); }
    dev.motionOk.store(dev.motionFd >= 0, std::memory_order_relaxed);
    startReader(serial, dev);
    dev.plugged.store(true, std::memory_order_release);
    return true;
}

bool GamepadAdapter::unplugDevice(uint32_t serial) {
    if (!isValidSerial(serial)) return true;
    Device& dev = devices_[serial];
    if (!dev.plugged.exchange(false, std::memory_order_acq_rel)) {
        return true; // never plugged, already gone
    }
    dev.motionOk.store(false, std::memory_order_relaxed);
    stopReader(serial, dev); // joins reader thread; safe to take the fd after
    if (dev.fd >= 0) destroyUinputNode(dev.fd, nodeName("gamepad", serial));
    if (dev.motionFd >= 0) destroyUinputNode(dev.motionFd, nodeName("motion", serial));
    if (dev.touchFd >= 0) destroyUinputNode(dev.touchFd, nodeName("touchpad", serial));
    dev.fd = -1;
    dev.motionFd = -1;
    dev.touchFd = -1;
    dev.effects.fill({});
    dev.pendingBattery.store(0, std::memory_order_relaxed);
    dev.lastWrittenBattery.store(0, std::memory_order_release);
    // close(fd) destroys a uinput device synchronously even if UI_DEV_DESTROY
    // failed, so removal is confirmed by reaching here.
    return true;
}

bool GamepadAdapter::isDevicePlugged(uint32_t serial) const {
    return isValidSerial(serial) && devices_[serial].plugged.load(std::memory_order_acquire);
}

// XUSB wButtons bit layout (matches core/types.h convention).
namespace {
constexpr uint16_t XUSB_DPAD_UP = 0x0001;
constexpr uint16_t XUSB_DPAD_DOWN = 0x0002;
constexpr uint16_t XUSB_DPAD_LEFT = 0x0004;
constexpr uint16_t XUSB_DPAD_RIGHT = 0x0008;
constexpr uint16_t XUSB_START = 0x0010;
constexpr uint16_t XUSB_BACK = 0x0020;
constexpr uint16_t XUSB_LS = 0x0040;
constexpr uint16_t XUSB_RS = 0x0080;
constexpr uint16_t XUSB_LB = 0x0100;
constexpr uint16_t XUSB_RB = 0x0200;
constexpr uint16_t XUSB_GUIDE = 0x0400;
constexpr uint16_t XUSB_A = 0x1000;
constexpr uint16_t XUSB_B = 0x2000;
constexpr uint16_t XUSB_X = 0x4000;
constexpr uint16_t XUSB_Y = 0x8000;

// Clamp so negating -32768 doesn't overflow when we flip Y for evdev's
// "down is positive" convention.
int32_t clampS16(int32_t v) {
    if (v < -32767) return -32767;
    if (v > 32767) return 32767;
    return v;
}

constexpr size_t MAX_BATCH_EVENTS = 32;

struct EventBatch {
    struct input_event events[MAX_BATCH_EVENTS]{};
    size_t count = 0;

    void add(uint16_t type, uint16_t code, int32_t value) {
        if (count == MAX_BATCH_EVENTS) return;
        struct input_event& ev = events[count++];
        ev.type = type;
        ev.code = code;
        ev.value = value;
    }

    bool writeTo(int fd) const {
        const size_t bytes = count * sizeof(struct input_event);
        return ::write(fd, events, bytes) == static_cast<ssize_t>(bytes);
    }
};

void addEdgePaddles(EventBatch& batch, uint32_t extButtons) {
    for (const auto& key : EDGE_PADDLE_KEYS) {
        batch.add(EV_KEY, static_cast<uint16_t>(key.code),
                  ((extButtons & key.extButton) != 0U) ? 1 : 0);
    }
}

} // namespace

bool GamepadAdapter::submitReport(uint32_t serial, const GamepadReport& report) {
    InputReport input;
    input.pad = report;
    return submitInput(serial, input);
}

bool GamepadAdapter::submitInput(uint32_t serial, const InputReport& input) {
    if (!isValidSerial(serial)) return false;
    const Device& dev = devices_[serial];
    if (!dev.plugged.load(std::memory_order_acquire) || dev.fd < 0) return false;
    const int fd = dev.fd;
    if (dev.identity == GamepadIdentity::SwitchPro) return submitSwitch(fd, input);
    const GamepadReport& report = input.pad;

    EventBatch batch;
    // XUSB Y is positive-up; evdev Y is positive-down, so invert.
    batch.add(EV_ABS, ABS_X, report.sThumbLX);
    batch.add(EV_ABS, ABS_Y, -clampS16(report.sThumbLY));
    batch.add(EV_ABS, ABS_RX, report.sThumbRX);
    batch.add(EV_ABS, ABS_RY, -clampS16(report.sThumbRY));

    batch.add(EV_ABS, ABS_Z, report.bLeftTrigger);
    batch.add(EV_ABS, ABS_RZ, report.bRightTrigger);

    int32_t hatX = 0, hatY = 0;
    if ((report.wButtons & XUSB_DPAD_LEFT) != 0) {
        hatX = -1;
    } else if ((report.wButtons & XUSB_DPAD_RIGHT) != 0) {
        hatX = 1;
    }
    if ((report.wButtons & XUSB_DPAD_UP) != 0) {
        hatY = -1;
    } else if ((report.wButtons & XUSB_DPAD_DOWN) != 0) {
        hatY = 1;
    }
    batch.add(EV_ABS, ABS_HAT0X, hatX);
    batch.add(EV_ABS, ABS_HAT0Y, hatY);

    batch.add(EV_KEY, BTN_A, ((report.wButtons & XUSB_A) != 0) ? 1 : 0);
    batch.add(EV_KEY, BTN_B, ((report.wButtons & XUSB_B) != 0) ? 1 : 0);
    batch.add(EV_KEY, BTN_X, ((report.wButtons & XUSB_X) != 0) ? 1 : 0);
    batch.add(EV_KEY, BTN_Y, ((report.wButtons & XUSB_Y) != 0) ? 1 : 0);
    batch.add(EV_KEY, BTN_TL, ((report.wButtons & XUSB_LB) != 0) ? 1 : 0);
    batch.add(EV_KEY, BTN_TR, ((report.wButtons & XUSB_RB) != 0) ? 1 : 0);
    batch.add(EV_KEY, BTN_SELECT, ((report.wButtons & XUSB_BACK) != 0) ? 1 : 0);
    batch.add(EV_KEY, BTN_START, ((report.wButtons & XUSB_START) != 0) ? 1 : 0);
    batch.add(EV_KEY, BTN_MODE, ((report.wButtons & XUSB_GUIDE) != 0) ? 1 : 0);
    batch.add(EV_KEY, BTN_THUMBL, ((report.wButtons & XUSB_LS) != 0) ? 1 : 0);
    batch.add(EV_KEY, BTN_THUMBR, ((report.wButtons & XUSB_RS) != 0) ? 1 : 0);
    if (dev.identity == GamepadIdentity::DualSenseEdge) addEdgePaddles(batch, input.extButtons);

    batch.add(EV_SYN, SYN_REPORT, 0);
    return batch.writeTo(fd);
}

bool GamepadAdapter::submitSwitch(int fd, const InputReport& input) {
    const GamepadReport& report = input.pad;
    EventBatch batch;
    batch.add(EV_ABS, ABS_X, report.sThumbLX);
    batch.add(EV_ABS, ABS_Y, -clampS16(report.sThumbLY));
    batch.add(EV_ABS, ABS_RX, report.sThumbRX);
    batch.add(EV_ABS, ABS_RY, -clampS16(report.sThumbRY));

    int32_t hatX = 0, hatY = 0;
    if ((report.wButtons & XUSB_DPAD_LEFT) != 0) {
        hatX = -1;
    } else if ((report.wButtons & XUSB_DPAD_RIGHT) != 0) {
        hatX = 1;
    }
    if ((report.wButtons & XUSB_DPAD_UP) != 0) {
        hatY = -1;
    } else if ((report.wButtons & XUSB_DPAD_DOWN) != 0) {
        hatY = 1;
    }
    batch.add(EV_ABS, ABS_HAT0X, hatX);
    batch.add(EV_ABS, ABS_HAT0Y, hatY);

    // SWITCH_BUTTONS[i] is SDL js index i; the wire source per index follows SDL's
    // Nintendo mapping (A/B + X/Y swapped; ZL/ZR digital from the triggers).
    const uint16_t b = report.wButtons;
    batch.add(EV_KEY, BTN_A, ((b & XUSB_B) != 0) ? 1 : 0);                           // js0  B
    batch.add(EV_KEY, BTN_B, ((b & XUSB_A) != 0) ? 1 : 0);                           // js1  A
    batch.add(EV_KEY, BTN_C, ((b & XUSB_X) != 0) ? 1 : 0);                           // js2  X
    batch.add(EV_KEY, BTN_X, ((b & XUSB_Y) != 0) ? 1 : 0);                           // js3  Y
    batch.add(EV_KEY, BTN_Y, ((input.extButtons & EXT_BUTTON_MISC1) != 0U) ? 1 : 0); // js4  capture
    batch.add(EV_KEY, BTN_Z, ((b & XUSB_LB) != 0) ? 1 : 0);                          // js5  L
    batch.add(EV_KEY, BTN_TL, ((b & XUSB_RB) != 0) ? 1 : 0);                         // js6  R
    batch.add(EV_KEY, BTN_TR, report.bLeftTrigger > SWITCH_TRIGGER_ON ? 1 : 0);      // js7  ZL
    batch.add(EV_KEY, BTN_TL2, report.bRightTrigger > SWITCH_TRIGGER_ON ? 1 : 0);    // js8  ZR
    batch.add(EV_KEY, BTN_TR2, ((b & XUSB_BACK) != 0) ? 1 : 0);                      // js9  minus
    batch.add(EV_KEY, BTN_SELECT, ((b & XUSB_START) != 0) ? 1 : 0);                  // js10 plus
    batch.add(EV_KEY, BTN_START, ((b & XUSB_GUIDE) != 0) ? 1 : 0);                   // js11 home
    batch.add(EV_KEY, BTN_MODE, ((b & XUSB_LS) != 0) ? 1 : 0);                       // js12 Lstick
    batch.add(EV_KEY, BTN_THUMBL, ((b & XUSB_RS) != 0) ? 1 : 0);                     // js13 Rstick

    batch.add(EV_SYN, SYN_REPORT, 0);
    return batch.writeTo(fd);
}

bool GamepadAdapter::submitMotion(uint32_t serial, const MotionReport& report) {
    if (!isValidSerial(serial)) return false;
    const Device& dev = devices_[serial];
    if (!dev.plugged.load(std::memory_order_acquire) || dev.motionFd < 0) return false;
    const int fd = dev.motionFd;

    // Raw int16 wire values emitted verbatim; the node's absinfo.resolution
    // carries the units (see openMotionUinputDevice). Batched into one write().
    EventBatch batch;
    batch.add(EV_ABS, ABS_RX, report.gyroX);
    batch.add(EV_ABS, ABS_RY, report.gyroY);
    batch.add(EV_ABS, ABS_RZ, report.gyroZ);
    batch.add(EV_ABS, ABS_X, report.accelX);
    batch.add(EV_ABS, ABS_Y, report.accelY);
    batch.add(EV_ABS, ABS_Z, report.accelZ);
    batch.add(EV_SYN, SYN_REPORT, 0);
    return batch.writeTo(fd);
}

bool GamepadAdapter::supportsIdentity(GamepadIdentity identity) const {
    // uinput can stamp any VID/PID; all five are wired (Switch Pro via a distinct
    // evdev layout + submit remap, empirically fitted to SDL's Nintendo mapping).
    return identity == GamepadIdentity::Xbox || identity == GamepadIdentity::DS4 ||
           identity == GamepadIdentity::DualSense || identity == GamepadIdentity::SwitchPro ||
           identity == GamepadIdentity::DualSenseEdge;
}

bool GamepadAdapter::supportsMotionForType(uint8_t controllerType) const {
    // Backend-shape, not per-serial: the motion-capable types get a motion node.
    return supportsIdentity(controllerIdentity(controllerType)) &&
           controllerTypeHasMotion(controllerType);
}

bool GamepadAdapter::motionBackendOk(uint32_t serial) const {
    // An unknown serial (unplug/query race) reads true: false would surface as a
    // phantom "broken backend" badge in the web UI when there's nothing to report.
    if (!isValidSerial(serial)) return true;
    const Device& dev = devices_[serial];
    if (!dev.plugged.load(std::memory_order_acquire)) return true;
    return dev.motionOk.load(std::memory_order_relaxed);
}

bool GamepadAdapter::submitTouchpad(uint32_t serial, const TouchpadReport& report) {
    if (!isValidSerial(serial)) return false;
    Device& dev = devices_[serial];
    if (!dev.plugged.load(std::memory_order_acquire) || dev.touchFd < 0) return false;
    const int fd = dev.touchFd;

    EventBatch batch;
    const TouchpadFinger* fingers[2] = {&report.finger0, &report.finger1};
    int activeCount = 0;
    for (int slot = 0; slot < 2; ++slot) {
        const TouchpadFinger& f = *fingers[slot];
        batch.add(EV_ABS, ABS_MT_SLOT, slot);
        if (f.active) {
            ++activeCount;
            // Fresh tracking id on touch-down, reused for the contact's life so
            // MT-B consumers see one continuous finger.
            if (dev.touchSlotId[slot] < 0) {
                dev.touchSlotId[slot] =
                    bits::asInt32(bits::asUint32(dev.touchTrackingId++) & 0xFFFFU);
            }
            batch.add(EV_ABS, ABS_MT_TRACKING_ID, dev.touchSlotId[slot]);
            batch.add(EV_ABS, ABS_MT_POSITION_X, touchpadWireToRange(f.x, DS4_TOUCHPAD_RES_X));
            batch.add(EV_ABS, ABS_MT_POSITION_Y, touchpadWireToRange(f.y, DS4_TOUCHPAD_RES_Y));
        } else if (dev.touchSlotId[slot] >= 0) {
            // Finger lifted: release the MT slot (tracking id -1).
            dev.touchSlotId[slot] = -1;
            batch.add(EV_ABS, ABS_MT_TRACKING_ID, -1);
        }
    }

    batch.add(EV_KEY, BTN_TOUCH, activeCount > 0 ? 1 : 0);
    batch.add(EV_KEY, BTN_TOOL_FINGER, activeCount == 1 ? 1 : 0);
    batch.add(EV_KEY, BTN_TOOL_DOUBLETAP, activeCount == 2 ? 1 : 0);
    batch.add(EV_KEY, BTN_LEFT, report.buttonPressed ? 1 : 0);

    // Mirror finger 0 onto ABS_X/Y so non-MT consumers track the primary contact.
    if (report.finger0.active) {
        batch.add(EV_ABS, ABS_X, touchpadWireToRange(report.finger0.x, DS4_TOUCHPAD_RES_X));
        batch.add(EV_ABS, ABS_Y, touchpadWireToRange(report.finger0.y, DS4_TOUCHPAD_RES_Y));
    }

    batch.add(EV_SYN, SYN_REPORT, 0);
    return batch.writeTo(fd);
}

bool GamepadAdapter::submitRelativeMouse(int dx, int dy, const MouseButtons& buttons, int wheelV) {
    return submitRelativeMouseEx(dx, dy, buttons, wheelV, 0);
}

bool GamepadAdapter::submitRelativeMouseEx(int dx, int dy, const MouseButtons& buttons, int wheelV,
                                           int wheelH) {
    // Pointer node is pre-opened on cold startup/ensureBusOpen() (never lazily opened on hot path).
    const int fd = relMouseFd_.load(std::memory_order_acquire);
    if (fd < 0) return false;

    EventBatch batch;
    if (dx != 0) batch.add(EV_REL, REL_X, dx);
    if (dy != 0) batch.add(EV_REL, REL_Y, dy);
    if (wheelV != 0) {
        // Wire wheel is 120/notch (hi-res); classic REL_WHEEL wants whole notches.
        batch.add(EV_REL, REL_WHEEL_HI_RES, wheelV);
        const int notches = wheelV / 120;
        if (notches != 0) batch.add(EV_REL, REL_WHEEL, notches);
    }
    if (wheelH != 0) {
        batch.add(EV_REL, REL_HWHEEL_HI_RES, wheelH);
        const int notchesH = wheelH / 120;
        if (notchesH != 0) batch.add(EV_REL, REL_HWHEEL, notchesH);
    }
    // Emit each button only on a level change so a held click presses once.
    const uint32_t nextBits = packLinuxMouseButtons(buttons);
    const uint32_t prevBits = relMouseBtnsBits_.exchange(nextBits, std::memory_order_acq_rel);
    if (prevBits != nextBits) {
        const MouseButtons prev = unpackLinuxMouseButtons(prevBits);
        if (buttons.left != prev.left) batch.add(EV_KEY, BTN_LEFT, buttons.left ? 1 : 0);
        if (buttons.right != prev.right) batch.add(EV_KEY, BTN_RIGHT, buttons.right ? 1 : 0);
        if (buttons.middle != prev.middle) batch.add(EV_KEY, BTN_MIDDLE, buttons.middle ? 1 : 0);
        if (buttons.back != prev.back) batch.add(EV_KEY, BTN_SIDE, buttons.back ? 1 : 0);
        if (buttons.forward != prev.forward) batch.add(EV_KEY, BTN_EXTRA, buttons.forward ? 1 : 0);
    }
    batch.add(EV_SYN, SYN_REPORT, 0);
    return batch.writeTo(fd);
}

bool GamepadAdapter::submitAbsolutePointerOnDisplay(uint32_t displayKey, uint16_t xNorm,
                                                    uint16_t yNorm, const MouseButtons& buttons,
                                                    uint8_t flags, int wheelV, int wheelH) {
    uint16_t projectedX = xNorm;
    uint16_t projectedY = yNorm;
    if ((flags & POINTER_ABS_FLAG_HAS_MOVE) != 0U) {
        satellite::screen::DisplayTopologySnapshot snap{};
        if (satellite::screen::globalDisplayRectTable().read(snap) && snap.count > 0U) {
            const satellite::screen::VirtualDeskNorm v =
                satellite::screen::projectNormToVirtualDesk(snap, displayKey, xNorm, yNorm);
            projectedX = v.x;
            projectedY = v.y;
        }
    }
    return submitAbsolutePointer(projectedX, projectedY, buttons, flags, wheelV, wheelH);
}

bool GamepadAdapter::submitAbsolutePointer(uint16_t xNorm, uint16_t yNorm,
                                           const MouseButtons& buttons, uint8_t flags, int wheelV,
                                           int wheelH) {
    const int fd = absMouseFd_.load(std::memory_order_acquire);
    if (fd < 0) return false;
    EventBatch batch;
    if ((flags & POINTER_ABS_FLAG_HAS_MOVE) != 0U) {
        batch.add(EV_ABS, ABS_X, static_cast<int32_t>(xNorm));
        batch.add(EV_ABS, ABS_Y, static_cast<int32_t>(yNorm));
    }
    if ((flags & POINTER_ABS_FLAG_HAS_BUTTONS) != 0U) {
        const uint32_t nextBits = packLinuxMouseButtons(buttons);
        const uint32_t prevBits = absMouseBtnsBits_.exchange(nextBits, std::memory_order_acq_rel);
        if (prevBits != nextBits) {
            const MouseButtons prev = unpackLinuxMouseButtons(prevBits);
            if (buttons.left != prev.left) batch.add(EV_KEY, BTN_LEFT, buttons.left ? 1 : 0);
            if (buttons.right != prev.right) batch.add(EV_KEY, BTN_RIGHT, buttons.right ? 1 : 0);
            if (buttons.middle != prev.middle) {
                batch.add(EV_KEY, BTN_MIDDLE, buttons.middle ? 1 : 0);
            }
            if (buttons.back != prev.back) batch.add(EV_KEY, BTN_SIDE, buttons.back ? 1 : 0);
            if (buttons.forward != prev.forward) {
                batch.add(EV_KEY, BTN_EXTRA, buttons.forward ? 1 : 0);
            }
        }
    }
    if ((flags & POINTER_ABS_FLAG_HAS_SCROLL) != 0U) {
        if (wheelV != 0) {
            batch.add(EV_REL, REL_WHEEL_HI_RES, wheelV);
            const int detents = wheelV / 120;
            if (detents != 0) batch.add(EV_REL, REL_WHEEL, detents);
        }
        if (wheelH != 0) {
            batch.add(EV_REL, REL_HWHEEL_HI_RES, wheelH);
            const int detentsH = wheelH / 120;
            if (detentsH != 0) batch.add(EV_REL, REL_HWHEEL, detentsH);
        }
    }
    if (batch.count == 0) return true;
    batch.add(EV_SYN, SYN_REPORT, 0);
    return batch.writeTo(fd);
}

bool GamepadAdapter::submitKeyboard(uint16_t hidUsage, uint16_t /*modifiers*/, uint8_t flags) {
    const int fd = keyboardFd_.load(std::memory_order_acquire);
    if (fd < 0) return false;
    const uint16_t keyCode = satellite::hidUsageToLinuxKeyCode(hidUsage);
    if (keyCode == 0) return false;
    const bool down = (flags & KEYBOARD_FLAG_DOWN) != 0U;
    const bool repeat = (flags & KEYBOARD_FLAG_REPEAT) != 0U;
    if (hidUsage < pressedHidKeys_.size()) {
        pressedHidKeys_[hidUsage].store(down, std::memory_order_relaxed);
    }
    EventBatch batch;
    batch.add(EV_KEY, keyCode, down ? (repeat ? 2 : 1) : 0);
    batch.add(EV_SYN, SYN_REPORT, 0);
    return batch.writeTo(fd);
}

void GamepadAdapter::releaseAllKeys() {
    const int fd = keyboardFd_.load(std::memory_order_acquire);
    if (fd < 0) return;
    EventBatch batch;
    for (uint16_t usage = 0; usage < static_cast<uint16_t>(pressedHidKeys_.size()); ++usage) {
        if (!pressedHidKeys_[usage].exchange(false, std::memory_order_acq_rel)) continue;
        const uint16_t keyCode = satellite::hidUsageToLinuxKeyCode(usage);
        if (keyCode == 0) continue;
        batch.add(EV_KEY, keyCode, 0);
        if (batch.count >= MAX_BATCH_EVENTS - 2U) {
            batch.add(EV_SYN, SYN_REPORT, 0);
            (void)batch.writeTo(fd);
            batch.count = 0;
        }
    }
    if (batch.count > 0) {
        batch.add(EV_SYN, SYN_REPORT, 0);
        (void)batch.writeTo(fd);
    }
}

// uinput has no battery or RGB channel (no UI_SET_BATTERY; EV_LED is single-bit),
// so mirror each update to /tmp/satellite/controller<serial>/ for operator
// userspace (OBS overlays, LED daemons). SessionService still caches the sample.

namespace {

constexpr mode_t PROXY_DIR_MODE = 0755;
constexpr mode_t PROXY_FILE_MODE = 0644;
constexpr mode_t WRITABLE_BY_OTHERS = static_cast<mode_t>(S_IWGRP) | static_cast<mode_t>(S_IWOTH);

// /tmp is shared, so a directory the mirror writes into must be a real
// directory this user owns and nobody else can write. Otherwise another account
// could create it first, or plant a symlink in it, and have Satellite truncate
// a file of the user's.
bool ownedPrivateDir(const std::string& dir) {
    if (::mkdir(dir.c_str(), PROXY_DIR_MODE) != 0 && errno != EEXIST) return false;
    struct stat st{};
    if (::lstat(dir.c_str(), &st) != 0) return false;
    const bool isDirectory = S_ISDIR(st.st_mode);
    const bool ours = st.st_uid == ::geteuid();
    const bool othersCannotWrite = (st.st_mode & WRITABLE_BY_OTHERS) == 0U;
    return isDirectory && ours && othersCannotWrite;
}

} // namespace

bool GamepadAdapter::writeSysfsProxyFile(const std::string& base, uint32_t serial, const char* leaf,
                                         const std::string& contents) {
    if (!ownedPrivateDir(base)) return false;
    const std::string dir = base + "/controller" + std::to_string(serial);
    if (!ownedPrivateDir(dir)) return false;

    const std::string path = dir + "/" + leaf;
    // Plain O_TRUNC (no rename): telemetry only, so a torn read yields stale
    // text, not corruption, and no rename-tmps leak on crash.
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW,
                          PROXY_FILE_MODE);
    if (fd < 0) return false;
    const auto want = static_cast<ssize_t>(contents.size());
    const ssize_t got = ::write(fd, contents.data(), contents.size());
    ::close(fd);
    return got == want;
}

constexpr uint32_t BATTERY_PENDING_BIT = 1u << 31U;

bool GamepadAdapter::submitBattery(uint32_t serial, const BatteryReport& report) {
    if (!isValidSerial(serial)) return false;
    const uint32_t packed =
        BATTERY_PENDING_BIT | (static_cast<uint32_t>(report.status) << 8U) | report.level;
    devices_[serial].pendingBattery.store(packed, std::memory_order_release);
    hasPendingBattery_.store(true, std::memory_order_release);
    return true;
}

void GamepadAdapter::refreshIdleInput() { static_cast<void>(flushPendingBattery()); }

bool GamepadAdapter::flushPendingBattery() {
    if (!hasPendingBattery_.exchange(false, std::memory_order_acq_rel)) return true;
    bool allOk = true;
    for (uint32_t serial = 1; serial <= MAX_BACKEND_CONTROLLERS; ++serial) {
        Device& dev = devices_[serial];
        const uint32_t packed = dev.pendingBattery.exchange(0, std::memory_order_acq_rel);
        if ((packed & BATTERY_PENDING_BIT) == 0U) continue;
        if (dev.lastWrittenBattery.load(std::memory_order_acquire) == packed) continue;
        const uint32_t payload = packed & 0xFFFFU;

        // "key=value" lines mirror the wire encoding: level 0..100 or 255 unknown;
        // status 0..4 per BATTERY_STATUS_*.
        const auto levelNum = static_cast<unsigned>(payload & 0xFFU);
        const auto statusNum = static_cast<unsigned>((payload >> 8U) & 0xFFU);
        const std::string level = std::to_string(levelNum);
        const std::string status = std::to_string(statusNum);
        std::string body;
        body.reserve(24 + level.size() + status.size());
        body.append("level=").append(level).append("\nstatus=").append(status).append("\n");
        const bool ok = writeSysfsProxyFile(proxyDir_, serial, "battery", body);
        if (ok) {
            dev.lastWrittenBattery.store(packed, std::memory_order_release);
        } else {
            allOk = false;
        }
        std::string msg;
        msg.reserve(64 + level.size() + status.size());
        msg.append("controller ")
            .append(std::to_string(serial))
            .append(" battery level=")
            .append(level)
            .append(" status=")
            .append(status)
            .append(ok ? " (proxy ok)" : " (proxy write failed)");
        logMsg(ok ? LogLevel::INFO : LogLevel::WARN, "uinput", msg);
    }
    return allOk;
}

#ifdef SATELLITE_BUILD_TESTS
void GamepadAdapter::invokeLightbarForTest(uint32_t serial, uint8_t r, uint8_t g, uint8_t b) {
    LightbarCallback cb;
    {
        std::lock_guard<TrackedMutex> lk(mtx_);
        cb = lightbarCb_;
    }
    if (cb) cb(serial, r, g, b);
}
#endif

void GamepadAdapter::setLightbarCallback(const LightbarCallback& cb) {
    // Rarely fires on uinput (no RGB readback) but keeps parity with ViGEm.
    std::lock_guard<TrackedMutex> lk(mtx_);
    lightbarCb_ = [inner = cb, dir = proxyDir_](uint32_t serial, uint8_t r, uint8_t g, uint8_t b) {
        const std::string colour = upperHexColour(r, g, b);
        const bool ok = writeSysfsProxyFile(dir, serial, "lightbar", colour + "\n");
        logMsg(ok ? LogLevel::INFO : LogLevel::WARN, "uinput",
               "controller " + std::to_string(serial) + " lightbar #" + colour +
                   (ok ? " (proxy ok)" : " (proxy write failed)"));

        if (inner) inner(serial, r, g, b);
    };
}

void GamepadAdapter::setRumbleCallback(RumbleCallback cb) {
    std::lock_guard<TrackedMutex> lk(mtx_);
    rumbleCb_ = std::move(cb);
    rumbleCbGen_.fetch_add(1, std::memory_order_release);
}

void GamepadAdapter::startReader(uint32_t serial, Device& dev) {
    int fds[2] = {-1, -1};
    if (::pipe(fds) != 0) return;
    // Non-blocking read side so a spurious wake (write side closed without a
    // byte) doesn't stall the reader.
    int flags = ::fcntl(fds[0], F_GETFL, 0);
    if (flags >= 0) {
        ::fcntl(fds[0], F_SETFL, bits::asInt32(bits::asUint32(flags) | bits::asUint32(O_NONBLOCK)));
    }
    dev.wakePipeRead = fds[0];
    dev.wakePipeWrite = fds[1];
    dev.readerRunning.store(true, std::memory_order_release);
    int devFd = dev.fd;
    int wakeFd = dev.wakePipeRead;
    dev.readerThread =
        std::thread([this, serial, devFd, wakeFd] { readerLoop(serial, devFd, wakeFd); });
}

void GamepadAdapter::stopReader(uint32_t serial, Device& dev) {
    if (!dev.readerRunning.exchange(false, std::memory_order_acq_rel)) return;
    int wakeWrite = dev.wakePipeWrite;
    int wakeRead = dev.wakePipeRead;
    dev.wakePipeWrite = -1;
    dev.wakePipeRead = -1;
    std::thread th = std::move(dev.readerThread);
    if (wakeWrite >= 0) {
        // EAGAIN: a wake byte is already queued, so the reader will still exit.
        const char b = 0;
        ssize_t n = 0;
        do { n = ::write(wakeWrite, &b, 1); } while (n < 0 && errno == EINTR);
        if (n < 0 && errno != EAGAIN) {
            satellite::io::stderrWritten(
                std::fprintf(stderr, "satellite: reader wake-pipe write failed for serial=%u: %s\n",
                             serial, std::strerror(errno)));
        }
    }
    blockingRegion("thread.join");
    if (th.joinable()) th.join();
    if (wakeWrite >= 0) ::close(wakeWrite);
    if (wakeRead >= 0) ::close(wakeRead);
}

// UI_FF_UPLOAD registers an effect: its magnitudes are cached under the
// kernel's effect id in the fixed 16-slot array (zero heap allocs), then the
// request is acked (the kernel keeps it pending until then).
void GamepadAdapter::onFfUpload(uint32_t serial, int fd, int requestId) {
    struct uinput_ff_upload upload{};
    upload.request_id = requestId;
    if (::ioctl(fd, UI_BEGIN_FF_UPLOAD, &upload) != 0) return;
    upload.retval = 0;
    if (upload.effect.type == FF_RUMBLE) {
        auto& table = devices_[serial].effects;
        Device::EffectEntry* target = nullptr;
        for (Device::EffectEntry& entry : table) {
            if (entry.active && entry.id == upload.effect.id) {
                target = &entry;
                break;
            }
            if (!entry.active && target == nullptr) target = &entry;
        }
        if (target != nullptr) {
            target->active = true;
            target->id = upload.effect.id;
            target->strong = upload.effect.u.rumble.strong_magnitude;
            target->weak = upload.effect.u.rumble.weak_magnitude;
        }
    }
    endFfRequest(fd, UI_END_FF_UPLOAD, &upload, "UI_END_FF_UPLOAD", serial);
}

// UI_FF_ERASE frees an effect; acked too, or the kernel rejects future uploads.
void GamepadAdapter::onFfErase(uint32_t serial, int fd, int requestId) {
    struct uinput_ff_erase erase{};
    erase.request_id = requestId;
    if (::ioctl(fd, UI_BEGIN_FF_ERASE, &erase) != 0) return;
    erase.retval = 0;
    for (Device::EffectEntry& entry : devices_[serial].effects) {
        if (entry.active && entry.id == static_cast<int>(erase.effect_id)) {
            entry = {};
            break;
        }
    }
    endFfRequest(fd, UI_END_FF_ERASE, &erase, "UI_END_FF_ERASE", serial);
}

// EV_FF plays (value > 0) or stops (value == 0) a registered effect. A stop, or
// an effect the kernel never uploaded, reaches the dish as zero magnitudes.
void GamepadAdapter::onFfPlay(uint32_t serial, int effectId, int playValue,
                              RumbleCallback& cachedCb, uint64_t& cachedGen) {
    RumbleReport rr{};
    if (playValue > 0) {
        for (const Device::EffectEntry& entry : devices_[serial].effects) {
            if (entry.active && entry.id == effectId) {
                rr.strongMagnitude = entry.strong;
                rr.weakMagnitude = entry.weak;
                break;
            }
        }
    }
    const uint64_t gen = rumbleCbGen_.load(std::memory_order_acquire);
    if (gen != cachedGen) {
        std::lock_guard<TrackedMutex> lk(mtx_);
        cachedCb = rumbleCb_;
        cachedGen = rumbleCbGen_.load(std::memory_order_acquire);
    }
    if (cachedCb) cachedCb(serial, rr);
}

// The loop is profile-agnostic: FF_RUMBLE has the same shape on every
// identity this adapter publishes, so the reader never needs to know which
// one it serves.
void GamepadAdapter::readerLoop(uint32_t serial, int fd, int wakeFd) {
    ScopedThreadRole role(ThreadRole::BackendWorker);
    RumbleCallback cachedCb;
    uint64_t cachedGen = 0;
    {
        std::lock_guard<TrackedMutex> lk(mtx_);
        cachedCb = rumbleCb_;
        cachedGen = rumbleCbGen_.load(std::memory_order_acquire);
    }
    while (true) {
        struct pollfd pfds[2]{};
        pfds[0].fd = fd;
        pfds[0].events = POLLIN;
        pfds[1].fd = wakeFd;
        pfds[1].events = POLLIN;
        const int rc = ::poll(pfds, 2, -1);
        if (rc < 0) {
            if (errno == EINTR) continue;
            return;
        }
        const uint32_t pollIn = bits::asUint32(POLLIN);
        if (bits::anySet(bits::u32(static_cast<uint16_t>(pfds[1].revents)), pollIn)) {
            return; // unplug / closeBus
        }
        if (!bits::anySet(bits::u32(static_cast<uint16_t>(pfds[0].revents)), pollIn)) continue;

        struct input_event ev{};
        const ssize_t n = ::read(fd, &ev, sizeof(ev));
        if (n != (ssize_t)sizeof(ev)) {
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) continue;
            return;
        }

        if (ev.type == EV_UINPUT && ev.code == UI_FF_UPLOAD) {
            onFfUpload(serial, fd, ev.value);
        } else if (ev.type == EV_UINPUT && ev.code == UI_FF_ERASE) {
            onFfErase(serial, fd, ev.value);
        } else if (ev.type == EV_FF) {
            onFfPlay(serial, ev.code, ev.value, cachedCb, cachedGen);
        }
    }
}

// SPDX-License-Identifier: LGPL-3.0-or-later

// Internal HotTable publication & connection-label helpers shared by
// SessionService's split translation units. Zero locks.
#pragma once

#include "core/hot_table.h"
#include "core/types.h"

#include <chrono>
#include <cstdint>
#include <string>

namespace satellite::session {

inline uint32_t padInfoWord(const Controller& ctrl) noexcept {
    return ctrl.active ? hotPadInfo(ctrl.caps, ctrl.controllerType, ctrl.touchpadMode) : 0u;
}

inline uint32_t padGenWord(const Controller& ctrl) noexcept {
    return ctrl.active ? ctrl.plugGen : 0u;
}

inline uint32_t padStampWord(const Controller& ctrl) noexcept {
    return ctrl.active ? ctrl.pointerStamp : 0u;
}

inline uint32_t sessionWord(const Connection& conn) noexcept {
    return hotSessionWord(conn.epoch, conn.mouseControlGranted,
                          conn.protocolVersion >= PROTOCOL_VERSION_POINTER_V5, conn.screen.granted,
                          conn.keyboardControlGranted, conn.clipboardGranted, conn.inputInteractive,
                          conn.inputGamepad);
}

inline void publishControllers(const Connection& conn, HotTable& table) noexcept {
    for (uint32_t serial = 1; serial <= static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS); serial++) {
        const uint32_t owner = table.padOwners[serial].load(std::memory_order_relaxed);
        if (owner == 0 || hotOwnerSlot(owner) != conn.slot) continue;
        const Controller& ctrl = conn.controllers[hotOwnerIndex(owner)];
        if (!ctrl.active || ctrl.serialNo != serial) {
            table.padOwners[serial].store(0, std::memory_order_release);
        }
    }
    for (size_t i = 0; i < MAX_CONTROLLERS_PER_CONN; i++) {
        const Controller& ctrl = conn.controllers[i];
        if (!ctrl.active || ctrl.serialNo == 0 ||
            ctrl.serialNo > static_cast<uint32_t>(MAX_BACKEND_CONTROLLERS)) {
            continue;
        }
        table.padOwners[ctrl.serialNo].store(hotPadOwner(conn.slot, static_cast<uint8_t>(i)),
                                             std::memory_order_release);
    }
    HotSlot& hot = *conn.hot;
    for (size_t i = 0; i < MAX_CONTROLLERS_PER_CONN; i++) {
        const Controller& ctrl = conn.controllers[i];
        hot.ctrl[i].store(hotCtrlWord(ctrl.active, ctrl.serialNo), std::memory_order_relaxed);
        hot.padInfo[i].store(padInfoWord(ctrl), std::memory_order_relaxed);
        hot.padGen[i].store(padGenWord(ctrl), std::memory_order_relaxed);
        hot.padStamp[i].store(padStampWord(ctrl), std::memory_order_relaxed);
    }
    hot.session.store(sessionWord(conn), std::memory_order_relaxed);
}

inline bool controllersPublished(const Connection& conn) noexcept {
    const HotSlot& hot = *conn.hot;
    for (size_t i = 0; i < MAX_CONTROLLERS_PER_CONN; i++) {
        const Controller& ctrl = conn.controllers[i];
        const uint32_t word = hotCtrlWord(ctrl.active, ctrl.serialNo);
        if (hot.ctrl[i].load(std::memory_order_relaxed) != word) return false;
        if (hot.padInfo[i].load(std::memory_order_relaxed) != padInfoWord(ctrl)) return false;
        if (hot.padGen[i].load(std::memory_order_relaxed) != padGenWord(ctrl)) return false;
        if (hot.padStamp[i].load(std::memory_order_relaxed) != padStampWord(ctrl)) return false;
    }
    return hot.session.load(std::memory_order_relaxed) == sessionWord(conn);
}

inline uint8_t safeTouchpadMode(uint8_t mode) noexcept {
    return mode < TOUCHPAD_MODE_COUNT ? mode : TOUCHPAD_MODE_OFF;
}

class ConnectionWrite {
  public:
    ConnectionWrite(Connection& conn, const RxEpoch& rx, HotTable& table)
        : conn_(conn), table_(table), write_(*conn.hot, rx) {}
    ~ConnectionWrite() { close(); }
    ConnectionWrite(const ConnectionWrite&) = delete;
    ConnectionWrite& operator=(const ConnectionWrite&) = delete;

    void close() {
        if (!open_) return;
        open_ = false;
        publishControllers(conn_, table_);
        write_.close();
    }

  private:
    Connection& conn_;
    HotTable& table_;
    HotWrite write_;
    bool open_ = true;
};

inline std::chrono::steady_clock::time_point lastPacketAt(const Connection& conn) noexcept {
    return hotTime(conn.hot->lastPacketTicks.load(std::memory_order_acquire));
}

inline std::string connectionLabel(const Connection& conn) {
    return conn.deviceName + " (" + conn.connectionId + ")";
}

} // namespace satellite::session

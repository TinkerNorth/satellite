// SPDX-License-Identifier: LGPL-3.0-or-later

// Named-pipe client for SatelliteVDisplayBroker + unified Windows
// IVirtualDisplayPort combining SatelliteVDisplay (IddCx 1.9/1.10) with
// automatic fallback to signed third-party virtual display drivers
// (SudoVDA / MttVDD / Parsec VDD).
#pragma once

#ifdef _WIN32

#include "core/screen/vdisplay_wire.h"
#include "core/screen/virtual_display_port.h"
#include "core/tracked_mutex.h"
#include "platform/windows/screen/third_party_vdd.h"
#include "platform/windows/screen/win_com.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <span>
#include <string>

namespace satellite::screen::win {

struct MappedVDisplayIpc {
    VDisplayControlBlock* control = nullptr;
    uint8_t* auRing = nullptr;
    size_t auRingBytes = 0U;
    uint8_t* cursorSection = nullptr;
    HANDLE orderEvent = nullptr;
    HANDLE auReadyEvent = nullptr;
    HANDLE cursorEvent = nullptr;
    bool ownedHandles = true;

    bool valid() const noexcept {
        return control != nullptr && auRing != nullptr && auRingBytes > 0U &&
               cursorSection != nullptr && orderEvent != nullptr && auReadyEvent != nullptr;
    }
};

class WindowsVirtualDisplayPort final : public IVirtualDisplayPort {
  public:
    WindowsVirtualDisplayPort() noexcept = default;
    ~WindowsVirtualDisplayPort() override;
    WindowsVirtualDisplayPort(const WindowsVirtualDisplayPort&) = delete;
    WindowsVirtualDisplayPort& operator=(const WindowsVirtualDisplayPort&) = delete;

    VirtualDisplayDriverInfo probeDriver() override;
    VirtualDisplayState startVirtualDisplay(const VirtualDisplayStartSpec& spec,
                                            std::string& errorDetail) override;
    void stopVirtualDisplay() override;
    VirtualDisplayState currentState() const override;

    // Additional control operations used by WindowsPicturePort & WindowsDisplayTopologyPort.
    bool updateVirtualDisplayMode(const VirtualDisplayStartSpec& spec, std::string& errorDetail);
    bool resetDriverPipeline(uint32_t resetKind, std::string& errorDetail);
    bool blankPhysicalMonitorsViaBroker(const std::string& virtualDisplayId,
                                        uint64_t virtualFramesDelivered, std::string& errorDetail);
    bool restorePhysicalMonitorsViaBroker(std::string& errorDetail);
    bool sendHeartbeat();

    bool brokerAvailable() const;
    const MappedVDisplayIpc& mappedIpc() const noexcept { return mapped_; }

    // Test seam allowing test_vdisplay_adapter to inject in-memory shared sections
    // without requiring LocalSystem SCM service installation in CI.
    struct TestTransport {
        std::function<std::string(const std::string& requestJson)> roundTrip;
        std::function<bool(MappedVDisplayIpc& outIpc)> mapSections;
    };
    void setTestTransport(TestTransport transport);

  private:
    bool ensureConnectedLocked(std::string& errorDetail);
    bool tryStartBrokerServiceLocked() const noexcept;
    bool roundTripLocked(const std::string& requestJson, std::string& responseJson,
                         std::string& errorDetail);
    bool mapDuplicatedHandlesLocked(uint64_t controlH, uint64_t auRingH, uint64_t cursorH,
                                    uint64_t orderEvH, uint64_t auReadyEvH, uint64_t cursorEvH,
                                    uint32_t auRingBytes, std::string& errorDetail);
    void unmapIpcLocked() noexcept;
    void closePipeLocked() noexcept;

    mutable TrackedMutex mtx_{"win.vdisplay.broker"};
    UniqueHandle pipe_;
    uint64_t nextRequestId_ = 1ULL;

    MappedVDisplayIpc mapped_{};
    UniqueHandle controlSection_;
    UniqueHandle auRingSection_;
    UniqueHandle cursorSection_;
    UniqueHandle orderEvent_;
    UniqueHandle auReadyEvent_;
    UniqueHandle cursorEvent_;

    ThirdPartyVddManager thirdPartyVdd_;
    bool usingThirdParty_ = false;
    VirtualDisplayState state_{};

    TestTransport testTransport_{};
    bool hasTestTransport_ = false;
};

} // namespace satellite::screen::win

#endif

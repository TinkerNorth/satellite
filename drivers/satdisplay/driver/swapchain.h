// SPDX-License-Identifier: MIT
#pragma once

#include "driver/wdf.h"
#include "frames/ring_mailbox.h"
#include "frames/ring_publisher.h"

#include <d3d11.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <thread>

namespace satdisplay::driver {

class SwapchainWorker {
  public:
    static SwapchainWorker* start(IDDCX_SWAPCHAIN swapchain, HANDLE frameReady, LUID renderAdapter,
                                  std::shared_ptr<frames::RingMailbox> mailbox);

    void commit(bool owned);
    bool stopWithin(DWORD timeoutMs);
    static void release(SwapchainWorker* worker);
    static void abandon(SwapchainWorker* worker);

    SwapchainWorker(const SwapchainWorker&) = delete;
    SwapchainWorker& operator=(const SwapchainWorker&) = delete;

  private:
    enum class State : std::uint8_t { Running, Finished, Abandoned };

    SwapchainWorker(IDDCX_SWAPCHAIN swapchain, HANDLE frameReady, LUID renderAdapter,
                    std::shared_ptr<frames::RingMailbox> mailbox);
    ~SwapchainWorker();

    void run();
    bool makeDevice();
    bool waitForCommit();
    void drain(frames::RingPublisher& publisher);
    bool takeFrames(frames::RingPublisher& publisher);
    void publishSurface(frames::RingPublisher& publisher, IDXGIResource* surface,
                        const frames::FrameTimes& times);
    LUID deviceAdapter() const;
    void finish();

    IDDCX_SWAPCHAIN swapchain_;
    HANDLE frameReady_;
    HANDLE stop_;
    HANDLE committed_;
    LUID renderAdapter_;
    const std::shared_ptr<frames::RingMailbox> mailbox_;
    bool onGpu_{false};
    std::atomic<bool> owned_{false};
    std::atomic<bool> stopping_{false};
    std::atomic<State> state_{State::Running};
    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
    Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDevice_;
    std::thread thread_;
};

} // namespace satdisplay::driver

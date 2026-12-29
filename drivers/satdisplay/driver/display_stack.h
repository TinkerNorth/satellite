// SPDX-License-Identifier: MIT
#pragma once

#include "core/lease_book.h"
#include "core/published.h"
#include "driver/wdf.h"
#include "frames/ring_mailbox.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <thread>
#include <utility>

namespace satdisplay::driver {

enum class Outcome : std::uint8_t { Done, Failed, Refused, TimedOut };

struct StackResult {
    Outcome outcome{Outcome::Failed};
    LUID adapter{};
    UINT targetId{};
};

struct LateResult {
    bool arrival{};
    std::uint64_t displayId{};
    std::uint64_t generation{};
    StackResult result;
};

class DisplayStack {
  public:
    explicit DisplayStack(std::shared_ptr<frames::FrameMailboxes> mailboxes)
        : mailboxes_(std::move(mailboxes)) {}
    ~DisplayStack();

    DisplayStack(const DisplayStack&) = delete;
    DisplayStack& operator=(const DisplayStack&) = delete;

    bool start();
    bool stop();
    void adapterReady(IDDCX_ADAPTER adapter);
    bool adapterIsReady() const;

    StackResult arrive(const DisplaySpec& spec, DWORD timeoutMs);
    StackResult depart(const Departure& departure, DWORD timeoutMs);

    bool busy() const;
    std::optional<LateResult> late();

    const Published& published() const { return published_; }

  private:
    enum class Job : std::uint8_t { None, Arrive, Depart };
    struct Tracked {
        IDDCX_MONITOR object{};
        std::uint64_t displayId{};
        std::uint64_t generation{};
    };

    StackResult run(DWORD timeoutMs);
    void serve();
    StackResult doArrive();
    StackResult doDepart();
    StackResult create(Monitor* monitor, IDDCX_MONITOR& object);

    const std::shared_ptr<frames::FrameMailboxes> mailboxes_;
    Published published_;
    std::atomic<IDDCX_ADAPTER> adapter_{nullptr};
    HANDLE posted_{nullptr};
    HANDLE finished_{nullptr};
    HANDLE stop_{nullptr};
    Job job_{Job::None};
    DisplaySpec spec_;
    Departure departure_;
    StackResult result_;
    std::atomic<bool> busy_{false};
    std::array<Tracked, MAX_DISPLAYS> tracked_{};
    std::thread thread_;
};

} // namespace satdisplay::driver

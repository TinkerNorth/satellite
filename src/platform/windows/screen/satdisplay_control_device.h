// SPDX-License-Identifier: MIT
// User-mode client for SatelliteDisplay.dll Protocol 1.2 IOCTLs.
#pragma once

#ifdef _WIN32

#include "core/screen/satdisplay_protocol.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <cstdint>
#include <optional>

namespace satdisplay {

enum class CallFailure : std::uint8_t { None, Refused, TimedOut, ShortReply, WrongNamespace };

template <typename Reply> struct CallResult {
    CallFailure failure{CallFailure::None};
    DWORD error{};
    Reply reply{};

    bool ok() const { return failure == CallFailure::None; }
};

class ControlDevice {
  public:
    static std::optional<ControlDevice> open();

    ControlDevice(ControlDevice&& other) noexcept;
    ControlDevice& operator=(ControlDevice&& other) noexcept;
    ControlDevice(const ControlDevice&) = delete;
    ControlDevice& operator=(const ControlDevice&) = delete;
    ~ControlDevice();

    CallResult<VersionReply> version(DWORD timeoutMs) const;
    CallResult<DisplayReply> create(const CreateRequest& request, DWORD timeoutMs) const;
    CallResult<StatusReply> remove(const RemoveRequest& request, DWORD timeoutMs) const;
    CallResult<StatusReply> feed(const FeedRequest& request, DWORD timeoutMs) const;
    CallResult<StatusReply> release(const ReleaseRequest& request, DWORD timeoutMs) const;
    CallResult<DisplayReply> reclaim(const ReclaimRequest& request, DWORD timeoutMs) const;
    CallResult<QueryReply> query(DWORD timeoutMs) const;
    CallResult<FramesReply> framesOpen(const FramesOpenRequest& request, DWORD timeoutMs) const;
    CallResult<StatusReply> framesClose(const FramesCloseRequest& request, DWORD timeoutMs) const;

  private:
    explicit ControlDevice(HANDLE handle) : handle_(handle) {}

    template <typename Request, typename Reply>
    CallResult<Reply> call(std::uint32_t code, const Request& request, DWORD timeoutMs) const;
    bool exchange(std::uint32_t code, void* buffer, DWORD inBytes, DWORD outBytes, DWORD timeoutMs,
                  DWORD& returned, DWORD& error) const;

    HANDLE handle_{INVALID_HANDLE_VALUE};
};

} // namespace satdisplay

#endif

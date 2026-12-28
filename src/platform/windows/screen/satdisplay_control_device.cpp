// SPDX-License-Identifier: MIT
#ifdef _WIN32

#include "platform/windows/screen/satdisplay_control_device.h"

#include <cfgmgr32.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace satdisplay {

namespace {

constexpr int LIST_ATTEMPTS = 3;

GUID windowsGuid(const Guid& guid) {
    GUID out{};
    out.Data1 = guid.data1;
    out.Data2 = guid.data2;
    out.Data3 = guid.data3;
    std::copy(guid.data4.begin(), guid.data4.end(), std::begin(out.Data4));
    return out;
}

std::vector<std::wstring> splitList(const std::vector<wchar_t>& list) {
    std::vector<std::wstring> paths;
    for (auto at = list.begin(); at != list.end() && *at != L'\0';) {
        const auto end = std::find(at, list.end(), L'\0');
        paths.emplace_back(at, end);
        at = end == list.end() ? end : end + 1;
    }
    return paths;
}

std::vector<std::wstring> presentInterfaces() {
    GUID guid = windowsGuid(DEVICE_INTERFACE);
    for (int attempt = 0; attempt < LIST_ATTEMPTS; ++attempt) {
        ULONG length = 0;
        if (CM_Get_Device_Interface_List_SizeW(
                &length, &guid, nullptr, CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS) {
            return {};
        }
        std::vector<wchar_t> list(length);
        const CONFIGRET listed = CM_Get_Device_Interface_ListW(
            &guid, nullptr, list.data(), length, CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
        if (listed == CR_SUCCESS) { return splitList(list); }
        if (listed != CR_BUFFER_SMALL) { return {}; }
    }
    return {};
}

} // namespace

std::optional<ControlDevice> ControlDevice::open() {
    for (const std::wstring& path : presentInterfaces()) {
        const HANDLE handle = CreateFileW(
            path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
            OPEN_EXISTING, FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IMPERSONATION,
            nullptr);
        if (handle != INVALID_HANDLE_VALUE) { return ControlDevice(handle); }
    }
    return std::nullopt;
}

ControlDevice::ControlDevice(ControlDevice&& other) noexcept
    : handle_(std::exchange(other.handle_, INVALID_HANDLE_VALUE)) {}

ControlDevice& ControlDevice::operator=(ControlDevice&& other) noexcept {
    if (this != &other) {
        if (handle_ != INVALID_HANDLE_VALUE) { CloseHandle(handle_); }
        handle_ = std::exchange(other.handle_, INVALID_HANDLE_VALUE);
    }
    return *this;
}

ControlDevice::~ControlDevice() {
    if (handle_ != INVALID_HANDLE_VALUE) { CloseHandle(handle_); }
}

bool ControlDevice::exchange(const std::uint32_t code, void* const buffer, const DWORD inBytes,
                             const DWORD outBytes, const DWORD timeoutMs, DWORD& returned,
                             DWORD& error) const {
    OVERLAPPED overlapped{};
    overlapped.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (overlapped.hEvent == nullptr) {
        error = GetLastError();
        return false;
    }
    BOOL done =
        DeviceIoControl(handle_, code, buffer, inBytes, buffer, outBytes, nullptr, &overlapped);
    if (done == FALSE && GetLastError() == ERROR_IO_PENDING) {
        if (WaitForSingleObject(overlapped.hEvent, timeoutMs) != WAIT_OBJECT_0) {
            CancelIoEx(handle_, &overlapped);
            GetOverlappedResult(handle_, &overlapped, &returned, TRUE);
            CloseHandle(overlapped.hEvent);
            error = WAIT_TIMEOUT;
            return false;
        }
        done = TRUE;
    }
    if (done != FALSE) { done = GetOverlappedResult(handle_, &overlapped, &returned, FALSE); }
    error = done != FALSE ? ERROR_SUCCESS : GetLastError();
    CloseHandle(overlapped.hEvent);
    return done != FALSE;
}

template <typename Request, typename Reply>
CallResult<Reply> ControlDevice::call(const std::uint32_t code, const Request& request,
                                      const DWORD timeoutMs) const {
    std::array<std::byte, std::max(sizeof(Request), sizeof(Reply))> buffer{};
    std::memcpy(buffer.data(), &request, sizeof(Request));
    DWORD returned = 0;
    DWORD error = 0;
    CallResult<Reply> result;
    if (!exchange(code, buffer.data(), sizeof(Request), sizeof(Reply), timeoutMs, returned,
                  error)) {
        result.failure = error == WAIT_TIMEOUT ? CallFailure::TimedOut : CallFailure::Refused;
        result.error = error;
        return result;
    }
    if (returned != sizeof(Reply)) {
        result.failure = CallFailure::ShortReply;
        return result;
    }
    std::memcpy(&result.reply, buffer.data(), sizeof(Reply));
    if (result.reply.header.api != API_NAMESPACE) { result.failure = CallFailure::WrongNamespace; }
    return result;
}

CallResult<VersionReply> ControlDevice::version(const DWORD timeoutMs) const {
    return call<VersionRequest, VersionReply>(IOCTL_VERSION, VersionRequest{}, timeoutMs);
}

CallResult<DisplayReply> ControlDevice::create(const CreateRequest& request,
                                               const DWORD timeoutMs) const {
    return call<CreateRequest, DisplayReply>(IOCTL_CREATE, request, timeoutMs);
}

CallResult<StatusReply> ControlDevice::remove(const RemoveRequest& request,
                                              const DWORD timeoutMs) const {
    return call<RemoveRequest, StatusReply>(IOCTL_REMOVE, request, timeoutMs);
}

CallResult<StatusReply> ControlDevice::feed(const FeedRequest& request,
                                            const DWORD timeoutMs) const {
    return call<FeedRequest, StatusReply>(IOCTL_FEED, request, timeoutMs);
}

CallResult<StatusReply> ControlDevice::release(const ReleaseRequest& request,
                                               const DWORD timeoutMs) const {
    return call<ReleaseRequest, StatusReply>(IOCTL_RELEASE, request, timeoutMs);
}

CallResult<DisplayReply> ControlDevice::reclaim(const ReclaimRequest& request,
                                                const DWORD timeoutMs) const {
    return call<ReclaimRequest, DisplayReply>(IOCTL_RECLAIM, request, timeoutMs);
}

CallResult<QueryReply> ControlDevice::query(const DWORD timeoutMs) const {
    return call<QueryRequest, QueryReply>(IOCTL_QUERY, QueryRequest{}, timeoutMs);
}

CallResult<FramesReply> ControlDevice::framesOpen(const FramesOpenRequest& request,
                                                  const DWORD timeoutMs) const {
    return call<FramesOpenRequest, FramesReply>(IOCTL_FRAMES_OPEN, request, timeoutMs);
}

CallResult<StatusReply> ControlDevice::framesClose(const FramesCloseRequest& request,
                                                   const DWORD timeoutMs) const {
    return call<FramesCloseRequest, StatusReply>(IOCTL_FRAMES_CLOSE, request, timeoutMs);
}

} // namespace satdisplay

#endif

// SPDX-License-Identifier: MIT
// Host-side frame ring reader for SatelliteDisplay Protocol 1.2.
// Uses Satellite's custom ComPtr<T> (zero <wrl/client.h> and zero static d3d11/dxgi linkage)
// so both MSVC and MSYS2 MinGW-w64 compile cleanly while respecting DLL-hardening policy.
#pragma once

#ifdef _WIN32

#include "core/screen/satdisplay_protocol.h"
#include "platform/windows/screen/win_com.h"

#include <d3d11.h>
#include <dxgi.h>

#include <array>
#include <cstdint>
#include <memory>
#include <optional>

namespace satdisplay {

class RingReader {
  public:
    static std::unique_ptr<RingReader> open(const FramesReply& reply, ID3D11Device& device);
    ~RingReader();

    RingReader(const RingReader&) = delete;
    RingReader& operator=(const RingReader&) = delete;

    std::uint64_t generation() const noexcept { return generation_; }
    std::uint32_t width() const noexcept { return width_; }
    std::uint32_t height() const noexcept { return height_; }
    DXGI_FORMAT format() const noexcept { return format_; }
    HANDLE frameEvent() const noexcept { return frameEvent_; }

    RingEnd end() const noexcept;
    std::optional<FrameSlot> take(ID3D11DeviceContext& context, ID3D11Texture2D& into) noexcept;

  private:
    explicit RingReader(const FramesReply& reply);

    bool mapPage();
    bool pageMatches() const;
    bool openTextures(ID3D11Device& device);

    const std::uint64_t generation_;
    const std::uint32_t width_;
    const std::uint32_t height_;
    const DXGI_FORMAT format_;
    std::array<HANDLE, FRAME_SLOTS> textureHandles_{};
    HANDLE section_{nullptr};
    HANDLE frameEvent_{nullptr};
    FramePage* page_{nullptr};
    std::array<satellite::screen::win::ComPtr<ID3D11Texture2D>, FRAME_SLOTS> textures_{};
    std::array<satellite::screen::win::ComPtr<IDXGIKeyedMutex>, FRAME_SLOTS> mutexes_{};
};

void closeHandles(const FramesReply& reply);

} // namespace satdisplay

#endif

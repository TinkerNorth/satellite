// SPDX-License-Identifier: MIT
#ifdef _WIN32

#include "platform/windows/screen/satdisplay_ring_reader.h"

#include "core/screen/satdisplay_frame_page.h"

#include <d3d11_1.h>

#include <algorithm>
#include <new>

namespace satdisplay {

namespace {

HANDLE handleOf(const std::uint64_t value) noexcept {
    return reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(value));
}

void closeValue(const std::uint64_t value) noexcept {
    if (value != 0) { CloseHandle(handleOf(value)); }
}

bool sizeFits(const FramesReply& reply) noexcept {
    return reply.width >= MIN_WIDTH && reply.width <= MAX_WIDTH && reply.height >= MIN_HEIGHT &&
           reply.height <= MAX_HEIGHT;
}

bool usable(const FramesReply& reply) noexcept {
    const bool handles = reply.page != 0 && reply.frameEvent != 0 &&
                         std::none_of(reply.textures.begin(), reply.textures.end(),
                                      [](const std::uint64_t value) { return value == 0; });
    return reply.header.api == API_NAMESPACE && reply.header.status == wire(ReplyStatus::Ok) &&
           reply.ringGeneration != 0 && reply.slotCount == FRAME_SLOTS && sizeFits(reply) &&
           handles;
}

} // namespace

void closeHandles(const FramesReply& reply) {
    for (const std::uint64_t value : reply.textures) { closeValue(value); }
    closeValue(reply.page);
    closeValue(reply.frameEvent);
}

RingReader::RingReader(const FramesReply& reply)
    : generation_(reply.ringGeneration), width_(reply.width), height_(reply.height),
      format_(static_cast<DXGI_FORMAT>(reply.format)), section_(handleOf(reply.page)),
      frameEvent_(handleOf(reply.frameEvent)) {
    std::transform(reply.textures.begin(), reply.textures.end(), textureHandles_.begin(), handleOf);
}

RingReader::~RingReader() {
    if (page_ != nullptr) { UnmapViewOfFile(page_); }
    for (const HANDLE handle : textureHandles_) {
        if (handle != nullptr) { CloseHandle(handle); }
    }
    for (const HANDLE handle : {section_, frameEvent_}) {
        if (handle != nullptr) { CloseHandle(handle); }
    }
}

std::unique_ptr<RingReader> RingReader::open(const FramesReply& reply, ID3D11Device& device) {
    if (!usable(reply)) {
        closeHandles(reply);
        return nullptr;
    }
    std::unique_ptr<RingReader> reader(new (std::nothrow) RingReader(reply));
    if (reader == nullptr) {
        closeHandles(reply);
        return nullptr;
    }
    if (!reader->mapPage() || !reader->pageMatches() || !reader->openTextures(device)) {
        return nullptr;
    }
    return reader;
}

bool RingReader::mapPage() {
    void* const view = MapViewOfFile(section_, FILE_MAP_READ, 0, 0, FRAME_PAGE_BYTES);
    page_ = static_cast<FramePage*>(view);
    return page_ != nullptr;
}

bool RingReader::pageMatches() const {
    return page_->api == API_NAMESPACE && page_->ringGeneration == generation_ &&
           page_->slotCount == FRAME_SLOTS;
}

bool RingReader::openTextures(ID3D11Device& device) {
    satellite::screen::win::ComPtr<ID3D11Device1> device1;
    if (FAILED(device.QueryInterface(__uuidof(ID3D11Device1), device1.vput())) || !device1) {
        return false;
    }
    for (std::uint32_t slot = 0; slot < FRAME_SLOTS; ++slot) {
        D3D11_TEXTURE2D_DESC desc{};
        if (FAILED(device1->OpenSharedResource1(textureHandles_[slot], __uuidof(ID3D11Texture2D),
                                                textures_[slot].vput())) ||
            !textures_[slot] ||
            FAILED(textures_[slot]->QueryInterface(__uuidof(IDXGIKeyedMutex),
                                                   mutexes_[slot].vput())) ||
            !mutexes_[slot]) {
            return false;
        }
        textures_[slot]->GetDesc(&desc);
        if (desc.Width != width_ || desc.Height != height_ || desc.Format != format_) {
            return false;
        }
    }
    return true;
}

RingEnd RingReader::end() const noexcept { return loadEnd(*page_).value_or(RingEnd::DisplayGone); }

std::optional<FrameSlot> RingReader::take(ID3D11DeviceContext& context,
                                          ID3D11Texture2D& into) noexcept {
    const std::optional<LatestFrame> latest = loadLatest(*page_);
    if (!latest) { return std::nullopt; }
    IDXGIKeyedMutex& mutex = *mutexes_[latest->slot].get();
    if (mutex.AcquireSync(SLOT_WRITTEN_KEY, 0) != S_OK) { return std::nullopt; }
    const FrameSlot facts = loadSlot(page_->slots[latest->slot]);
    context.CopyResource(&into, textures_[latest->slot].get());
    mutex.ReleaseSync(SLOT_FREE_KEY);
    return facts;
}

} // namespace satdisplay

#endif

// SPDX-License-Identifier: MIT
#include "frames/ring_writer.h"

#include "core/screen/satdisplay_frame_page.h"

#include <d3d11_1.h>

#include <algorithm>
#include <new>
#include <utility>

namespace satdisplay::frames {

SlotOrder writeOrder(const std::array<std::uint64_t, FRAME_SLOTS>& written) {
    const auto newest = std::max_element(written.begin(), written.end());
    SlotOrder order;
    for (std::uint32_t slot = 0; slot < FRAME_SLOTS; ++slot) {
        if (written[slot] != 0 && written.begin() + slot == newest) { continue; }
        order.slots[order.count++] = slot;
    }
    std::stable_sort(order.slots.begin(), order.slots.begin() + order.count,
                     [&written](const std::uint32_t one, const std::uint32_t other) {
                         return written[one] < written[other];
                     });
    return order;
}

std::unique_ptr<RingWriter> RingWriter::open(const std::shared_ptr<FrameRing>& ring,
                                             ID3D11Device& device) {
    ComPtr<ID3D11Device1> device1;
    std::unique_ptr<RingWriter> writer(new (std::nothrow) RingWriter(ring));
    if (writer == nullptr || FAILED(device.QueryInterface(__uuidof(ID3D11Device1), device1.putVoid()))) {
        return nullptr;
    }
    for (std::uint32_t slot = 0; slot < FRAME_SLOTS; ++slot) {
        if (FAILED(device1->OpenSharedResource1(ring->texture(slot), __uuidof(ID3D11Texture2D),
                                                writer->textures_[slot].putVoid())) ||
            FAILED(writer->textures_[slot].As(writer->mutexes_[slot]))) {
            return nullptr;
        }
    }
    if (const std::optional<LatestFrame> latest = loadLatest(ring->page())) {
        writer->sequence_ = latest->sequence;
        writer->written_[latest->slot] = latest->sequence;
    }
    return writer;
}

bool RingWriter::fits(ID3D11Texture2D& frame) const {
    D3D11_TEXTURE2D_DESC desc{};
    frame.GetDesc(&desc);
    const RingShape& shape = ring_->shape();
    return desc.Width == shape.width && desc.Height == shape.height && desc.Format == shape.format;
}

std::optional<std::uint32_t> RingWriter::claimSlot() {
    const SlotOrder order = writeOrder(written_);
    for (std::uint32_t at = 0; at < order.count; ++at) {
        IDXGIKeyedMutex& mutex = *mutexes_[order.slots[at]].Get();
        if (mutex.AcquireSync(SLOT_FREE_KEY, 0) == S_OK ||
            mutex.AcquireSync(SLOT_WRITTEN_KEY, 0) == S_OK) {
            return order.slots[at];
        }
    }
    return std::nullopt;
}

Written RingWriter::write(ID3D11DeviceContext& context, ID3D11Texture2D& frame,
                          const FrameTimes& times) {
    if (!fits(frame)) { return Written::Changed; }
    const std::optional<std::uint32_t> slot = claimSlot();
    if (!slot) { return Written::Dropped; }
    context.CopyResource(textures_[*slot].Get(), &frame);
    const std::uint64_t sequence = sequence_ + 1;
    storeSlot(ring_->page().slots[*slot],
              FrameSlot{sequence, times.acquiredQpc, times.presentQpc, times.frameNumber,
                        times.colorSpace, times.sdrWhiteNits, times.peakNits});
    if (FAILED(mutexes_[*slot]->ReleaseSync(SLOT_WRITTEN_KEY))) { return Written::Dropped; }
    sequence_ = sequence;
    written_[*slot] = sequence;
    storeLatest(ring_->page(), LatestFrame{sequence, *slot});
    ring_->signal();
    return Written::Published;
}

} // namespace satdisplay::frames

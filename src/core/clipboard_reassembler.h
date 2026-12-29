// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include "core/types.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace satellite {

class ClipboardChunkReassembler {
  public:
    explicit ClipboardChunkReassembler(size_t maxBytes = 65536U) noexcept : maxBytes_(maxBytes) {}

    void reset() noexcept {
        expectedChunks_ = 0U;
        receivedChunks_ = 0U;
        buffer_.clear();
    }

    std::optional<std::string> push(const ClipboardMessage& msg) {
        if (msg.mimeType != CLIPBOARD_MIME_TEXT_PLAIN || msg.chunkTotal == 0U ||
            msg.chunkIdx >= msg.chunkTotal) {
            return std::nullopt;
        }
        if (msg.chunkIdx == 0U || msg.transferId != transferId_) {
            transferId_ = msg.transferId;
            expectedChunks_ = msg.chunkTotal;
            receivedChunks_ = 0U;
            buffer_.clear();
        }
        if (msg.chunkIdx != receivedChunks_) return std::nullopt;
        const std::string_view piece = msg.chunk();
        if (buffer_.size() + piece.size() > maxBytes_) {
            reset();
            return std::nullopt;
        }
        buffer_.append(piece.data(), piece.size());
        ++receivedChunks_;
        if (receivedChunks_ != expectedChunks_) return std::nullopt;
        std::string completed = std::move(buffer_);
        reset();
        return completed;
    }

  private:
    size_t maxBytes_ = 65536U;
    uint32_t transferId_ = 0U;
    uint16_t expectedChunks_ = 0U;
    uint16_t receivedChunks_ = 0U;
    std::string buffer_;
};

} // namespace satellite

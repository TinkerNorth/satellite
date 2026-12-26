// SPDX-License-Identifier: LGPL-3.0-or-later

// Keys and sealing of the media lane (docs/contract.md, "The media lane"). One
// key for each direction of a stream, apart from the session's; libsodium-backed
// like net/session_crypto, and as bare: no locks, no allocation, no logging.
#pragma once

#include "core/screen/media_wire.h"
#include "core/screen/stream_params.h"
#include "core/screen/replay_window.h"
#include "core/types.h"

#include <sodium.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace satellite::screen {

enum class MediaDirection : uint8_t { ClientToHost = 0x00, HostToClient = 0x01 };

inline constexpr size_t STREAM_SALT_BYTES = 16;
inline constexpr size_t VIEWER_TAG_BYTES = 8;
using StreamSalt = std::array<uint8_t, STREAM_SALT_BYTES>;
using ViewerTag = std::array<uint8_t, VIEWER_TAG_BYTES>;
using MediaKeyBytes = std::array<uint8_t, CRYPTO_KEY_SIZE>;

MediaKeyBytes deriveMediaKey(std::span<const uint8_t, CRYPTO_KEY_SIZE> pairingKey,
                             std::span<const uint8_t, STREAM_SALT_BYTES> streamSalt,
                             std::span<const uint8_t, VIEWER_SALT_BYTES> viewerSalt,
                             MediaDirection direction, uint32_t streamId) noexcept;

// Which viewer a stream was made for, without giving its salt back.
ViewerTag viewerTag(std::span<const uint8_t, VIEWER_SALT_BYTES> viewerSalt) noexcept;

// A stream's probe tokens: nobody who has not opened the PROBE can tell the next one.
// A keyed hash of a count, because the send thread asks the system for nothing.
class ProbeTokens {
  public:
    ProbeTokens() noexcept { randombytes_buf(key_.data(), key_.size()); }
    ~ProbeTokens() { sodium_memzero(key_.data(), key_.size()); }
    ProbeTokens(const ProbeTokens&) = delete;
    ProbeTokens& operator=(const ProbeTokens&) = delete;

    ProbeToken next() noexcept;

  private:
    std::array<uint8_t, crypto_shorthash_KEYBYTES> key_{};
    uint64_t made_ = 0;
};

// Whether this CPU runs AES-256-GCM. Needs a sodium_init() that already happened.
bool aes256GcmAvailable() noexcept;

// One direction's key with its cipher's expanded state; wiped when it goes.
class MediaKey {
  public:
    MediaKey(MediaCipher cipher, const MediaKeyBytes& key) noexcept;
    ~MediaKey();
    MediaKey(const MediaKey&) = delete;
    MediaKey& operator=(const MediaKey&) = delete;

    // Seals `datagram` in place: the caller wrote the clear header and the
    // message, and left MEDIA_TAG_BYTES at the end for the tag. False when it is
    // not a datagram of the lane or this CPU cannot run the cipher.
    bool seal(uint64_t packetNumber, std::span<uint8_t> datagram) const noexcept;
    // The message inside, decrypted in place; nothing when the tag is wrong. What
    // a refused datagram holds afterwards is unspecified.
    std::optional<std::span<uint8_t>> open(uint64_t packetNumber,
                                           std::span<uint8_t> datagram) const noexcept;

  private:
    bool usable() const noexcept;

    // libsodium aligns its state to 16. Bytes with room to place it leave this
    // class, and every class that holds one, without padding (MSVC's C4324).
    std::array<uint8_t, sizeof(crypto_aead_aes256gcm_state) + alignof(crypto_aead_aes256gcm_state)>
        aesStorage_;
    crypto_aead_aes256gcm_state* aes_ = nullptr; // null unless the cipher is AES and can run
    MediaKeyBytes key_;
    MediaCipher cipher_;
};

// Numbers a direction's datagrams, so no caller can use a number twice under a key.
class MediaSealer {
  public:
    MediaSealer(MediaCipher cipher, const MediaKeyBytes& key, uint32_t streamId) noexcept
        : key_(cipher, key), streamId_(streamId) {}

    // Seals a datagram whose message starts at MEDIA_CLEAR_HEADER_BYTES, and gives
    // the packet number it went out under.
    std::optional<uint64_t> seal(std::span<uint8_t> datagram) noexcept;
    uint64_t nextPacketNumber() const noexcept { return next_; }

  private:
    MediaKey key_;
    uint64_t next_ = 0;
    uint32_t streamId_;
};

struct OpenedDatagram {
    uint64_t packetNumber = 0;
    std::span<const uint8_t> inner;
};

class MediaOpener {
  public:
    MediaOpener(MediaCipher cipher, const MediaKeyBytes& key, uint32_t streamId) noexcept
        : key_(cipher, key), streamId_(streamId) {}

    // The replay window is asked before the tag is computed and moved only after
    // it verified, so a forged datagram costs no more than its own check.
    std::optional<OpenedDatagram> open(std::span<uint8_t> datagram) noexcept;
    const ReplayWindow& window() const noexcept { return window_; }

  private:
    MediaKey key_;
    ReplayWindow window_;
    uint32_t streamId_;
};

} // namespace satellite::screen

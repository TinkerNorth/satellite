// SPDX-License-Identifier: LGPL-3.0-or-later
#include "media_crypto.h"

#include "core/bits.h"

#include <algorithm>
#include <memory>
#include <new>
#include <string_view>
#include <type_traits>

namespace satellite::screen {

namespace {

constexpr std::string_view MEDIA_KEY_LABEL = "satellite-media-v1";
constexpr std::string_view VIEWER_TAG_LABEL = "satellite-viewer-tag";
static_assert(PROBE_TOKEN_BYTES == crypto_shorthash_BYTES);
constexpr size_t NONCE_BYTES = crypto_aead_chacha20poly1305_ietf_NPUBBYTES;
static_assert(NONCE_BYTES == crypto_aead_aes256gcm_NPUBBYTES);
static_assert(MEDIA_TAG_BYTES == crypto_aead_chacha20poly1305_ietf_ABYTES);
static_assert(MEDIA_TAG_BYTES == crypto_aead_aes256gcm_ABYTES);
static_assert(CRYPTO_KEY_SIZE == crypto_aead_aes256gcm_KEYBYTES);

using Mac = std::array<uint8_t, crypto_auth_hmacsha256_BYTES>;

Mac hmacSha256(std::span<const uint8_t> key, std::span<const uint8_t> message) noexcept {
    Mac out;
    crypto_auth_hmacsha256_state state;
    crypto_auth_hmacsha256_init(&state, key.data(), key.size());
    crypto_auth_hmacsha256_update(&state, message.data(), message.size());
    crypto_auth_hmacsha256_final(&state, out.data());
    sodium_memzero(&state, sizeof(state));
    return out;
}

std::array<uint8_t, NONCE_BYTES> nonceOf(uint64_t packetNumber) noexcept {
    std::array<uint8_t, NONCE_BYTES> nonce{};
    bits::storeBe64(nonce.data() + 4, packetNumber);
    return nonce;
}

bool isMediaDatagram(std::span<const uint8_t> datagram) noexcept {
    return datagram.size() > MEDIA_OVERHEAD_BYTES && datagram.size() <= MEDIA_DATAGRAM_MAX_BYTES;
}

} // namespace

MediaKeyBytes deriveMediaKey(std::span<const uint8_t, CRYPTO_KEY_SIZE> pairingKey,
                             std::span<const uint8_t, STREAM_SALT_BYTES> streamSalt,
                             std::span<const uint8_t, VIEWER_SALT_BYTES> viewerSalt,
                             MediaDirection direction, uint32_t streamId) noexcept {
    // RFC 5869 with one 32-byte output block: OKM = HMAC(HMAC(salt, ikm), info || 0x01).
    std::array<uint8_t, MEDIA_KEY_LABEL.size() + 1 + 4 + 1> info{};
    std::copy(MEDIA_KEY_LABEL.begin(), MEDIA_KEY_LABEL.end(), info.begin());
    info[MEDIA_KEY_LABEL.size()] = static_cast<uint8_t>(direction);
    bits::storeBe32(info.data() + MEDIA_KEY_LABEL.size() + 1, streamId);
    info.back() = 0x01;

    std::array<uint8_t, STREAM_SALT_BYTES + VIEWER_SALT_BYTES> salt{};
    std::copy(streamSalt.begin(), streamSalt.end(), salt.begin());
    std::copy(viewerSalt.begin(), viewerSalt.end(), salt.begin() + STREAM_SALT_BYTES);
    Mac prk = hmacSha256(salt, pairingKey);
    sodium_memzero(salt.data(), salt.size());
    const Mac okm = hmacSha256(prk, info);
    sodium_memzero(prk.data(), prk.size());
    static_assert(std::is_same_v<Mac, MediaKeyBytes>, "one HKDF block fills the key");
    return okm;
}

ViewerTag viewerTag(std::span<const uint8_t, VIEWER_SALT_BYTES> viewerSalt) noexcept {
    std::array<uint8_t, VIEWER_TAG_LABEL.size() + VIEWER_SALT_BYTES> input{};
    std::copy(viewerSalt.begin(), viewerSalt.end(),
              std::copy(VIEWER_TAG_LABEL.begin(), VIEWER_TAG_LABEL.end(), input.begin()));
    std::array<uint8_t, crypto_hash_sha256_BYTES> hash{};
    crypto_hash_sha256(hash.data(), input.data(), input.size());
    sodium_memzero(input.data(), input.size());
    ViewerTag tag{};
    std::copy_n(hash.begin(), tag.size(), tag.begin());
    return tag;
}

ProbeToken ProbeTokens::next() noexcept {
    std::array<uint8_t, sizeof(uint64_t)> message{};
    bits::storeBe64(message.data(), ++made_);
    ProbeToken out{};
    crypto_shorthash(out.data(), message.data(), message.size(), key_.data());
    return out;
}

bool aes256GcmAvailable() noexcept { return crypto_aead_aes256gcm_is_available() != 0; }

MediaKey::MediaKey(MediaCipher cipher, const MediaKeyBytes& key) noexcept
    : aesStorage_{}, key_(key), cipher_(cipher) {
    if (cipher_ != MediaCipher::Aes256Gcm || !aes256GcmAvailable()) return;
    void* place = aesStorage_.data();
    size_t room = aesStorage_.size();
    std::align(alignof(crypto_aead_aes256gcm_state), sizeof(crypto_aead_aes256gcm_state), place,
               room);
    aes_ = new (place) crypto_aead_aes256gcm_state;
    crypto_aead_aes256gcm_beforenm(aes_, key_.data());
}

MediaKey::~MediaKey() {
    sodium_memzero(aesStorage_.data(), aesStorage_.size());
    sodium_memzero(key_.data(), key_.size());
}

bool MediaKey::usable() const noexcept {
    return cipher_ == MediaCipher::ChaCha20Poly1305 || aes_ != nullptr;
}

bool MediaKey::seal(uint64_t packetNumber, std::span<uint8_t> datagram) const noexcept {
    if (!usable() || !isMediaDatagram(datagram)) return false;
    const std::array<uint8_t, NONCE_BYTES> nonce = nonceOf(packetNumber);
    uint8_t* message = datagram.data() + MEDIA_CLEAR_HEADER_BYTES;
    const size_t messageBytes = datagram.size() - MEDIA_OVERHEAD_BYTES;
    switch (cipher_) {
    case MediaCipher::ChaCha20Poly1305:
        return crypto_aead_chacha20poly1305_ietf_encrypt(message, nullptr, message, messageBytes,
                                                         datagram.data(), MEDIA_CLEAR_HEADER_BYTES,
                                                         nullptr, nonce.data(), key_.data()) == 0;
    case MediaCipher::Aes256Gcm:
        return crypto_aead_aes256gcm_encrypt_afternm(message, nullptr, message, messageBytes,
                                                     datagram.data(), MEDIA_CLEAR_HEADER_BYTES,
                                                     nullptr, nonce.data(), aes_) == 0;
    }
    return false;
}

std::optional<std::span<uint8_t>> MediaKey::open(uint64_t packetNumber,
                                                 std::span<uint8_t> datagram) const noexcept {
    if (!usable() || !isMediaDatagram(datagram)) return std::nullopt;
    const std::array<uint8_t, NONCE_BYTES> nonce = nonceOf(packetNumber);
    uint8_t* sealed = datagram.data() + MEDIA_CLEAR_HEADER_BYTES;
    const size_t sealedBytes = datagram.size() - MEDIA_CLEAR_HEADER_BYTES;
    bool verified = false;
    switch (cipher_) {
    case MediaCipher::ChaCha20Poly1305:
        verified = crypto_aead_chacha20poly1305_ietf_decrypt(
                       sealed, nullptr, nullptr, sealed, sealedBytes, datagram.data(),
                       MEDIA_CLEAR_HEADER_BYTES, nonce.data(), key_.data()) == 0;
        break;
    case MediaCipher::Aes256Gcm:
        verified = crypto_aead_aes256gcm_decrypt_afternm(
                       sealed, nullptr, nullptr, sealed, sealedBytes, datagram.data(),
                       MEDIA_CLEAR_HEADER_BYTES, nonce.data(), aes_) == 0;
        break;
    }
    if (!verified) return std::nullopt;
    return datagram.subspan(MEDIA_CLEAR_HEADER_BYTES, datagram.size() - MEDIA_OVERHEAD_BYTES);
}

std::optional<uint64_t> MediaSealer::seal(std::span<uint8_t> datagram) noexcept {
    const uint64_t number = next_;
    if (!encodeClearHeader({streamId_, number}, datagram)) return std::nullopt;
    if (!key_.seal(number, datagram)) return std::nullopt;
    next_++;
    return number;
}

std::optional<OpenedDatagram> MediaOpener::open(std::span<uint8_t> datagram) noexcept {
    const std::optional<ClearHeader> header = decodeClearHeader(datagram);
    if (!header || header->streamId != streamId_) return std::nullopt;
    if (!window_.fresh(header->packetNumber)) return std::nullopt;
    const std::optional<std::span<uint8_t>> inner = key_.open(header->packetNumber, datagram);
    if (!inner) return std::nullopt;
    window_.accept(header->packetNumber);
    return OpenedDatagram{header->packetNumber, *inner};
}

} // namespace satellite::screen

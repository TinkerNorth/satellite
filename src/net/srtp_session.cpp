// SPDX-License-Identifier: LGPL-3.0-or-later
#include "net/srtp_session.h"

#include "core/bits.h"

#include <openssl/crypto.h>
#include <openssl/evp.h>

#include <algorithm>

namespace satellite::net {

namespace {

bool isGcm(SrtpProfile profile) noexcept {
    return profile == SrtpProfile::Aes128Gcm || profile == SrtpProfile::Aes256Gcm;
}

const EVP_CIPHER* dataCipher(SrtpProfile profile) noexcept {
    switch (profile) {
    case SrtpProfile::Aes128Gcm:
        return EVP_aes_128_gcm();
    case SrtpProfile::Aes256Gcm:
        return EVP_aes_256_gcm();
    case SrtpProfile::Aes128CmSha1_80:
        return EVP_aes_128_ctr();
    }
    return nullptr;
}

const EVP_CIPHER* kdfCipher(SrtpProfile profile) noexcept {
    return profile == SrtpProfile::Aes256Gcm ? EVP_aes_256_ctr() : EVP_aes_128_ctr();
}

bool expectedMasterSizes(SrtpProfile profile, size_t& keyLen, size_t& saltLen) noexcept {
    switch (profile) {
    case SrtpProfile::Aes128Gcm:
        keyLen = 16;
        saltLen = cast::SRTP_GCM_SALT_BYTES;
        return true;
    case SrtpProfile::Aes256Gcm:
        keyLen = 32;
        saltLen = cast::SRTP_GCM_SALT_BYTES;
        return true;
    case SrtpProfile::Aes128CmSha1_80:
        keyLen = 16;
        saltLen = cast::SRTP_CM_SALT_BYTES;
        return true;
    }
    return false;
}

bool deriveOneKey(EVP_CIPHER_CTX* ctx, const EVP_CIPHER* cipher, std::span<const uint8_t> masterKey,
                  std::span<const uint8_t> masterSalt, uint8_t label,
                  std::span<uint8_t> out) noexcept {
    const std::array<uint8_t, 16> iv = cast::buildSrtpKdfIv(masterSalt, label);
    if (EVP_EncryptInit_ex(ctx, cipher, nullptr, masterKey.data(), iv.data()) != 1) return false;
    std::array<uint8_t, 64> zeros{};
    size_t done = 0;
    while (done < out.size()) {
        const size_t chunk = std::min(zeros.size(), out.size() - done);
        int outLen = 0;
        if (EVP_EncryptUpdate(ctx, out.data() + done, &outLen, zeros.data(),
                              static_cast<int>(chunk)) != 1) {
            return false;
        }
        done += static_cast<size_t>(outLen);
    }
    int finalLen = 0;
    if (EVP_EncryptFinal_ex(ctx, out.data() + done, &finalLen) != 1) return false;
    return done + static_cast<size_t>(finalLen) == out.size();
}

} // namespace

bool srtpAesCmPrf(SrtpProfile profile, std::span<const uint8_t> masterKey,
                  std::span<const uint8_t> masterSalt, uint8_t label,
                  std::span<uint8_t> out) noexcept {
    size_t keyLen = 0;
    size_t saltLen = 0;
    if (!expectedMasterSizes(profile, keyLen, saltLen)) return false;
    if (masterKey.size() != keyLen || masterSalt.size() != saltLen) return false;
    const CipherCtxHandle ctx(EVP_CIPHER_CTX_new());
    if (!ctx) return false;
    return deriveOneKey(ctx.get(), kdfCipher(profile), masterKey, masterSalt, label, out);
}

namespace {

CipherCtxHandle initDataCtx(SrtpProfile profile, std::span<const uint8_t> key,
                            SrtpSession::Direction direction) noexcept {
    CipherCtxHandle ctx(EVP_CIPHER_CTX_new());
    if (!ctx) return nullptr;
    const EVP_CIPHER* cipher = dataCipher(profile);
    if (cipher == nullptr) return nullptr;
    const int enc = direction == SrtpSession::Direction::Protect ? 1 : 0;
    if (EVP_CipherInit_ex(ctx.get(), cipher, nullptr, nullptr, nullptr, enc) != 1) return nullptr;
    if (isGcm(profile)) {
        if (EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_SET_IVLEN,
                                static_cast<int>(cast::SRTP_GCM_IV_BYTES), nullptr) != 1) {
            return nullptr;
        }
    }
    if (EVP_CipherInit_ex(ctx.get(), nullptr, nullptr, key.data(), nullptr, enc) != 1) {
        return nullptr;
    }
    return ctx;
}

} // namespace

std::optional<SrtpDerivedKeys> deriveSrtpSessionKeys(SrtpProfile profile,
                                                     std::span<const uint8_t> masterKey,
                                                     std::span<const uint8_t> masterSalt) {
    size_t keyLen = 0;
    size_t saltLen = 0;
    if (!expectedMasterSizes(profile, keyLen, saltLen)) return std::nullopt;
    if (masterKey.size() != keyLen || masterSalt.size() != saltLen) return std::nullopt;

    const CipherCtxHandle ctx(EVP_CIPHER_CTX_new());
    if (!ctx) return std::nullopt;
    const EVP_CIPHER* cipher = kdfCipher(profile);

    SrtpDerivedKeys out;
    out.profile = profile;
    out.keyLen = keyLen;
    out.saltLen = saltLen;
    if (!deriveOneKey(ctx.get(), cipher, masterKey, masterSalt, cast::SRTP_LABEL_ENCR,
                      std::span(out.rtpKey).first(keyLen)) ||
        !deriveOneKey(ctx.get(), cipher, masterKey, masterSalt, cast::SRTP_LABEL_SALT,
                      std::span(out.rtpSalt).first(saltLen)) ||
        !deriveOneKey(ctx.get(), cipher, masterKey, masterSalt, cast::SRTCP_LABEL_ENCR,
                      std::span(out.rtcpKey).first(keyLen)) ||
        !deriveOneKey(ctx.get(), cipher, masterKey, masterSalt, cast::SRTCP_LABEL_SALT,
                      std::span(out.rtcpSalt).first(saltLen))) {
        return std::nullopt;
    }
    if (profile == SrtpProfile::Aes128CmSha1_80) {
        if (!deriveOneKey(ctx.get(), cipher, masterKey, masterSalt, cast::SRTP_LABEL_AUTH,
                          out.rtpAuthKey) ||
            !deriveOneKey(ctx.get(), cipher, masterKey, masterSalt, cast::SRTCP_LABEL_AUTH,
                          out.rtcpAuthKey)) {
            return std::nullopt;
        }
    }
    return out;
}

std::unique_ptr<SrtpSession> SrtpSession::create(SrtpProfile profile,
                                                 std::span<const uint8_t> masterKey,
                                                 std::span<const uint8_t> masterSalt,
                                                 Direction direction) {
    auto derived = deriveSrtpSessionKeys(profile, masterKey, masterSalt);
    if (!derived) return nullptr;
    auto session = fromDerivedKeys(*derived, direction);
    OPENSSL_cleanse(derived->rtpKey.data(), derived->rtpKey.size());
    OPENSSL_cleanse(derived->rtpSalt.data(), derived->rtpSalt.size());
    OPENSSL_cleanse(derived->rtpAuthKey.data(), derived->rtpAuthKey.size());
    OPENSSL_cleanse(derived->rtcpKey.data(), derived->rtcpKey.size());
    OPENSSL_cleanse(derived->rtcpSalt.data(), derived->rtcpSalt.size());
    OPENSSL_cleanse(derived->rtcpAuthKey.data(), derived->rtcpAuthKey.size());
    return session;
}

std::unique_ptr<SrtpSession> SrtpSession::fromDerivedKeys(const SrtpDerivedKeys& keys,
                                                          Direction direction) {
    size_t keyLen = 0;
    size_t saltLen = 0;
    if (!expectedMasterSizes(keys.profile, keyLen, saltLen)) return nullptr;
    if (keys.keyLen != keyLen || keys.saltLen != saltLen) return nullptr;

    CipherCtxHandle rtpCtx =
        initDataCtx(keys.profile, std::span(keys.rtpKey).first(keyLen), direction);
    CipherCtxHandle rtcpCtx =
        initDataCtx(keys.profile, std::span(keys.rtcpKey).first(keyLen), direction);
    if (!rtpCtx || !rtcpCtx) return nullptr;

    std::unique_ptr<SrtpSession> s(new SrtpSession());
    s->profile_ = keys.profile;
    s->direction_ = direction;
    s->rtpCtx_ = std::move(rtpCtx);
    s->rtcpCtx_ = std::move(rtcpCtx);
    s->saltLen_ = saltLen;
    std::copy_n(keys.rtpSalt.begin(), saltLen, s->rtpSalt_.begin());
    std::copy_n(keys.rtcpSalt.begin(), saltLen, s->rtcpSalt_.begin());
    if (keys.profile == SrtpProfile::Aes128CmSha1_80) {
        s->rtpAuth_ = cast::HmacSha1Key(keys.rtpAuthKey);
        s->rtcpAuth_ = cast::HmacSha1Key(keys.rtcpAuthKey);
    }
    return s;
}

SrtpSession::~SrtpSession() {
    OPENSSL_cleanse(rtpSalt_.data(), rtpSalt_.size());
    OPENSSL_cleanse(rtcpSalt_.data(), rtcpSalt_.size());
}

SrtpSession::SsrcState* SrtpSession::findSsrc(uint32_t ssrc) noexcept {
    for (SsrcState& slot : ssrcs_) {
        if (slot.active && slot.ssrc == ssrc) return &slot;
    }
    return nullptr;
}

bool SrtpSession::hasFreeSsrcSlot() const noexcept {
    return std::any_of(ssrcs_.begin(), ssrcs_.end(),
                       [](const SsrcState& slot) { return !slot.active; });
}

SrtpSession::SsrcState* SrtpSession::findOrCreateSsrc(uint32_t ssrc) noexcept {
    SsrcState* empty = nullptr;
    for (SsrcState& slot : ssrcs_) {
        if (slot.active && slot.ssrc == ssrc) return &slot;
        if (!slot.active && empty == nullptr) empty = &slot;
    }
    if (empty == nullptr) return nullptr;
    empty->ssrc = ssrc;
    empty->roc = 0;
    empty->highestSeq = 0;
    empty->active = true;
    empty->replay = {};
    empty->rtcpReplay = {};
    return empty;
}

size_t SrtpSession::protectRtp(std::span<uint8_t> buf, size_t plainLen, uint32_t* rocOut) noexcept {
    if (direction_ != Direction::Protect) return 0;
    if (plainLen > buf.size()) return 0;
    const size_t headerLen = cast::rtpHeaderLength(buf.first(plainLen));
    if (headerLen == 0) return 0;

    const uint16_t seq = bits::loadBe16(buf.data() + 2);
    const uint32_t ssrc = bits::loadBe32(buf.data() + 8);
    SsrcState* st = findOrCreateSsrc(ssrc);
    if (st == nullptr) return 0;

    uint32_t roc = st->roc;
    if (!st->replay.any()) {
        st->highestSeq = seq;
        st->replay.accept(seq);
    } else {
        const cast::EstimatedSrtpIndex est = cast::estimateSrtpIndex(seq, st->roc, st->highestSeq);
        // Prevent 48-bit index rollover back to 0 (RFC 7714 §13.1).
        if (est.roc == 0 && st->roc == UINT32_MAX) return 0;
        roc = est.roc;
        if (est.index > ((uint64_t{st->roc} << 16U) | st->highestSeq)) {
            st->roc = est.roc;
            st->highestSeq = seq;
        }
    }
    if (rocOut != nullptr) *rocOut = roc;
    return protectRtpWithRoc(buf, plainLen, roc);
}

size_t SrtpSession::protectRtpWithRoc(std::span<uint8_t> buf, size_t plainLen,
                                      uint32_t roc) noexcept {
    if (direction_ != Direction::Protect || plainLen > buf.size()) return 0;
    const size_t headerLen = cast::rtpHeaderLength(buf.first(plainLen));
    if (headerLen == 0) return 0;
    const size_t payloadLen = plainLen - headerLen;
    const uint16_t seq = bits::loadBe16(buf.data() + 2);
    const uint32_t ssrc = bits::loadBe32(buf.data() + 8);

    if (isGcm(profile_)) {
        if (buf.size() < plainLen + cast::SRTP_GCM_TAG_BYTES) return 0;
        const auto iv = cast::buildGcmSrtpIv(std::span<const uint8_t, cast::SRTP_GCM_SALT_BYTES>(
                                                 rtpSalt_.data(), cast::SRTP_GCM_SALT_BYTES),
                                             ssrc, roc, seq);
        if (EVP_EncryptInit_ex(rtpCtx_.get(), nullptr, nullptr, nullptr, iv.data()) != 1) return 0;
        int outLen = 0;
        if (EVP_EncryptUpdate(rtpCtx_.get(), nullptr, &outLen, buf.data(),
                              static_cast<int>(headerLen)) != 1) {
            return 0;
        }
        if (payloadLen > 0) {
            if (EVP_EncryptUpdate(rtpCtx_.get(), buf.data() + headerLen, &outLen,
                                  buf.data() + headerLen, static_cast<int>(payloadLen)) != 1) {
                return 0;
            }
        }
        int finalLen = 0;
        if (EVP_EncryptFinal_ex(rtpCtx_.get(), buf.data() + plainLen, &finalLen) != 1) return 0;
        if (EVP_CIPHER_CTX_ctrl(rtpCtx_.get(), EVP_CTRL_GCM_GET_TAG,
                                static_cast<int>(cast::SRTP_GCM_TAG_BYTES),
                                buf.data() + plainLen) != 1) {
            return 0;
        }
        return plainLen + cast::SRTP_GCM_TAG_BYTES;
    }

    // AES_128_CM_HMAC_SHA1_80 (RFC 3711).
    if (buf.size() < plainLen + cast::SRTP_CM_TAG_BYTES) return 0;
    const auto iv = cast::buildCmSrtpIv(std::span<const uint8_t, cast::SRTP_CM_SALT_BYTES>(
                                            rtpSalt_.data(), cast::SRTP_CM_SALT_BYTES),
                                        ssrc, roc, seq);
    if (EVP_EncryptInit_ex(rtpCtx_.get(), nullptr, nullptr, nullptr, iv.data()) != 1) return 0;
    if (payloadLen > 0) {
        int outLen = 0;
        if (EVP_EncryptUpdate(rtpCtx_.get(), buf.data() + headerLen, &outLen,
                              buf.data() + headerLen, static_cast<int>(payloadLen)) != 1) {
            return 0;
        }
        int finalLen = 0;
        if (EVP_EncryptFinal_ex(rtpCtx_.get(), buf.data() + headerLen + outLen, &finalLen) != 1) {
            return 0;
        }
    }
    std::array<uint8_t, 4> rocBytes{};
    bits::storeBe32(rocBytes.data(), roc);
    const std::array<uint8_t, cast::SHA1_DIGEST_BYTES> mac =
        rtpAuth_.mac(buf.first(plainLen), rocBytes);
    std::copy_n(mac.begin(), cast::SRTP_CM_TAG_BYTES,
                buf.begin() + static_cast<std::ptrdiff_t>(plainLen));
    return plainLen + cast::SRTP_CM_TAG_BYTES;
}

size_t SrtpSession::unprotectRtp(std::span<uint8_t> buf, size_t packetLen) noexcept {
    if (direction_ != Direction::Unprotect || packetLen > buf.size()) return 0;
    const size_t tagBytes = isGcm(profile_) ? cast::SRTP_GCM_TAG_BYTES : cast::SRTP_CM_TAG_BYTES;
    if (packetLen < 12 + tagBytes) return 0;
    const size_t plainLen = packetLen - tagBytes;
    const size_t headerLen = cast::rtpHeaderLength(buf.first(plainLen));
    if (headerLen == 0) return 0;
    const size_t payloadLen = plainLen - headerLen;

    const uint16_t seq = bits::loadBe16(buf.data() + 2);
    const uint32_t ssrc = bits::loadBe32(buf.data() + 8);
    SsrcState* st = findSsrc(ssrc);
    if (st == nullptr && !hasFreeSsrcSlot()) return 0;

    const cast::EstimatedSrtpIndex est = (st != nullptr && st->replay.any())
                                             ? cast::estimateSrtpIndex(seq, st->roc, st->highestSeq)
                                             : cast::EstimatedSrtpIndex{0, seq};
    if (st != nullptr && !st->replay.fresh(est.index)) return 0;

    if (isGcm(profile_)) {
        const auto iv = cast::buildGcmSrtpIv(std::span<const uint8_t, cast::SRTP_GCM_SALT_BYTES>(
                                                 rtpSalt_.data(), cast::SRTP_GCM_SALT_BYTES),
                                             ssrc, est.roc, seq);
        if (EVP_DecryptInit_ex(rtpCtx_.get(), nullptr, nullptr, nullptr, iv.data()) != 1) return 0;
        if (EVP_CIPHER_CTX_ctrl(rtpCtx_.get(), EVP_CTRL_GCM_SET_TAG,
                                static_cast<int>(cast::SRTP_GCM_TAG_BYTES),
                                buf.data() + plainLen) != 1) {
            return 0;
        }
        int outLen = 0;
        if (EVP_DecryptUpdate(rtpCtx_.get(), nullptr, &outLen, buf.data(),
                              static_cast<int>(headerLen)) != 1) {
            return 0;
        }
        if (payloadLen > 0) {
            if (EVP_DecryptUpdate(rtpCtx_.get(), buf.data() + headerLen, &outLen,
                                  buf.data() + headerLen, static_cast<int>(payloadLen)) != 1) {
                return 0;
            }
        }
        int finalLen = 0;
        if (EVP_DecryptFinal_ex(rtpCtx_.get(), buf.data() + plainLen, &finalLen) != 1) return 0;
    } else {
        std::array<uint8_t, 4> rocBytes{};
        bits::storeBe32(rocBytes.data(), est.roc);
        const std::array<uint8_t, cast::SHA1_DIGEST_BYTES> mac =
            rtpAuth_.mac(buf.first(plainLen), rocBytes);
        if (!cast::constantTimeEqual(std::span(mac).first(cast::SRTP_CM_TAG_BYTES),
                                     buf.subspan(plainLen, cast::SRTP_CM_TAG_BYTES))) {
            return 0;
        }
        const auto iv = cast::buildCmSrtpIv(std::span<const uint8_t, cast::SRTP_CM_SALT_BYTES>(
                                                rtpSalt_.data(), cast::SRTP_CM_SALT_BYTES),
                                            ssrc, est.roc, seq);
        if (EVP_DecryptInit_ex(rtpCtx_.get(), nullptr, nullptr, nullptr, iv.data()) != 1) return 0;
        if (payloadLen > 0) {
            int outLen = 0;
            if (EVP_DecryptUpdate(rtpCtx_.get(), buf.data() + headerLen, &outLen,
                                  buf.data() + headerLen, static_cast<int>(payloadLen)) != 1) {
                return 0;
            }
            int finalLen = 0;
            if (EVP_DecryptFinal_ex(rtpCtx_.get(), buf.data() + headerLen + outLen, &finalLen) !=
                1) {
                return 0;
            }
        }
    }

    if (st == nullptr) {
        st = findOrCreateSsrc(ssrc);
        if (st == nullptr) return 0;
    }
    if (!st->replay.any() || est.index > ((uint64_t{st->roc} << 16U) | st->highestSeq)) {
        st->roc = est.roc;
        st->highestSeq = seq;
    }
    st->replay.accept(est.index);
    return plainLen;
}

size_t SrtpSession::protectRtcp(std::span<uint8_t> buf, size_t plainLen) noexcept {
    if (direction_ != Direction::Protect) return 0;
    if (txRtcpIndex_ >= cast::SRTCP_INDEX_MASK) return 0; // refuse 31-bit IV wrap
    const size_t n = protectRtcpWithIndex(buf, plainLen, txRtcpIndex_, true);
    if (n > 0) txRtcpIndex_++;
    return n;
}

size_t SrtpSession::protectRtcpWithIndex(std::span<uint8_t> buf, size_t plainLen, uint32_t index31,
                                         bool encrypt) noexcept {
    if (direction_ != Direction::Protect || plainLen > buf.size()) return 0;
    if (plainLen < cast::SRTCP_HEADER_BYTES) return 0;
    const uint32_t ssrc = bits::loadBe32(buf.data() + 4);
    const uint32_t esrtcp =
        (encrypt ? cast::SRTCP_ENCRYPT_BIT : 0U) | (index31 & cast::SRTCP_INDEX_MASK);
    std::array<uint8_t, 4> esrtcpBytes{};
    bits::storeBe32(esrtcpBytes.data(), esrtcp);

    if (isGcm(profile_)) {
        const size_t total = plainLen + cast::SRTP_GCM_TAG_BYTES + cast::SRTCP_INDEX_BYTES;
        if (buf.size() < total) return 0;
        const auto iv = cast::buildGcmSrtcpIv(std::span<const uint8_t, cast::SRTP_GCM_SALT_BYTES>(
                                                  rtcpSalt_.data(), cast::SRTP_GCM_SALT_BYTES),
                                              ssrc, index31);
        if (EVP_EncryptInit_ex(rtcpCtx_.get(), nullptr, nullptr, nullptr, iv.data()) != 1) return 0;
        int outLen = 0;
        if (encrypt) {
            // RFC 7714 §9.2: AAD = header(8) || esrtcp(4), plaintext = body.
            if (EVP_EncryptUpdate(rtcpCtx_.get(), nullptr, &outLen, buf.data(),
                                  static_cast<int>(cast::SRTCP_HEADER_BYTES)) != 1 ||
                EVP_EncryptUpdate(rtcpCtx_.get(), nullptr, &outLen, esrtcpBytes.data(),
                                  static_cast<int>(esrtcpBytes.size())) != 1) {
                return 0;
            }
            const size_t bodyLen = plainLen - cast::SRTCP_HEADER_BYTES;
            if (bodyLen > 0) {
                if (EVP_EncryptUpdate(rtcpCtx_.get(), buf.data() + cast::SRTCP_HEADER_BYTES,
                                      &outLen, buf.data() + cast::SRTCP_HEADER_BYTES,
                                      static_cast<int>(bodyLen)) != 1) {
                    return 0;
                }
            }
        } else {
            // RFC 7714 §9.3: AAD = entire RTCP packet || esrtcp(4), plaintext = empty.
            if (EVP_EncryptUpdate(rtcpCtx_.get(), nullptr, &outLen, buf.data(),
                                  static_cast<int>(plainLen)) != 1 ||
                EVP_EncryptUpdate(rtcpCtx_.get(), nullptr, &outLen, esrtcpBytes.data(),
                                  static_cast<int>(esrtcpBytes.size())) != 1) {
                return 0;
            }
        }
        int finalLen = 0;
        if (EVP_EncryptFinal_ex(rtcpCtx_.get(), buf.data() + plainLen, &finalLen) != 1) return 0;
        if (EVP_CIPHER_CTX_ctrl(rtcpCtx_.get(), EVP_CTRL_GCM_GET_TAG,
                                static_cast<int>(cast::SRTP_GCM_TAG_BYTES),
                                buf.data() + plainLen) != 1) {
            return 0;
        }
        std::copy(esrtcpBytes.begin(), esrtcpBytes.end(),
                  buf.begin() + static_cast<std::ptrdiff_t>(plainLen + cast::SRTP_GCM_TAG_BYTES));
        return total;
    }

    // AES_128_CM_HMAC_SHA1_80 (RFC 3711 §3.4): [header(8)][body][esrtcp(4)][tag(10)].
    const size_t total = plainLen + cast::SRTCP_INDEX_BYTES + cast::SRTP_CM_TAG_BYTES;
    if (buf.size() < total) return 0;
    if (encrypt) {
        const auto iv = cast::buildCmSrtcpIv(std::span<const uint8_t, cast::SRTP_CM_SALT_BYTES>(
                                                 rtcpSalt_.data(), cast::SRTP_CM_SALT_BYTES),
                                             ssrc, index31);
        if (EVP_EncryptInit_ex(rtcpCtx_.get(), nullptr, nullptr, nullptr, iv.data()) != 1) return 0;
        const size_t bodyLen = plainLen - cast::SRTCP_HEADER_BYTES;
        if (bodyLen > 0) {
            int outLen = 0;
            if (EVP_EncryptUpdate(rtcpCtx_.get(), buf.data() + cast::SRTCP_HEADER_BYTES, &outLen,
                                  buf.data() + cast::SRTCP_HEADER_BYTES,
                                  static_cast<int>(bodyLen)) != 1) {
                return 0;
            }
            int finalLen = 0;
            if (EVP_EncryptFinal_ex(rtcpCtx_.get(), buf.data() + cast::SRTCP_HEADER_BYTES + outLen,
                                    &finalLen) != 1) {
                return 0;
            }
        }
    }
    std::copy(esrtcpBytes.begin(), esrtcpBytes.end(),
              buf.begin() + static_cast<std::ptrdiff_t>(plainLen));
    const std::array<uint8_t, cast::SHA1_DIGEST_BYTES> mac =
        rtcpAuth_.mac(buf.first(plainLen + cast::SRTCP_INDEX_BYTES));
    std::copy_n(mac.begin(), cast::SRTP_CM_TAG_BYTES,
                buf.begin() + static_cast<std::ptrdiff_t>(plainLen + cast::SRTCP_INDEX_BYTES));
    return total;
}

size_t SrtpSession::unprotectRtcp(std::span<uint8_t> buf, size_t packetLen) noexcept {
    if (direction_ != Direction::Unprotect || packetLen > buf.size()) return 0;

    if (isGcm(profile_)) {
        const size_t overhead = cast::SRTP_GCM_TAG_BYTES + cast::SRTCP_INDEX_BYTES;
        if (packetLen < cast::SRTCP_HEADER_BYTES + overhead) return 0;
        const size_t plainLen = packetLen - overhead;
        const uint32_t ssrc = bits::loadBe32(buf.data() + 4);
        const std::span<const uint8_t> esrtcpSpan =
            buf.subspan(packetLen - cast::SRTCP_INDEX_BYTES, cast::SRTCP_INDEX_BYTES);
        const uint32_t esrtcp = bits::loadBe32(esrtcpSpan.data());
        const bool encrypted = bits::anySet(esrtcp, cast::SRTCP_ENCRYPT_BIT);
        const uint32_t index31 = esrtcp & cast::SRTCP_INDEX_MASK;

        SsrcState* st = findSsrc(ssrc);
        if (st == nullptr && !hasFreeSsrcSlot()) return 0;
        if (st != nullptr && !st->rtcpReplay.fresh(index31)) return 0;

        const auto iv = cast::buildGcmSrtcpIv(std::span<const uint8_t, cast::SRTP_GCM_SALT_BYTES>(
                                                  rtcpSalt_.data(), cast::SRTP_GCM_SALT_BYTES),
                                              ssrc, index31);
        if (EVP_DecryptInit_ex(rtcpCtx_.get(), nullptr, nullptr, nullptr, iv.data()) != 1) return 0;
        if (EVP_CIPHER_CTX_ctrl(rtcpCtx_.get(), EVP_CTRL_GCM_SET_TAG,
                                static_cast<int>(cast::SRTP_GCM_TAG_BYTES),
                                buf.data() + plainLen) != 1) {
            return 0;
        }
        int outLen = 0;
        if (encrypted) {
            if (EVP_DecryptUpdate(rtcpCtx_.get(), nullptr, &outLen, buf.data(),
                                  static_cast<int>(cast::SRTCP_HEADER_BYTES)) != 1 ||
                EVP_DecryptUpdate(rtcpCtx_.get(), nullptr, &outLen, esrtcpSpan.data(),
                                  static_cast<int>(esrtcpSpan.size())) != 1) {
                return 0;
            }
            const size_t bodyLen = plainLen - cast::SRTCP_HEADER_BYTES;
            if (bodyLen > 0) {
                if (EVP_DecryptUpdate(rtcpCtx_.get(), buf.data() + cast::SRTCP_HEADER_BYTES,
                                      &outLen, buf.data() + cast::SRTCP_HEADER_BYTES,
                                      static_cast<int>(bodyLen)) != 1) {
                    return 0;
                }
            }
        } else {
            if (EVP_DecryptUpdate(rtcpCtx_.get(), nullptr, &outLen, buf.data(),
                                  static_cast<int>(plainLen)) != 1 ||
                EVP_DecryptUpdate(rtcpCtx_.get(), nullptr, &outLen, esrtcpSpan.data(),
                                  static_cast<int>(esrtcpSpan.size())) != 1) {
                return 0;
            }
        }
        int finalLen = 0;
        if (EVP_DecryptFinal_ex(rtcpCtx_.get(), buf.data() + plainLen, &finalLen) != 1) return 0;
        if (st == nullptr) {
            st = findOrCreateSsrc(ssrc);
            if (st == nullptr) return 0;
        }
        st->rtcpReplay.accept(index31);
        return plainLen;
    }

    // AES_128_CM_HMAC_SHA1_80: [header(8)][body][esrtcp(4)][tag(10)].
    const size_t overhead = cast::SRTCP_INDEX_BYTES + cast::SRTP_CM_TAG_BYTES;
    if (packetLen < cast::SRTCP_HEADER_BYTES + overhead) return 0;
    const size_t authEnd = packetLen - cast::SRTP_CM_TAG_BYTES;
    const size_t plainLen = authEnd - cast::SRTCP_INDEX_BYTES;
    const uint32_t ssrc = bits::loadBe32(buf.data() + 4);
    const uint32_t esrtcp = bits::loadBe32(buf.data() + plainLen);
    const bool encrypted = bits::anySet(esrtcp, cast::SRTCP_ENCRYPT_BIT);
    const uint32_t index31 = esrtcp & cast::SRTCP_INDEX_MASK;

    SsrcState* st = findSsrc(ssrc);
    if (st == nullptr && !hasFreeSsrcSlot()) return 0;
    if (st != nullptr && !st->rtcpReplay.fresh(index31)) return 0;

    const std::array<uint8_t, cast::SHA1_DIGEST_BYTES> mac = rtcpAuth_.mac(buf.first(authEnd));
    if (!cast::constantTimeEqual(std::span(mac).first(cast::SRTP_CM_TAG_BYTES),
                                 buf.subspan(authEnd, cast::SRTP_CM_TAG_BYTES))) {
        return 0;
    }

    if (encrypted) {
        const auto iv = cast::buildCmSrtcpIv(std::span<const uint8_t, cast::SRTP_CM_SALT_BYTES>(
                                                 rtcpSalt_.data(), cast::SRTP_CM_SALT_BYTES),
                                             ssrc, index31);
        if (EVP_DecryptInit_ex(rtcpCtx_.get(), nullptr, nullptr, nullptr, iv.data()) != 1) return 0;
        const size_t bodyLen = plainLen - cast::SRTCP_HEADER_BYTES;
        if (bodyLen > 0) {
            int outLen = 0;
            if (EVP_DecryptUpdate(rtcpCtx_.get(), buf.data() + cast::SRTCP_HEADER_BYTES, &outLen,
                                  buf.data() + cast::SRTCP_HEADER_BYTES,
                                  static_cast<int>(bodyLen)) != 1) {
                return 0;
            }
            int finalLen = 0;
            if (EVP_DecryptFinal_ex(rtcpCtx_.get(), buf.data() + cast::SRTCP_HEADER_BYTES + outLen,
                                    &finalLen) != 1) {
                return 0;
            }
        }
    }
    if (st == nullptr) {
        st = findOrCreateSsrc(ssrc);
        if (st == nullptr) return 0;
    }
    st->rtcpReplay.accept(index31);
    return plainLen;
}

} // namespace satellite::net

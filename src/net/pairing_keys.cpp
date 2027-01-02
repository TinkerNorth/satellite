// SPDX-License-Identifier: LGPL-3.0-or-later
#include "pairing_keys.h"

#include "crypto.h"

#include <sodium.h>

PairingKeyOutcome resolvePairingSharedKey(const std::string& clientPkHex,
                                          const uint8_t serverPk[32], const uint8_t serverSk[32],
                                          satellite::SecretText& outSharedKeyHex) {
    outSharedKeyHex.clear();

    if (!clientPkHex.empty()) {
        uint8_t clientPk[32];
        satellite::SecretArray<32> sharedKey;
        if (!hexDecode(clientPkHex, clientPk, 32) ||
            !computeSharedKey(sharedKey.data(), clientPk, serverSk, serverPk)) {
            return PairingKeyOutcome::InvalidClientKey;
        }
        outSharedKeyHex = satellite::hexEncodeSecret(sharedKey.data(), sharedKey.size());
        return PairingKeyOutcome::Derived;
    }

    satellite::SecretArray<32> randomKey;
    randombytes_buf(randomKey.data(), randomKey.size());
    outSharedKeyHex = satellite::hexEncodeSecret(randomKey.data(), randomKey.size());
    return PairingKeyOutcome::Random;
}

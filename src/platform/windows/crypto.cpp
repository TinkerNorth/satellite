// SPDX-License-Identifier: LGPL-3.0-or-later

// Windows-specific keystore surface: DPAPI-backed dpapi* and libsodium sha256hex.
#include "crypto.h"
#include "net/base64_util.h"
#include "net/sha256_util.h"

std::string sha256hex(const std::string& input) { return satellite::net::sha256Hex(input); }

std::string dpapiEncrypt(const std::string& plaintext) {
    DATA_BLOB in, out;
    in.pbData = reinterpret_cast<BYTE*>(const_cast<char*>(plaintext.data()));
    in.cbData = (DWORD)plaintext.size();
    if (CryptProtectData(&in, nullptr, nullptr, nullptr, nullptr, 0, &out) == FALSE) return "";
    std::vector<BYTE> blob(out.pbData, out.pbData + out.cbData);
    LocalFree(out.pbData);
    return satellite::base64Encode(blob);
}

std::string dpapiDecrypt(const std::string& encoded) {
    auto blob = satellite::base64Decode(encoded);
    DATA_BLOB in, out;
    in.pbData = blob.data();
    in.cbData = (DWORD)blob.size();
    if (CryptUnprotectData(&in, nullptr, nullptr, nullptr, nullptr, 0, &out) == FALSE) return "";
    std::string result(reinterpret_cast<char*>(out.pbData), out.cbData);
    SecureZeroMemory(out.pbData, out.cbData);
    LocalFree(out.pbData);
    return result;
}

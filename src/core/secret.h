// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure-core self-wiping secret value types (Gate-1 pure: stdlib only, zero OS
// or crypto library headers, safe under ASan/UBSan/TSan).
//
// Invariants:
//   * SecretArray<N>, SecretBytes, and SecretText wipe their memory via volatile
//     writes + atomic_signal_fence on destruction, clear(), overwrite, shrink,
//     and reallocation (the old buffer is wiped BEFORE delete[]).
//   * Moving SecretArray<N> zeroes the moved-from source in place; moving
//     SecretBytes / SecretText transfers pointer ownership with zero SSO bytes
//     left behind in the moved-from object.
//   * Equality compares in constant time over the secret bytes.
#pragma once

#include "core/hex.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <limits>
#include <ostream>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace satellite {

inline bool ptrInRange(const void* ptr, const void* begin, const void* end) noexcept {
    if (ptr == nullptr || begin == nullptr || end == nullptr) return false;
    const std::less_equal<const void*> le;
    const std::less<const void*> lt;
    return le(begin, ptr) && lt(ptr, end);
}

inline void secureWipe(void* ptr, size_t len) noexcept {
    if (ptr == nullptr || len == 0U) return;
    auto* p = static_cast<volatile unsigned char*>(ptr);
    for (size_t i = 0U; i < len; ++i) { p[i] = 0U; }
    std::atomic_signal_fence(std::memory_order_seq_cst);
}

inline bool constantTimeEqual(std::span<const uint8_t> a, std::span<const uint8_t> b) noexcept {
    if (a.size() != b.size()) return false;
    volatile unsigned int diff = 0U;
    for (size_t i = 0U; i < a.size(); ++i) {
        diff = diff | (static_cast<unsigned int>(a[i]) ^ static_cast<unsigned int>(b[i]));
    }
    std::atomic_signal_fence(std::memory_order_seq_cst);
    return diff == 0U;
}

inline bool constantTimeEqual(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    volatile unsigned int diff = 0U;
    for (size_t i = 0U; i < a.size(); ++i) {
        const auto ba = static_cast<unsigned int>(static_cast<unsigned char>(a[i]));
        const auto bb = static_cast<unsigned int>(static_cast<unsigned char>(b[i]));
        diff = diff | (ba ^ bb);
    }
    std::atomic_signal_fence(std::memory_order_seq_cst);
    return diff == 0U;
}

// Fixed-size secret byte array. Wipes on destruction, wipe(), and move-from.
template <size_t N> class SecretArray {
  public:
    SecretArray() noexcept = default;

    explicit SecretArray(const std::array<uint8_t, N>& src) noexcept : bytes_(src) {}

    explicit SecretArray(std::span<const uint8_t, N> src) noexcept {
        if constexpr (N > 0U) { std::memcpy(bytes_.data(), src.data(), N); }
    }

    SecretArray(const SecretArray& other) noexcept : bytes_(other.bytes_) {}

    SecretArray& operator=(const SecretArray& other) noexcept {
        if (this != &other) {
            if constexpr (N > 0U) { std::memcpy(bytes_.data(), other.bytes_.data(), N); }
        }
        return *this;
    }

    SecretArray(SecretArray&& other) noexcept : bytes_(other.bytes_) { other.wipe(); }

    SecretArray& operator=(SecretArray&& other) noexcept {
        if (this != &other) {
            if constexpr (N > 0U) { std::memcpy(bytes_.data(), other.bytes_.data(), N); }
            other.wipe();
        }
        return *this;
    }

    SecretArray& operator=(const std::array<uint8_t, N>& src) noexcept {
        if constexpr (N > 0U) { std::memcpy(bytes_.data(), src.data(), N); }
        return *this;
    }

    ~SecretArray() noexcept { wipe(); }

    void wipe() noexcept { secureWipe(bytes_.data(), N); }

    uint8_t* data() noexcept { return bytes_.data(); }
    const uint8_t* data() const noexcept { return bytes_.data(); }
    static constexpr size_t size() noexcept { return N; }
    static constexpr bool empty() noexcept { return N == 0U; }

    auto begin() noexcept { return bytes_.begin(); }
    auto end() noexcept { return bytes_.end(); }
    auto begin() const noexcept { return bytes_.begin(); }
    auto end() const noexcept { return bytes_.end(); }

    uint8_t& operator[](size_t i) noexcept { return bytes_[i]; }
    const uint8_t& operator[](size_t i) const noexcept { return bytes_[i]; }

    std::span<uint8_t, N> span() noexcept { return bytes_; }
    std::span<const uint8_t, N> span() const noexcept { return bytes_; }
    operator std::span<const uint8_t>() const noexcept { return bytes_; }
    operator std::span<const uint8_t, N>() const noexcept { return bytes_; }
    operator std::span<uint8_t>() noexcept { return bytes_; }
    const std::array<uint8_t, N>& raw() const noexcept { return bytes_; }

    bool operator==(const SecretArray& other) const noexcept {
        return constantTimeEqual(span(), other.span());
    }
    bool operator==(const std::array<uint8_t, N>& other) const noexcept {
        return constantTimeEqual(span(), std::span<const uint8_t>(other));
    }

  private:
    std::array<uint8_t, N> bytes_{};
};

// Dynamic secret byte buffer. Wipes old buffer before freeing on reallocation,
// shrink, overwrite, clear, and destruction. Never leaks bytes on move.
class SecretBytes {
  public:
    SecretBytes() noexcept = default;

    explicit SecretBytes(size_t n) { resize(n); }

    explicit SecretBytes(std::span<const uint8_t> src) { append(src); }

    SecretBytes(const SecretBytes& other) {
        if (other.size_ > 0U) { append(other.span()); }
    }

    SecretBytes& operator=(const SecretBytes& other) {
        if (this != &other) { assign(other.span()); }
        return *this;
    }

    SecretBytes(SecretBytes&& other) noexcept
        : data_(std::exchange(other.data_, nullptr)), size_(std::exchange(other.size_, 0U)),
          cap_(std::exchange(other.cap_, 0U)) {}

    SecretBytes& operator=(SecretBytes&& other) noexcept {
        if (this != &other) {
            clear();
            data_ = std::exchange(other.data_, nullptr);
            size_ = std::exchange(other.size_, 0U);
            cap_ = std::exchange(other.cap_, 0U);
        }
        return *this;
    }

    ~SecretBytes() noexcept { clear(); }

    static SecretBytes takeAndWipe(std::vector<uint8_t>& src) {
        SecretBytes out;
        if (!src.empty()) {
            out.append(std::span<const uint8_t>(src.data(), src.size()));
            secureWipe(src.data(), src.size());
        }
        src.clear();
        return out;
    }

    void clear() noexcept {
        if (data_ != nullptr) {
            secureWipe(data_, cap_);
            delete[] data_;
            data_ = nullptr;
        }
        size_ = 0U;
        cap_ = 0U;
    }

    static constexpr size_t maxSize() noexcept { return std::numeric_limits<size_t>::max(); }

    void reserve(size_t newCap) {
        if (newCap == 0U || (newCap <= cap_ && data_ != nullptr)) return;
        const size_t doubled = cap_ > maxSize() / 2U ? maxSize() : cap_ * 2U;
        const size_t allocCap = std::max(newCap, cap_ > 0U ? doubled : size_t{32U});
        auto* fresh = new uint8_t[allocCap];
        const size_t copyLen = std::min(size_, allocCap);
        if (copyLen > 0U && data_ != nullptr) { std::memcpy(fresh, data_, copyLen); }
        if (data_ != nullptr) {
            secureWipe(data_, cap_);
            delete[] data_;
        }
        data_ = fresh;
        cap_ = allocCap;
    }

    void resize(size_t newSize) {
        if (newSize == 0U) {
            clear();
            return;
        }
        if (data_ == nullptr || newSize > cap_) { reserve(newSize); }
        if (data_ == nullptr) return;
        if (newSize < size_) {
            secureWipe(data_ + newSize, size_ - newSize);
        } else if (newSize > size_) {
            std::memset(data_ + size_, 0, newSize - size_);
        }
        size_ = newSize;
    }

    void assign(std::span<const uint8_t> src) {
        if (src.empty() || src.data() == nullptr) {
            clear();
            return;
        }
        if (data_ == nullptr || src.size() > cap_) {
            auto* fresh = new uint8_t[src.size()];
            std::memcpy(fresh, src.data(), src.size());
            if (data_ != nullptr) {
                secureWipe(data_, cap_);
                delete[] data_;
            }
            data_ = fresh;
            cap_ = src.size();
            size_ = src.size();
            return;
        }
        std::memmove(data_, src.data(), src.size());
        if (src.size() < size_) { secureWipe(data_ + src.size(), size_ - src.size()); }
        size_ = src.size();
    }

    void append(std::span<const uint8_t> src) {
        if (src.empty() || src.data() == nullptr) return;
        if (src.size() > maxSize() - size_) { throw std::length_error("SecretBytes overflow"); }
        const size_t addLen = src.size();
        const size_t newSize = size_ + addLen;
        const bool aliased = data_ != nullptr && ptrInRange(src.data(), data_, data_ + cap_);
        const size_t aliasOffset = aliased ? static_cast<size_t>(src.data() - data_) : 0U;
        if (data_ == nullptr || newSize > cap_) { reserve(newSize); }
        if (data_ == nullptr) return;
        const uint8_t* srcPtr = aliased ? (data_ + aliasOffset) : src.data();
        std::memmove(data_ + size_, srcPtr, addLen);
        size_ = newSize;
    }

    void append(std::string_view src) {
        if (src.empty() || src.data() == nullptr) return;
        append(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(src.data()), src.size()));
    }

    void push_back(uint8_t b) {
        if (size_ == maxSize()) { throw std::length_error("SecretBytes overflow"); }
        if (data_ == nullptr || size_ + 1U > cap_) { reserve(size_ + 1U); }
        if (data_ == nullptr) return;
        data_[size_++] = b;
    }

    bool empty() const noexcept { return size_ == 0U; }
    size_t size() const noexcept { return size_; }
    size_t capacity() const noexcept { return cap_; }
    uint8_t* data() noexcept { return data_; }
    const uint8_t* data() const noexcept { return data_; }
    uint8_t* begin() noexcept { return data_; }
    uint8_t* end() noexcept { return data_ != nullptr ? data_ + size_ : nullptr; }
    const uint8_t* begin() const noexcept { return data_; }
    const uint8_t* end() const noexcept { return data_ != nullptr ? data_ + size_ : nullptr; }

    std::span<uint8_t> span() noexcept { return {data_, size_}; }
    std::span<const uint8_t> span() const noexcept { return {data_, size_}; }
    operator std::span<const uint8_t>() const noexcept { return {data_, size_}; }

    bool operator==(const SecretBytes& other) const noexcept {
        return constantTimeEqual(span(), other.span());
    }

  private:
    uint8_t* data_ = nullptr;
    size_t size_ = 0U;
    size_t cap_ = 0U;
};

// Self-wiping text string (PINs, OTP passphrases, pairing keys, PEM keys).
// Always heap-allocated when non-empty (no SSO), NUL-terminated for C APIs,
// wipes on clear/overwrite/shrink/reallocation/destruction, and transfers
// ownership on move with zero bytes left in the moved-from source.
class SecretText {
  public:
    SecretText() noexcept = default;

    SecretText(std::string_view sv) { assign(sv); }

    SecretText(const char* s) {
        if (s != nullptr) { assign(std::string_view(s)); }
    }

    SecretText(const char* s, size_t n) {
        if (s != nullptr && n > 0U) { assign(std::string_view(s, n)); }
    }

    SecretText(const std::string& s) { assign(std::string_view(s)); }

    SecretText(const SecretText& other) {
        if (other.size_ > 0U) { assign(other.view()); }
    }

    SecretText& operator=(const SecretText& other) {
        if (this != &other) { assign(other.view()); }
        return *this;
    }

    SecretText(SecretText&& other) noexcept
        : data_(std::exchange(other.data_, nullptr)), size_(std::exchange(other.size_, 0U)),
          cap_(std::exchange(other.cap_, 0U)) {}

    SecretText& operator=(SecretText&& other) noexcept {
        if (this != &other) {
            clear();
            data_ = std::exchange(other.data_, nullptr);
            size_ = std::exchange(other.size_, 0U);
            cap_ = std::exchange(other.cap_, 0U);
        }
        return *this;
    }

    SecretText& operator=(std::string_view sv) {
        assign(sv);
        return *this;
    }

    SecretText& operator=(const char* s) {
        assign(s != nullptr ? std::string_view(s) : std::string_view{});
        return *this;
    }

    SecretText& operator=(const std::string& s) {
        assign(std::string_view(s));
        return *this;
    }

    ~SecretText() noexcept { clear(); }

    // Transfers secret bytes from a raw std::string and immediately wipes it.
    static SecretText takeAndWipe(std::string& src) {
        SecretText out{std::string_view(src)};
        if (!src.empty()) { secureWipe(src.data(), src.size()); }
        src.clear();
        return out;
    }

    void clear() noexcept {
        if (data_ != nullptr) {
            secureWipe(data_, cap_ + 1U);
            delete[] data_;
            data_ = nullptr;
        }
        size_ = 0U;
        cap_ = 0U;
    }

    static constexpr size_t maxSize() noexcept { return std::numeric_limits<size_t>::max() - 1U; }

    void reserve(size_t newCap) {
        if (newCap == 0U || (newCap <= cap_ && data_ != nullptr)) return;
        if (newCap > maxSize()) { throw std::length_error("SecretText overflow"); }
        const size_t doubled = cap_ > maxSize() / 2U ? maxSize() : cap_ * 2U;
        const size_t allocCap = std::max(newCap, cap_ > 0U ? doubled : size_t{32U});
        auto* fresh = new char[allocCap + 1U];
        const size_t copyLen = std::min(size_, allocCap);
        if (copyLen > 0U && data_ != nullptr) { std::memcpy(fresh, data_, copyLen); }
        fresh[copyLen] = '\0';
        if (data_ != nullptr) {
            secureWipe(data_, cap_ + 1U);
            delete[] data_;
        }
        data_ = fresh;
        cap_ = allocCap;
    }

    void assign(std::string_view sv) {
        if (sv.empty() || sv.data() == nullptr) {
            clear();
            return;
        }
        if (sv.size() > maxSize()) { throw std::length_error("SecretText overflow"); }
        if (data_ == nullptr || sv.size() > cap_) {
            auto* fresh = new char[sv.size() + 1U];
            std::memcpy(fresh, sv.data(), sv.size());
            fresh[sv.size()] = '\0';
            if (data_ != nullptr) {
                secureWipe(data_, cap_ + 1U);
                delete[] data_;
            }
            data_ = fresh;
            cap_ = sv.size();
            size_ = sv.size();
            return;
        }
        std::memmove(data_, sv.data(), sv.size());
        if (sv.size() < size_) { secureWipe(data_ + sv.size(), size_ - sv.size()); }
        data_[sv.size()] = '\0';
        size_ = sv.size();
    }

    void append(std::string_view sv) {
        if (sv.empty() || sv.data() == nullptr) return;
        if (sv.size() > maxSize() - size_) { throw std::length_error("SecretText overflow"); }
        const size_t addLen = sv.size();
        const size_t newSize = size_ + addLen;
        const bool aliased = data_ != nullptr && ptrInRange(sv.data(), data_, data_ + cap_ + 1U);
        const size_t aliasOffset = aliased ? static_cast<size_t>(sv.data() - data_) : 0U;
        if (data_ == nullptr || newSize > cap_) { reserve(newSize); }
        if (data_ == nullptr) return;
        const char* srcPtr = aliased ? (data_ + aliasOffset) : sv.data();
        std::memmove(data_ + size_, srcPtr, addLen);
        size_ = newSize;
        data_[size_] = '\0';
    }

    void append(const char* p, size_t n) {
        if (p != nullptr && n > 0U) { append(std::string_view(p, n)); }
    }

    void push_back(char c) {
        if (size_ >= maxSize()) { throw std::length_error("SecretText overflow"); }
        if (data_ == nullptr || size_ + 1U > cap_) { reserve(size_ + 1U); }
        if (data_ == nullptr) return;
        data_[size_++] = c;
        data_[size_] = '\0';
    }

    bool empty() const noexcept { return size_ == 0U; }
    size_t size() const noexcept { return size_; }
    size_t capacity() const noexcept { return cap_; }
    const char* data() const noexcept { return data_ != nullptr ? data_ : ""; }
    char* data() noexcept { return data_; }
    const char* c_str() const noexcept { return data_ != nullptr ? data_ : ""; }
    std::string_view view() const noexcept { return {data(), size_}; }
    operator std::string_view() const noexcept { return view(); }

    char operator[](size_t i) const noexcept { return data_[i]; }

    bool operator==(const SecretText& other) const noexcept {
        return constantTimeEqual(view(), other.view());
    }
    bool operator==(std::string_view other) const noexcept {
        return constantTimeEqual(view(), other);
    }
    bool operator==(const char* other) const noexcept {
        return constantTimeEqual(view(),
                                 other != nullptr ? std::string_view(other) : std::string_view{});
    }
    bool operator==(const std::string& other) const noexcept {
        return constantTimeEqual(view(), std::string_view(other));
    }

    friend std::ostream& operator<<(std::ostream& os, const SecretText& s) {
        return os << s.view();
    }

  private:
    char* data_ = nullptr;
    size_t size_ = 0U;
    size_t cap_ = 0U;
};

// Lowercase hex encoding straight into a self-wiping SecretText (never creates
// an unwiped intermediate std::string).
inline SecretText hexEncodeSecret(const uint8_t* data, size_t len) {
    SecretText out;
    if (data == nullptr || len == 0U) return out;
    if (len > SecretText::maxSize() / 2U) { throw std::length_error("hexEncodeSecret overflow"); }
    out.reserve(len * 2U);
    for (size_t i = 0U; i < len; ++i) {
        out.push_back(HEX_DIGITS[bits::highNibble(data[i])]);
        out.push_back(HEX_DIGITS[bits::lowNibble(data[i])]);
    }
    return out;
}

inline SecretText hexEncodeSecret(std::span<const uint8_t> data) {
    return hexEncodeSecret(data.data(), data.size());
}

} // namespace satellite

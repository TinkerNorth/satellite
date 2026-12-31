// SPDX-License-Identifier: LGPL-3.0-or-later
// Every block of memory that a test program gives back is looked through for a secret first.
// given_back_memory.cpp has the program's own new and delete, and is built into the tests that ask.
#pragma once

#include <string_view>

namespace satellite::test {

// Counts the blocks that come back with `secret` in them, for as long as it lives.
class GivenBackMemory {
  public:
    explicit GivenBackMemory(std::string_view secret) noexcept;
    ~GivenBackMemory();
    GivenBackMemory(const GivenBackMemory&) = delete;
    GivenBackMemory& operator=(const GivenBackMemory&) = delete;

    int blocksWithTheSecret() const noexcept;

    // Not where a sanitizer has new and delete itself: there are none to see.
    static bool isWatched() noexcept;
};

} // namespace satellite::test

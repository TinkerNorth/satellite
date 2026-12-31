// SPDX-License-Identifier: LGPL-3.0-or-later
// See given_back_memory.h.
#include "given_back_memory.h"

#include <atomic>
#include <cstddef>
#include <cstdlib>
#include <new>

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define SATELLITE_TEST_OWN_HEAP 0
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define SATELLITE_TEST_OWN_HEAP 0
#endif
#endif
#ifndef SATELLITE_TEST_OWN_HEAP
#define SATELLITE_TEST_OWN_HEAP 1
#endif

namespace satellite::test {

namespace {
std::string_view wanted;
std::atomic<int> blocks{0};
} // namespace

GivenBackMemory::GivenBackMemory(std::string_view secret) noexcept {
    blocks = 0;
    wanted = secret;
}
GivenBackMemory::~GivenBackMemory() { wanted = {}; }
int GivenBackMemory::blocksWithTheSecret() const noexcept { return blocks; }
bool GivenBackMemory::isWatched() noexcept { return SATELLITE_TEST_OWN_HEAP != 0; }

} // namespace satellite::test

#if SATELLITE_TEST_OWN_HEAP

namespace {

// In front of each block, as wide as the strictest alignment that plain new promises.
struct alignas(std::max_align_t) BlockSize {
    size_t size;
};

void giveBack(void* memory) noexcept {
    using namespace satellite::test;
    if (memory == nullptr) return;
    auto* const front = static_cast<BlockSize*>(memory) - 1;
    const std::string_view content(static_cast<const char*>(memory), front->size);
    if (!wanted.empty() && content.find(wanted) != std::string_view::npos) ++blocks;
    std::free(front);
}

} // namespace

void* operator new(size_t size) {
    void* const block = std::malloc(sizeof(BlockSize) + size);
    if (block == nullptr) throw std::bad_alloc();
    return new (block) BlockSize{size} + 1;
}
void operator delete(void* memory) noexcept { giveBack(memory); }
void operator delete(void* memory, size_t /*size*/) noexcept { giveBack(memory); }

#endif

// SPDX-License-Identifier: LGPL-3.0-or-later

// main() for a harness built where the libFuzzer runtime is missing: replays the
// corpus directories on argv, each seed also with a few bytes changed, added or cut,
// then a fixed sweep of pseudo-random inputs. Same harness, same sanitizers; only the
// coverage that guides a real fuzzer is missing. Included last by each media lane
// harness, under SATELLITE_FUZZ_STANDALONE.
#pragma once

#include "../test_util.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <vector>

namespace satellite::fuzz {

inline constexpr int SWEEP_INPUTS = 20000;
inline constexpr size_t SWEEP_MAX_BYTES = 1500;
inline constexpr int VARIANTS_PER_SEED = 500;

// One to three small changes: random bytes alone almost never look like a message, so
// what stands right beside a good one is reached from the seeds.
inline std::vector<uint8_t> variantOf(std::vector<uint8_t> bytes, test::SplitMix64& random) {
    const uint64_t changes = 1 + random() % 3;
    for (uint64_t i = 0; i < changes; i++) {
        const auto byte = static_cast<uint8_t>(random() & 0xFFU);
        const auto at = static_cast<std::ptrdiff_t>(random() % (bytes.size() + 1));
        const bool inside = static_cast<size_t>(at) < bytes.size();
        switch (random() % 4) {
        case 0:
            if (inside) bytes[static_cast<size_t>(at)] = byte;
            break;
        case 1:
            bytes.insert(bytes.begin() + at, byte);
            break;
        case 2:
            bytes.push_back(byte);
            break;
        default:
            if (inside) bytes.erase(bytes.begin() + at);
            break;
        }
    }
    return bytes;
}

template <typename Harness>
int replayAndSweep(const char* name, Harness&& harness, int argc, char** argv) {
    satellite::test::SplitMix64 random{0x2545F491};
    int replayed = 0;
    for (int i = 1; i < argc; i++) {
        for (const auto& entry : std::filesystem::recursive_directory_iterator(argv[i])) {
            if (!entry.is_regular_file()) continue;
            std::ifstream file(entry.path(), std::ios::binary);
            const std::vector<char> raw((std::istreambuf_iterator<char>(file)),
                                        std::istreambuf_iterator<char>());
            const std::vector<uint8_t> bytes(raw.begin(), raw.end());
            if (harness(bytes.data(), bytes.size()) != 0) return 1;
            replayed++;
            for (int variant = 0; variant < VARIANTS_PER_SEED; variant++) {
                const std::vector<uint8_t> near = variantOf(bytes, random);
                if (harness(near.data(), near.size()) != 0) return 1;
            }
        }
    }
    for (int i = 0; i < SWEEP_INPUTS; i++) {
        // Short inputs reach the length rules more often than long ones.
        const size_t most = random() % 4 == 0 ? SWEEP_MAX_BYTES : 100;
        std::vector<uint8_t> bytes(random() % (most + 1));
        for (uint8_t& b : bytes) b = static_cast<uint8_t>(random() & 0xFFU);
        if (harness(bytes.data(), bytes.size()) != 0) return 1;
    }
    std::printf("%s (standalone): %d corpus inputs + %d sweep inputs, no crashes\n", name, replayed,
                SWEEP_INPUTS);
    return 0;
}

} // namespace satellite::fuzz

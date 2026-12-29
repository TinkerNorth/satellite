// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure cold-path pad topology diffing & apply-result planner for SessionService.
// Zero internal locks, zero blocking backend I/O.
#pragma once

#include "core/ports.h"
#include "core/session/serial_pool.h"
#include "core/types.h"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace satellite::session {

struct PadChange {
    enum class Kind : uint8_t { Refuse, Update, Add, Replug, ReplugInPlace, Remove };
    Kind kind = Kind::Refuse;
    ControllerDescriptor desc;
    uint8_t result = APPLY_OK;
    uint8_t appliedType = CONTROLLER_TYPE_XBOX;
    uint32_t serial = 0U;
    uint32_t retiring = 0U;
    bool waits = false;
    bool busDown = false;
    bool plugged = false;
    bool addedMicCap = false;
    bool addedSpeakerCap = false;
    bool addedHapticCap = false;
};

struct RetiredSerial {
    uint32_t serial = 0U;
    bool unplugged = false;
    std::string backend;
};

struct TopologyChange {
    std::vector<PadChange> pads;
    std::vector<RetiredSerial> retired;
    bool busReopened = false;
};

std::vector<ControllerDescriptor>
dedupDescriptors(const std::vector<ControllerDescriptor>& descriptors);

PadChange planRemoval(uint8_t ctrlIdx);

void deferUnservedAdds(TopologyChange& change);

bool plugsInRound(const PadChange& pad, bool secondRound) noexcept;

void planPad(const Connection& conn, const ControllerDescriptor& desc, const IGamepadPort& backend,
             SerialPool& serials, const std::function<void(uint32_t)>& onSerialAllocated,
             PadChange& pad);

void planSessionPads(const Connection& conn, const std::vector<ControllerDescriptor>& desired,
                     const IGamepadPort& backend, SerialPool& serials,
                     const std::function<void(uint32_t)>& onSerialAllocated,
                     TopologyChange& change);

bool allocateWaiting(TopologyChange& change, SerialPool& serials,
                     const std::function<void(uint32_t)>& onSerialAllocated);

ControllerApplyResult buildApplyResult(const Connection& conn, const PadChange& pad,
                                       const IGamepadPort& backend);

} // namespace satellite::session

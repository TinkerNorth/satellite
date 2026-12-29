// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/session/topology_planner.h"

namespace satellite::session {

std::vector<ControllerDescriptor>
dedupDescriptors(const std::vector<ControllerDescriptor>& descriptors) {
    std::vector<ControllerDescriptor> deduped;
    for (const auto& d : descriptors) {
        bool replaced = false;
        for (auto& existing : deduped) {
            if (existing.ctrlIdx == d.ctrlIdx) {
                existing = d;
                replaced = true;
                break;
            }
        }
        if (!replaced) deduped.push_back(d);
    }
    return deduped;
}

PadChange planRemoval(uint8_t ctrlIdx) {
    PadChange pad;
    pad.kind = PadChange::Kind::Remove;
    pad.desc.ctrlIdx = ctrlIdx;
    return pad;
}

void deferUnservedAdds(TopologyChange& change) {
    bool retires = false;
    for (const PadChange& pad : change.pads) {
        const bool swaps = pad.kind == PadChange::Kind::Replug && pad.serial != 0U;
        retires = retires || swaps || pad.kind == PadChange::Kind::ReplugInPlace ||
                  pad.kind == PadChange::Kind::Remove;
    }
    for (PadChange& pad : change.pads) {
        if (pad.kind == PadChange::Kind::Add && pad.serial == 0U) pad.waits = retires;
    }
}

bool plugsInRound(const PadChange& pad, bool secondRound) noexcept {
    const bool plugs = pad.kind == PadChange::Kind::Add || pad.kind == PadChange::Kind::Replug ||
                       pad.kind == PadChange::Kind::ReplugInPlace;
    return plugs && pad.serial != 0U && pad.waits == secondRound;
}

void planPad(const Connection& conn, const ControllerDescriptor& desc,
             const IGamepadPort& backend, SerialPool& serials,
             const std::function<void(uint32_t)>& onSerialAllocated, PadChange& pad) {
    pad.desc = desc;
    if (desc.ctrlIdx >= MAX_CONTROLLERS_PER_CONN) {
        pad.result = APPLY_ERR_INVALID_INDEX;
        return;
    }
    const Controller& ctrl = conn.controllers[desc.ctrlIdx];
    if (desc.type >= CONTROLLER_TYPE_COUNT ||
        !backend.supportsIdentity(controllerIdentity(desc.type))) {
        pad.result = APPLY_ERR_INVALID_TYPE;
        pad.appliedType = ctrl.active ? ctrl.controllerType : CONTROLLER_TYPE_XBOX;
        return;
    }
    pad.appliedType = desc.type;
    if (!ctrl.active) {
        pad.kind = PadChange::Kind::Add;
        pad.serial = serials.allocate();
        if (pad.serial != 0U && onSerialAllocated) onSerialAllocated(pad.serial);
        return;
    }
    if (controllerIdentity(desc.type) == ctrl.identity) {
        pad.kind = PadChange::Kind::Update;
        pad.serial = ctrl.serialNo;
        pad.addedMicCap = (ctrl.caps & CAP_MIC) == 0 && (desc.caps & CAP_MIC) != 0;
        pad.addedSpeakerCap = (ctrl.caps & CAP_SPEAKER) == 0 && (desc.caps & CAP_SPEAKER) != 0;
        pad.addedHapticCap =
            (ctrl.caps & CAP_HAPTIC_AUDIO) == 0 && (desc.caps & CAP_HAPTIC_AUDIO) != 0;
        return;
    }
    pad.kind = PadChange::Kind::Replug;
    if (!backend.isBusOpen()) return;
    pad.serial = serials.allocate();
    if (pad.serial != 0U) {
        if (onSerialAllocated) onSerialAllocated(pad.serial);
        return;
    }
    pad.kind = PadChange::Kind::ReplugInPlace;
    pad.retiring = ctrl.serialNo;
    pad.waits = true;
}

void planSessionPads(const Connection& conn, const std::vector<ControllerDescriptor>& desired,
                     const IGamepadPort& backend, SerialPool& serials,
                     const std::function<void(uint32_t)>& onSerialAllocated,
                     TopologyChange& change) {
    bool kept[MAX_CONTROLLERS_PER_CONN] = {};
    for (const auto& d : desired) {
        if (d.ctrlIdx < MAX_CONTROLLERS_PER_CONN) kept[d.ctrlIdx] = true;
    }
    for (size_t i = 0; i < MAX_CONTROLLERS_PER_CONN; ++i) {
        if (conn.controllers[i].active && !kept[i]) {
            change.pads.push_back(planRemoval(static_cast<uint8_t>(i)));
        }
    }
    for (const auto& d : desired) {
        change.pads.emplace_back();
        planPad(conn, d, backend, serials, onSerialAllocated, change.pads.back());
    }
    deferUnservedAdds(change);
}

bool allocateWaiting(TopologyChange& change, SerialPool& serials,
                     const std::function<void(uint32_t)>& onSerialAllocated) {
    bool waiting = false;
    for (PadChange& pad : change.pads) {
        if (pad.kind != PadChange::Kind::ReplugInPlace) continue;
        waiting = true;
        pad.serial = serials.claim(pad.retiring) ? pad.retiring : serials.allocate();
        if (pad.serial != 0U && onSerialAllocated) onSerialAllocated(pad.serial);
    }
    for (PadChange& pad : change.pads) {
        if (pad.kind != PadChange::Kind::Add || !pad.waits) continue;
        waiting = true;
        pad.serial = serials.allocate();
        if (pad.serial != 0U && onSerialAllocated) onSerialAllocated(pad.serial);
    }
    return waiting;
}

ControllerApplyResult buildApplyResult(const Connection& conn, const PadChange& pad,
                                       const IGamepadPort& backend) {
    ControllerApplyResult out;
    out.ctrlIdx = pad.desc.ctrlIdx;
    out.result = pad.result;
    out.appliedType = pad.appliedType;
    if (pad.desc.ctrlIdx < MAX_CONTROLLERS_PER_CONN) {
        const Controller& ctrl = conn.controllers[pad.desc.ctrlIdx];
        if (ctrl.active) {
            out.motionSinkSupportedForType = backend.supportsMotionForType(ctrl.controllerType);
            out.motionBackendOk = backend.motionBackendOk(ctrl.serialNo);
            out.backendId = backend.backendIdForSerial(ctrl.serialNo);
        }
    }
    return out;
}

} // namespace satellite::session

// SPDX-License-Identifier: LGPL-3.0-or-later
// The entry that starts Satellite at login: the Run key's on Windows, files on Linux and macOS. An
// account has one, and several Satellites may run there, an installed one and a development build
// for example. It belongs to the one that it starts, and each leaves the others' alone.
#pragma once

#include <cstdint>

namespace satellite {

enum class EntryOwner : uint8_t {
    Nobody,      // there is none
    Ours,        // it starts this program
    OursOldForm, // so it does, but another version wrote it, in another way
    Gone,        // it starts a program that is not there any more: this one, before it was moved
    Another,     // it starts another one, or nobody can say which
};

enum class EntryStep : uint8_t { Leave, Write, Remove };

// When the person has turned it on or off.
constexpr EntryStep entryStepOnSwitch(bool isOn, EntryOwner owner) noexcept {
    if (isOn) return EntryStep::Write;
    const bool isOurs = owner != EntryOwner::Nobody && owner != EntryOwner::Another;
    return isOurs ? EntryStep::Remove : EntryStep::Leave;
}

// At a start, where the setting was saved as `isOn`.
constexpr EntryStep entryStepAtStart(bool isOn, EntryOwner owner) noexcept {
    const bool isToBeWritten =
        owner == EntryOwner::OursOldForm || (owner == EntryOwner::Gone && isOn);
    return isToBeWritten ? EntryStep::Write : EntryStep::Leave;
}

// Whether Satellite starts at login, where the setting was saved as `isOn`. What the entry says is
// so, for a person can change that without Satellite.
constexpr bool startsAtLogin(bool isOn, EntryOwner owner) noexcept {
    return owner == EntryOwner::Ours || owner == EntryOwner::OursOldForm ||
           (owner == EntryOwner::Gone && isOn);
}

} // namespace satellite

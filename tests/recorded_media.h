// SPDX-License-Identifier: LGPL-3.0-or-later

// The media side of a Cast picture in a test: it keeps what it is given, in order, and says
// nothing by itself.
#pragma once

#include "core/cast/cast_media_port.h"

#include <mutex>
#include <string>
#include <vector>

namespace satellite::cast::test {

class RecordedMedia final : public ICastMedia {
  public:
    // "4: offer s-1 with sound", "4: candidate of s-1", "4: sound off", "4: dropped".
    std::vector<std::string> given() const {
        const std::lock_guard lock(mutex_);
        return given_;
    }
    OfferedStream offered() const {
        const std::lock_guard lock(mutex_);
        return offered_;
    }
    ICastAnswers* listener() const {
        const std::lock_guard lock(mutex_);
        return listener_;
    }

    void listen(ICastAnswers* answers) override {
        const std::lock_guard lock(mutex_);
        listener_ = answers;
    }
    void takeOffer(screen::CastRef device, const OfferedStream& stream) override {
        note(device, "offer " + stream.offer.stream + (stream.sound ? " with sound" : ""));
        const std::lock_guard lock(mutex_);
        offered_ = stream;
    }
    void takeCandidate(screen::CastRef device, const StreamCandidate& candidate) override {
        note(device, "candidate of " + candidate.stream);
    }
    void setSound(screen::CastRef device, bool sound) override {
        note(device, sound ? "sound on" : "sound off");
    }
    void drop(screen::CastRef device) override { note(device, "dropped"); }

  private:
    void note(screen::CastRef device, const std::string& what) {
        const std::lock_guard lock(mutex_);
        given_.push_back(std::to_string(device) + ": " + what);
    }

    mutable std::mutex mutex_;
    std::vector<std::string> given_;
    OfferedStream offered_;
    ICastAnswers* listener_ = nullptr;
};

} // namespace satellite::cast::test

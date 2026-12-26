// SPDX-License-Identifier: LGPL-3.0-or-later

// A picture and its sound on their way to one viewer while the input path is being
// timed: the lane's own threads and socket on loopback, a synthetic source at a
// rate above what homes use, and the tests' viewer, which rebuilds and reports.
#pragma once

#include "../../tests/screen_lane_viewer.h"

#include "adapters/screen/gf_kernel.h"
#include "adapters/screen/pc_sound_encoder.h"
#include "adapters/screen/pc_sound_feed.h"
#include "adapters/screen/synthetic_picture.h"
#include "adapters/screen/synthetic_sound.h"
#include "core/screen/media_wire.h"
#include "net/screen_lanes.h"
#include "net/udp_media_socket.h"

#include <sodium.h>

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>

namespace satellite::bench {

class ScreenLoad {
  public:
    ScreenLoad() = default;
    ~ScreenLoad() {
        picture_.stop();
        sound_.stop();
        lanes_.stop();
        if (viewer_) viewer_->stop();
    }
    ScreenLoad(const ScreenLoad&) = delete;
    ScreenLoad& operator=(const ScreenLoad&) = delete;

    // Returns once the first picture arrived. False with what went wrong.
    bool start(std::string& error) {
        using namespace screen;
        namespace viewing = screen::test;
        if (!lanes_.start(0, error)) return false;
        viewing::StreamOffer offer;
        offer.id = STREAM_ID;
        randombytes_buf(offer.pairingKey.data(), offer.pairingKey.size());
        randombytes_buf(offer.salt.data(), offer.salt.size());
        randombytes_buf(offer.viewerSalt.data(), offer.viewerSalt.size());
        LaneSetup setup;
        setup.streamId = offer.id;
        setup.cipher = offer.cipher;
        setup.hostToClient = deriveMediaKey(offer.pairingKey, offer.salt, offer.viewerSalt,
                                            MediaDirection::HostToClient, offer.id);
        setup.clientToHost = deriveMediaKey(offer.pairingKey, offer.salt, offer.viewerSalt,
                                            MediaDirection::ClientToHost, offer.id);
        setup.viewer = viewing::loopback(socket_.port());
        setup.wireless = false;
        ScreenLane* lane = lanes_.open(setup);
        std::optional<PcSoundEncoder> encoder = PcSoundEncoder::create(2);
        if (lane == nullptr || !encoder) {
            error = "no stream or no sound encoder";
            return false;
        }
        viewer_ = std::make_unique<viewing::LaneViewer>(offer, socket_, lanes_.port());

        SendLimits limits;
        limits.bitrate = {1'000'000 / PICTURE.fps, BITS_PER_SECOND, BITS_PER_SECOND / 2,
                          BITS_PER_SECOND};
        limits.maxFrameBytes = STREAM_MAX_FRAME_BYTES;
        limits.maxReferenceDistance = picture_.support().maxReferenceDistance;
        limits.wireless = false;
        PictureLink* link = lanes_.setPicture(STREAM_ID, picture_, limits);
        if (link == nullptr) {
            error = "no picture";
            return false;
        }
        picture_.start({PICTURE, BITS_PER_SECOND, STREAM_MAX_FRAME_BYTES}, *link);
        feed_.emplace(std::move(*encoder), lane->sound, lanes_.senderWake());
        lanes_.setSound(STREAM_ID, true);
        sound_.start(*feed_);
        if (viewing::waitUntil([this] { return viewer_->frames > 0 && viewer_->sounds > 0; })) {
            return true;
        }
        error = "nothing reached the viewer";
        return false;
    }

    uint32_t frames() const { return viewer_ ? viewer_->frames.load() : 0; }

  private:
    static constexpr uint32_t STREAM_ID = screen::nativeStreamId(1);
    static constexpr uint64_t BITS_PER_SECOND = 40'000'000;
    static constexpr screen::VideoParams PICTURE{screen::VideoCodec::H264, 1920, 1080, 120};

    screen::UdpMediaSocket mediaSocket_;
    screen::ScreenLanes lanes_{mediaSocket_, screen::fastestGfKernel().multiplyAdd, {}};
    screen::SyntheticPicture picture_;
    screen::SyntheticSound sound_;
    std::optional<screen::PcSoundFeed> feed_;
    screen::test::TestSocket socket_;
    std::unique_ptr<screen::test::LaneViewer> viewer_;
};

} // namespace satellite::bench

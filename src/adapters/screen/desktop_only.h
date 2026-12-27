// SPDX-License-Identifier: LGPL-3.0-or-later

// The screen's ports for a platform that has none of its own yet.
#pragma once

#include "core/screen/apps_port.h"
#include "core/screen/cast_port.h"
#include "core/screen/keep_awake_port.h"
#include "core/screen/picture_port.h"
#include "core/screen/sound_port.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace satellite::screen {

class NoPicture final : public IPicturePort {
  public:
    PictureSupport support() override { return {}; }
    PictureStartResult start(const PictureStart& /*what*/, IPictureSink& /*sink*/) override {
        return {};
    }
    void stop() override {}
    void setChangeCallback(std::function<void()> /*changed*/) override {}
    void orderChanged() noexcept override {}
};

class NoSound final : public ISoundPort {
  public:
    SoundSupport support() override { return {}; }
    SoundStartResult start(ISoundSink& /*sink*/) override { return {}; }
    void stop() override {}
    void setChangeCallback(std::function<void()> /*changed*/) override {}
};

// The PC as it is, and nothing to start.
class DesktopOnly final : public IAppsPort {
  public:
    std::vector<FoundApp> list() override { return {}; }
    std::optional<int64_t> start(const std::string& /*id*/) override { return 0; }
    void bringForward(const std::string& /*id*/) override {}
    AppCloseAttempt askToClose(const std::string& /*id*/, bool /*force*/) override {
        return AppCloseAttempt::Refused;
    }
    void setChangeCallback(std::function<void()> /*changed*/) override {}
};

class NoCast final : public ICastPort {
  public:
    bool supported() const override { return false; }
    CastSearch search() override { return {}; }
    CastSearch found() const override { return {}; }
    void start(CastRef /*device*/, uint32_t /*play*/, bool /*sound*/) override {}
    void setSound(CastRef /*device*/, bool /*sound*/) override {}
    void stop(CastRef /*device*/, EndReason /*reason*/) override {}
    std::optional<CastPicture> picture(CastRef /*device*/) const override { return {}; }
    void close() override {}
    void setFailedCallback(FailedCallback /*failed*/) override {}
    void setChangeCallback(std::function<void()> /*changed*/) override {}
};

class NoKeepAwake final : public IKeepAwakePort {
  public:
    void hold(bool /*awake*/) override {}
};

} // namespace satellite::screen

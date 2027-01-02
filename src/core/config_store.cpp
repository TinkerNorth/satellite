// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/config_store.h"

#include "core/config_json.h"

#include <algorithm>
#include <cstring>
#include <string>
#include <utility>

using satellite::FileNotice;
using satellite::FileState;
using satellite::FileTrouble;
using satellite::StartFrom;

namespace {

constexpr std::chrono::milliseconds SAVE_DELAY{200};
// By then it has failed for almost two seconds, and is worth a word to whoever sits at the PC.
constexpr uint32_t FAILURES_TO_TELL = 4;
constexpr const char* LOG_SOURCE = "config";

LoadedConfig given(Config cfg) {
    LoadedConfig out;
    out.config = std::move(cfg);
    out.isSettled = true;
    return out;
}

LoadedConfig loadAtTheStart(const ConfigStore::Load& load) {
    LoadedConfig found = load();
    for (int loads = 1; !found.isSettled && loads < satellite::TRIES_AT_ONCE; ++loads) {
        std::this_thread::sleep_for(satellite::BETWEEN_TRIES);
        found = load();
    }
    return found;
}

void logSaved(ILogPort* log, uint32_t failuresBefore) {
    if (log == nullptr || failuresBefore == 0) return;
    log->logMsg(LogLevel::INFO, LOG_SOURCE,
                "Saved the configuration after " + std::to_string(failuresBefore) +
                    " failed attempt(s)");
}

void logNotSaved(ILogPort* log, uint32_t failures, bool finalAttempt) {
    if (log == nullptr) return;
    if (finalAttempt) {
        log->logMsg(LogLevel::WARN, LOG_SOURCE, "Could not save the configuration before exiting");
        return;
    }
    if (failures != 1) return;
    log->logMsg(LogLevel::WARN, LOG_SOURCE, "Could not save the configuration; retrying");
}

} // namespace

std::optional<FileNotice> LoadedConfig::notice() const {
    const auto of = [this](FileTrouble trouble) { return FileNotice{trouble, path}; };
    if (!isKnown()) return of(FileTrouble::SettingsUnread);
    if (!isSettled) return of(FileTrouble::SettingsUnsaved);
    const bool wasDamaged = file == FileState::Damaged;
    if (from == StartFrom::Copy) {
        return of(wasDamaged ? FileTrouble::SettingsFromCopy : FileTrouble::SettingsGone);
    }
    return wasDamaged ? std::optional(of(FileTrouble::SettingsLost)) : std::nullopt;
}

ConfigStore::ConfigStore(Config initial, Persist persist, ILogPort* log)
    : ConfigStore(given(std::move(initial)), {}, std::move(persist), log) {}

ConfigStore::ConfigStore(const Load& load, Persist persist, ILogPort* log)
    : ConfigStore(loadAtTheStart(load), load, std::move(persist), log) {}

ConfigStore::ConfigStore(const LoadedConfig& found, Load load, Persist persist, ILogPort* log)
    : load_(std::move(load)), persist_(std::move(persist)), log_(log),
      snapshot_(std::make_shared<const Config>(found.config)),
      generation_(found.isToBeSaved ? 1 : 0), inFile_(snapshot_), isSettled_(found.isSettled),
      wasRead_(found.isSettled), path_(found.path), isKnown_(found.isKnown()) {
    publishHotFields(*snapshot_);
    if (const std::optional<FileNotice> notice = found.notice()) tell(notice);
    saverRunning_ = true;
    saver_ = std::thread(&ConfigStore::saverLoop, this);
}

ConfigStore::~ConfigStore() { stop(); }

std::shared_ptr<const Config> ConfigStore::current() const {
    std::lock_guard<TrackedMutex> lk(snapshotMtx_);
    return snapshot_;
}

void ConfigStore::setChangeCallback(ChangeCallback cb) {
    Writer lk(writeMtx_);
    changed_.wait(lk, [this] { return !isCallingBack_; });
    onChanged_ = std::move(cb);
}

void ConfigStore::setTakenOverCallback(TakenOverCallback cb) {
    Writer lk(writeMtx_);
    changed_.wait(lk, [this] { return !isCallingBack_; });
    onTakenOver_ = std::move(cb);
}

std::vector<FileNotice> ConfigStore::notices() const {
    std::lock_guard<TrackedMutex> lk(snapshotMtx_);
    return notices_;
}

// `notice` from now on, in the place of one that lasts, or none of those any more. Whether that is
// news.
bool ConfigStore::tell(const std::optional<FileNotice>& notice) {
    {
        std::lock_guard<TrackedMutex> lk(snapshotMtx_);
        std::vector<FileNotice> now = notices_;
        std::erase_if(now, [](const FileNotice& n) { return satellite::rowOf(n.trouble).lasts; });
        if (notice) now.push_back(*notice);
        if (now == notices_) return false;
        notices_ = std::move(now);
    }
    if (log_ == nullptr) return true;
    log_->logMsg(notice ? LogLevel::WARN : LogLevel::INFO, LOG_SOURCE,
                 notice ? satellite::logLineOf(*notice)
                        : std::string("The settings' file can be read and written again"));
    return true;
}

std::shared_ptr<const Config> ConfigStore::update(const std::function<bool(Config&)>& mutate) {
    ChangeCallback notify;
    std::shared_ptr<const Config> published;
    {
        std::lock_guard<TrackedMutex> writer(writeMtx_);
        std::shared_ptr<const Config> before = snapshot_;
        std::shared_ptr<Config> next = std::make_shared<Config>(*before);
        if (!mutate(*next)) return before;
        published = std::move(next);
        publish(published);
        ++generation_;
        changed_.notify_all();
        notify = onChanged_;
    }
    if (notify) notify();
    return published;
}

void ConfigStore::publish(const std::shared_ptr<const Config>& next) {
    {
        std::lock_guard<TrackedMutex> lk(snapshotMtx_);
        snapshot_ = next;
    }
    publishHotFields(*next);
}

ControllerAudioPolicy ConfigStore::audioPolicy() const noexcept {
    return ControllerAudioPolicy{audioMic_.load(std::memory_order_relaxed),
                                 audioSpeaker_.load(std::memory_order_relaxed),
                                 audioHaptics_.load(std::memory_order_relaxed)};
}

bool ConfigStore::allowMouseControl() const noexcept {
    return allowMouseControl_.load(std::memory_order_acquire);
}

bool ConfigStore::allowKeyboardControl() const noexcept {
    return allowKeyboardControl_.load(std::memory_order_acquire);
}

bool ConfigStore::allowClipboardSync() const noexcept {
    return allowClipboardSync_.load(std::memory_order_acquire);
}

bool ConfigStore::allowRemoteSleep() const noexcept {
    return allowRemoteSleep_.load(std::memory_order_acquire);
}

bool ConfigStore::discoverLocalGames() const noexcept {
    return discoverLocalGames_.load(std::memory_order_acquire);
}

bool ConfigStore::gamestreamHost() const noexcept {
    return gamestreamHost_.load(std::memory_order_acquire);
}

uint16_t ConfigStore::gamestreamHttpPort() const noexcept {
    return gamestreamHttpPort_.load(std::memory_order_acquire);
}

bool ConfigStore::gamestreamAllowDoubleRefresh() const noexcept {
    return gamestreamAllowDoubleRefresh_.load(std::memory_order_acquire);
}

bool ConfigStore::allowScreen() const noexcept {
    return allowScreen_.load(std::memory_order_acquire);
}

int ConfigStore::udpPort() const noexcept { return udpPort_.load(std::memory_order_relaxed); }

uint16_t ConfigStore::screenPort() const noexcept {
    return screenPort_.load(std::memory_order_acquire);
}

satellite::screen::DisplayStrategy ConfigStore::screenDisplayStrategy() const noexcept {
    return screenDisplayStrategy_.load(std::memory_order_acquire);
}

bool ConfigStore::screenMatchClientMode() const noexcept {
    return screenMatchClientMode_.load(std::memory_order_acquire);
}

satellite::screen::RefreshMultiplier ConfigStore::screenRefreshMultiplier() const noexcept {
    return screenRefreshMultiplier_.load(std::memory_order_acquire);
}

bool ConfigStore::screenBlankPhysicalMonitors() const noexcept {
    return screenBlankPhysicalMonitors_.load(std::memory_order_acquire);
}

satellite::screen::HdrMode ConfigStore::screenHdrMode() const noexcept {
    return screenHdrMode_.load(std::memory_order_acquire);
}

satellite::screen::SoundStrategy ConfigStore::screenSoundStrategy() const noexcept {
    return screenSoundStrategy_.load(std::memory_order_acquire);
}

satellite::screen::OnGameExit ConfigStore::screenOnGameExit() const noexcept {
    return screenOnGameExit_.load(std::memory_order_acquire);
}

satellite::screen::SessionModeKind ConfigStore::screenSessionMode() const noexcept {
    return screenSessionMode_.load(std::memory_order_acquire);
}

std::string ConfigStore::screenPhysicalDisplayId() const {
    for (int attempt = 0; attempt < 64; ++attempt) {
        const uint32_t s1 = physicalDisplayIdSeq_.load(std::memory_order_acquire);
        if ((s1 & 1U) != 0U) continue;
        const uint32_t len =
            std::min<uint32_t>(physicalDisplayIdLen_.load(std::memory_order_relaxed),
                               static_cast<uint32_t>(PHYSICAL_DISPLAY_ID_MAX_BYTES));
        std::array<uint64_t, PHYSICAL_DISPLAY_ID_WORDS> words{};
        for (size_t i = 0; i < PHYSICAL_DISPLAY_ID_WORDS; ++i) {
            words[i] = physicalDisplayIdWords_[i].load(std::memory_order_relaxed);
        }
        std::atomic_thread_fence(std::memory_order_acquire);
        const uint32_t s2 = physicalDisplayIdSeq_.load(std::memory_order_acquire);
        if (s1 == s2) {
            if (len == 0U) return {};
            std::string out(len, '\0');
            std::memcpy(out.data(), words.data(), len);
            return out;
        }
    }
    return {};
}

uint32_t ConfigStore::maxVirtualDisplays() const noexcept {
    return maxVirtualDisplays_.load(std::memory_order_acquire);
}

bool ConfigStore::autoApproveGuestGamepad() const noexcept {
    return autoApproveGuestGamepad_.load(std::memory_order_acquire);
}

bool ConfigStore::allowReversePairingWhenWindowClosed() const noexcept {
    return allowReversePairingWhenWindowClosed_.load(std::memory_order_acquire);
}

bool ConfigStore::flush(std::chrono::milliseconds deadline) {
    std::unique_lock<TrackedMutex> lk(writeMtx_);
    const uint64_t wanted = generation_;
    if (persistedGeneration_ >= wanted) return true;
    const auto settled = [this, wanted] {
        return persistedGeneration_ >= wanted || !saverRunning_;
    };
    ++flushWaiters_;
    changed_.notify_all();
    changed_.wait_for(lk, deadline, settled);
    --flushWaiters_;
    return persistedGeneration_ >= wanted;
}

void ConfigStore::stop() {
    std::thread saver;
    {
        std::lock_guard<TrackedMutex> lk(writeMtx_);
        stopping_ = true;
        saver.swap(saver_);
        changed_.notify_all();
    }
    if (!saver.joinable()) return;
    blockingRegion("thread.join");
    saver.join();
}

void ConfigStore::saverLoop() {
    ScopedThreadRole role(ThreadRole::ConfigSaver);
    Writer lk(writeMtx_);
    const auto somethingToSave = [this] {
        return stopping_ || generation_ != persistedGeneration_;
    };
    const auto hurried = [this] { return stopping_ || flushWaiters_ > 0; };
    const auto stopped = [this] { return stopping_; };
    uint32_t failures = isSettled_ ? 0 : 1; // the constructor has tried to load
    for (;;) {
        if (failures == 0) {
            changed_.wait(lk, somethingToSave);
            changed_.wait_for(lk, SAVE_DELAY, hurried);
        } else {
            changed_.wait_for(lk, satellite::retryDelayAfter(failures), stopped);
        }
        const bool finalAttempt = stopping_;
        if (finalAttempt && generation_ == persistedGeneration_) break;
        bool isNews = false;
        if ((isSettled_ || takeOver(lk)) && save(lk, failures)) {
            isNews = failures > 0 && tell(std::nullopt);
            failures = 0;
        } else {
            ++failures;
            logNotSaved(log_, failures, finalAttempt);
            const bool isToBeTold = failures == FAILURES_TO_TELL && isKnown();
            isNews = isToBeTold && tell(FileNotice{FileTrouble::SettingsUnsaved, path_});
        }
        if (isNews) callBack(lk, nullptr);
        if (finalAttempt) break;
    }
    saverRunning_ = false;
    changed_.notify_all();
}

// The file has settings that are not in use yet: somebody else has written it, or it is read for
// the first time. Those in use may have changes that it lacks, and both are kept. False while it
// cannot be read.
bool ConfigStore::takeOver(Writer& writer) {
    writer.unlock();
    const LoadedConfig found = load_();
    writer.lock();
    if (!found.isKnown()) return false;

    const std::shared_ptr<const Config> before = snapshot_;
    const auto next =
        std::make_shared<const Config>(satellite::withChanges(*inFile_, *before, found.config));
    const bool isInUse = satellite::isSameConfig(*next, *before);
    const bool isInFile = satellite::isSameConfig(*next, found.config) && !found.isToBeSaved;
    const bool wasKnown = isKnown();
    const bool wasReadBefore = std::exchange(wasRead_, wasRead_ || found.isSettled);
    inFile_ = std::make_shared<const Config>(found.config);
    isSettled_ = found.isSettled;
    path_ = found.path;
    if (!isInUse) publish(next);
    isKnown_.store(true, std::memory_order_release);
    if (isInFile) {
        persistedGeneration_ = generation_;
        changed_.notify_all();
    } else {
        ++generation_;
    }
    const std::optional<FileNotice> notice = found.notice();
    const bool isNews =
        notice && (!wasReadBefore || !satellite::rowOf(notice->trouble).lasts) && tell(notice);
    const bool isTakenOver = !isInUse || !wasKnown;
    if (isTakenOver || isNews) callBack(writer, isTakenOver ? before : nullptr);
    return isSettled_;
}

bool ConfigStore::save(Writer& writer, uint32_t failuresBefore) {
    if (generation_ == persistedGeneration_) return true;
    const uint64_t saving = generation_;
    const std::shared_ptr<const Config> snapshot = snapshot_;
    writer.unlock();
    const bool saved = persist_ ? persist_(*snapshot) : true;
    if (saved) logSaved(log_, failuresBefore);
    writer.lock();
    if (saved) {
        persistedGeneration_ = saving;
        inFile_ = snapshot;
        changed_.notify_all();
    } else if (load_) {
        isSettled_ = false; // before the next try: what there is now may be somebody else's
    }
    return saved;
}

// Without the lock, which a callback may want.
void ConfigStore::callBack(Writer& writer, const std::shared_ptr<const Config>& takenOverFrom) {
    const ChangeCallback changed = onChanged_;
    const TakenOverCallback takenOver = onTakenOver_;
    isCallingBack_ = true;
    writer.unlock();
    if (changed) changed();
    if (takenOver && takenOverFrom) takenOver(*takenOverFrom);
    writer.lock();
    isCallingBack_ = false;
    changed_.notify_all();
}

void ConfigStore::publishHotFields(const Config& cfg) noexcept {
    audioMic_.store(cfg.controllerAudioMic, std::memory_order_relaxed);
    audioSpeaker_.store(cfg.controllerAudioSpeaker, std::memory_order_relaxed);
    audioHaptics_.store(cfg.controllerAudioHaptics, std::memory_order_relaxed);
    allowMouseControl_.store(cfg.allowMouseControl, std::memory_order_release);
    allowKeyboardControl_.store(cfg.allowKeyboardControl, std::memory_order_release);
    allowClipboardSync_.store(cfg.allowClipboardSync, std::memory_order_release);
    allowRemoteSleep_.store(cfg.allowRemoteSleep, std::memory_order_release);
    discoverLocalGames_.store(cfg.discoverLocalGames, std::memory_order_release);
    gamestreamHost_.store(cfg.gamestreamHost, std::memory_order_release);
    gamestreamHttpPort_.store(static_cast<uint16_t>(cfg.gamestreamHttpPort),
                              std::memory_order_release);
    gamestreamAllowDoubleRefresh_.store(cfg.gamestreamAllowDoubleRefresh,
                                        std::memory_order_release);
    allowScreen_.store(cfg.allowScreen, std::memory_order_release);
    udpPort_.store(cfg.udpPort, std::memory_order_relaxed);
    screenPort_.store(static_cast<uint16_t>(cfg.screenPort), std::memory_order_release);
    screenDisplayStrategy_.store(satellite::screen::parseDisplayStrategy(cfg.screenDisplayStrategy)
                                     .value_or(satellite::screen::DisplayStrategy::Auto),
                                 std::memory_order_release);
    screenMatchClientMode_.store(cfg.screenMatchClientMode, std::memory_order_release);
    screenRefreshMultiplier_.store(
        satellite::screen::parseRefreshMultiplier(cfg.screenRefreshMultiplier)
            .value_or(satellite::screen::RefreshMultiplier::X2),
        std::memory_order_release);
    screenBlankPhysicalMonitors_.store(cfg.screenBlankPhysicalMonitors, std::memory_order_release);
    screenHdrMode_.store(satellite::screen::parseHdrMode(cfg.screenHdrMode)
                             .value_or(satellite::screen::HdrMode::Auto),
                         std::memory_order_release);
    screenSoundStrategy_.store(satellite::screen::parseSoundStrategy(cfg.screenSoundStrategy)
                                   .value_or(satellite::screen::SoundStrategy::Auto),
                               std::memory_order_release);
    screenOnGameExit_.store(satellite::screen::parseOnGameExit(cfg.onGameExit),
                            std::memory_order_release);
    screenSessionMode_.store(satellite::screen::parseSessionModeKind(cfg.sessionMode),
                             std::memory_order_release);
    {
        const uint32_t seq = physicalDisplayIdSeq_.load(std::memory_order_relaxed);
        physicalDisplayIdSeq_.store(seq + 1U, std::memory_order_release);
        std::atomic_thread_fence(std::memory_order_release);
        std::array<uint64_t, PHYSICAL_DISPLAY_ID_WORDS> words{};
        const size_t copyLen =
            std::min<size_t>(cfg.screenPhysicalDisplayId.size(), PHYSICAL_DISPLAY_ID_MAX_BYTES);
        if (copyLen > 0U) {
            std::memcpy(words.data(), cfg.screenPhysicalDisplayId.data(), copyLen);
        }
        physicalDisplayIdLen_.store(static_cast<uint32_t>(copyLen), std::memory_order_relaxed);
        for (size_t i = 0; i < PHYSICAL_DISPLAY_ID_WORDS; ++i) {
            physicalDisplayIdWords_[i].store(words[i], std::memory_order_relaxed);
        }
        physicalDisplayIdSeq_.store(seq + 2U, std::memory_order_release);
    }
    maxVirtualDisplays_.store(cfg.maxVirtualDisplays, std::memory_order_release);
    autoApproveGuestGamepad_.store(cfg.autoApproveGuestGamepad, std::memory_order_release);
    allowReversePairingWhenWindowClosed_.store(cfg.allowReversePairingWhenWindowClosed,
                                               std::memory_order_release);
}

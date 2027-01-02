// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/config_json.h"
#include "core/config_store.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "test_util.h"

namespace {

using namespace std::chrono_literals;
using satellite::FileNotice;
using satellite::FileState;
using satellite::FileTrouble;
using satellite::isSameConfig;
using satellite::StartFrom;
using Clock = std::chrono::steady_clock;

constexpr int FIRST_VALUE = 1000;
constexpr int BURST_UPDATES = 100;
constexpr auto BURST_STEP = 500us;
constexpr int MAX_BURST_SAVES = 3;
constexpr auto SETTLE_LIMIT = 5s;
constexpr auto SHORT_DEADLINE = 100ms;
constexpr auto SAVE_DELAY = 200ms;
constexpr auto PROMPT_FLUSH = 150ms;
constexpr int READER_THREADS = 4;
constexpr int TORN_WRITES = 20000;
constexpr uint64_t MIN_OVERLAPPING_READS = 2000;
constexpr int WRITER_THREADS = 4;
constexpr int INCREMENTS_PER_WRITER = 500;
constexpr int FAILED_ATTEMPTS = 2;
constexpr int CHANGED_PORT = 4242;

Config counterConfig(int value) {
    Config cfg;
    cfg.udpPort = value;
    cfg.webPort = value;
    return cfg;
}

struct SetCounter {
    int value;

    bool operator()(Config& cfg) const {
        cfg.udpPort = value;
        cfg.webPort = value;
        return true;
    }
};

struct SetAudio {
    bool mic;
    bool speaker;
    bool haptics;
    bool publish;

    bool operator()(Config& cfg) const {
        cfg.controllerAudioMic = mic;
        cfg.controllerAudioSpeaker = speaker;
        cfg.controllerAudioHaptics = haptics;
        return publish;
    }
};

class ReadingMutation {
  public:
    explicit ReadingMutation(ConfigStore& store) : store_(store) {}

    bool operator()(Config& cfg) {
        seen_ = store_.current()->udpPort;
        cfg.udpPort = seen_ + 1;
        return true;
    }

    int seen() const { return seen_; }

  private:
    ConfigStore& store_;
    int seen_ = 0;
};

bool incremented(Config& cfg) {
    cfg.webPort += 1;
    return true;
}

bool unchanged(Config&) { return false; }

void spinUntil(Clock::time_point when) {
    while (Clock::now() < when) std::this_thread::yield();
}

class RecordingLog : public ILogPort {
  public:
    void logMsg(LogLevel level, const std::string&, const std::string&) override {
        std::lock_guard<std::mutex> lk(mtx_);
        levels_.push_back(level);
    }

    int count(LogLevel level) const {
        std::lock_guard<std::mutex> lk(mtx_);
        return static_cast<int>(std::count(levels_.begin(), levels_.end(), level));
    }

  private:
    mutable std::mutex mtx_;
    std::vector<LogLevel> levels_;
};

class Persister {
  public:
    ConfigStore::Persist hook() {
        return [this](const Config& cfg) { return persist(cfg); };
    }

    void failNext(int attempts) {
        std::lock_guard<std::mutex> lk(mtx_);
        failuresLeft_ = attempts;
    }

    void block() {
        std::lock_guard<std::mutex> lk(mtx_);
        blocked_ = true;
    }

    void release() {
        {
            std::lock_guard<std::mutex> lk(mtx_);
            blocked_ = false;
        }
        changed_.notify_all();
    }

    bool waitForCalls(int want) {
        std::unique_lock<std::mutex> lk(mtx_);
        return changed_.wait_for(lk, SETTLE_LIMIT, [this, want] { return calls_ >= want; });
    }

    bool waitForSaves(int want) {
        std::unique_lock<std::mutex> lk(mtx_);
        return changed_.wait_for(lk, SETTLE_LIMIT, [this, want] { return saves_ >= want; });
    }

    int calls() const {
        std::lock_guard<std::mutex> lk(mtx_);
        return calls_;
    }

    int saves() const {
        std::lock_guard<std::mutex> lk(mtx_);
        return saves_;
    }

    int lastSaved() const {
        std::lock_guard<std::mutex> lk(mtx_);
        return lastSaved_;
    }

    int torn() const {
        std::lock_guard<std::mutex> lk(mtx_);
        return torn_;
    }

    int callsHoldingALock() const {
        std::lock_guard<std::mutex> lk(mtx_);
        return holdingALock_;
    }

    int callsOffTheSaverThread() const {
        std::lock_guard<std::mutex> lk(mtx_);
        return offTheSaver_;
    }

  private:
    bool persist(const Config& cfg) {
#ifdef SATELLITE_LOCK_STATS
        const bool holdsALock = !lockstats::heldByThisThread().empty();
        const bool onTheSaver = currentThreadRole() == ThreadRole::ConfigSaver;
#endif
        std::unique_lock<std::mutex> lk(mtx_);
        ++calls_;
#ifdef SATELLITE_LOCK_STATS
        if (holdsALock) ++holdingALock_;
        if (!onTheSaver) ++offTheSaver_;
#endif
        changed_.notify_all();
        changed_.wait(lk, [this] { return !blocked_; });
        if (failuresLeft_ > 0) {
            --failuresLeft_;
            return false;
        }
        ++saves_;
        lastSaved_ = cfg.udpPort;
        if (cfg.udpPort != cfg.webPort) ++torn_;
        changed_.notify_all();
        return true;
    }

    mutable std::mutex mtx_;
    std::condition_variable changed_;
    bool blocked_ = false;
    int failuresLeft_ = 0;
    int calls_ = 0;
    int saves_ = 0;
    int lastSaved_ = 0;
    int torn_ = 0;
    int holdingALock_ = 0;
    int offTheSaver_ = 0;
};

struct ReaderTally {
    std::atomic<uint64_t> reads{0};
    std::atomic<uint64_t> torn{0};
};

void readCounters(ConfigStore& store, const std::atomic<bool>& stop, ReaderTally& tally) {
    while (!stop.load(std::memory_order_acquire)) {
        const std::shared_ptr<const Config> snapshot = store.current();
        tally.reads.fetch_add(1, std::memory_order_relaxed);
        if (snapshot->udpPort != snapshot->webPort) {
            tally.torn.fetch_add(1, std::memory_order_relaxed);
        }
    }
}

int writeCountersWhileRead(ConfigStore& store, const ReaderTally& tally, int count) {
    const Clock::time_point giveUp = Clock::now() + SETTLE_LIMIT;
    int value = 0;
    while ((value < count || tally.reads.load(std::memory_order_relaxed) < MIN_OVERLAPPING_READS) &&
           Clock::now() < giveUp) {
        ++value;
        store.update(SetCounter{value});
    }
    return value;
}

void incrementCounter(ConfigStore& store, int times) {
    for (int i = 0; i < times; ++i) store.update(incremented);
}

void test_anOldSnapshotIsUnchangedByLaterUpdates() {
    TEST("an old snapshot is unchanged by later updates");
    ConfigStore store(counterConfig(FIRST_VALUE), nullptr);
    const std::shared_ptr<const Config> before = store.current();
    const std::shared_ptr<const Config> published = store.update(SetCounter{FIRST_VALUE + 1});
    store.update(SetCounter{FIRST_VALUE + 2});
    EXPECT_EQ(before->udpPort, FIRST_VALUE);
    EXPECT_EQ(before->webPort, FIRST_VALUE);
    EXPECT_EQ(published->udpPort, FIRST_VALUE + 1);
    EXPECT_EQ(published->webPort, FIRST_VALUE + 1);
    EXPECT_EQ(store.current()->udpPort, FIRST_VALUE + 2);
    EXPECT(before != store.current());
    EXPECT(published != store.current());
}

void test_updateReturnsTheSnapshotItPublished() {
    TEST("update returns the snapshot it published, and current serves the same one");
    ConfigStore store(counterConfig(FIRST_VALUE), nullptr);
    const std::shared_ptr<const Config> published = store.update(SetCounter{FIRST_VALUE + 1});
    EXPECT(published == store.current());
    EXPECT_EQ(published->udpPort, FIRST_VALUE + 1);
}

void test_aNoChangeUpdatePublishesAndPersistsNothing() {
    TEST("a no-change update publishes nothing and persists nothing");
    Persister persister;
    ConfigStore store(counterConfig(FIRST_VALUE), persister.hook());
    const std::shared_ptr<const Config> before = store.current();
    const std::shared_ptr<const Config> after = store.update(unchanged);
    EXPECT(after == before);
    EXPECT(store.current() == before);
    EXPECT(store.flush(SETTLE_LIMIT));
    EXPECT_EQ(persister.calls(), 0);

    TEST("a mutate that edits its copy and then declines leaves the snapshot and the policy alone");
    const std::shared_ptr<const Config> declined =
        store.update(SetAudio{false, false, false, false});
    EXPECT(declined == before);
    EXPECT(store.current()->controllerAudioMic);
    EXPECT(store.audioPolicy().mic);
    EXPECT(store.flush(SETTLE_LIMIT));
    EXPECT_EQ(persister.calls(), 0);
}

void test_aMutateMayReadTheStoreItIsUpdating() {
    TEST("a mutate can read the store it is updating without deadlocking");
    ConfigStore store(counterConfig(FIRST_VALUE), nullptr);
    ReadingMutation mutation(store);
    store.update(std::ref(mutation));
    EXPECT_EQ(mutation.seen(), FIRST_VALUE);
    EXPECT_EQ(store.current()->udpPort, FIRST_VALUE + 1);
}

void test_readersNeverSeeATornSnapshot() {
    TEST("readers racing a writer never see a torn snapshot, and nothing torn is persisted");
    Persister persister;
    ConfigStore store(counterConfig(0), persister.hook());
    std::atomic<bool> stop{false};
    ReaderTally tally;
    std::vector<std::thread> readers;
    readers.reserve(READER_THREADS);
    for (int i = 0; i < READER_THREADS; ++i) {
        readers.emplace_back(readCounters, std::ref(store), std::cref(stop), std::ref(tally));
    }
    const int lastValue = writeCountersWhileRead(store, tally, TORN_WRITES);
    stop.store(true, std::memory_order_release);
    for (std::thread& reader : readers) reader.join();
    EXPECT(tally.reads.load() >= MIN_OVERLAPPING_READS);
    EXPECT_EQ(tally.torn.load(), uint64_t{0});
    EXPECT_EQ(store.current()->udpPort, lastValue);
    EXPECT_EQ(store.current()->webPort, lastValue);
    EXPECT(store.flush(SETTLE_LIMIT));
    EXPECT_EQ(persister.torn(), 0);
    EXPECT_EQ(persister.lastSaved(), lastValue);
}

void test_concurrentUpdatesAreNeverLost() {
    TEST("updates from several threads are all applied, none lost to a race");
    ConfigStore store(counterConfig(0), nullptr);
    std::vector<std::thread> writers;
    writers.reserve(WRITER_THREADS);
    for (int i = 0; i < WRITER_THREADS; ++i) {
        writers.emplace_back(incrementCounter, std::ref(store), INCREMENTS_PER_WRITER);
    }
    for (std::thread& writer : writers) writer.join();
    EXPECT_EQ(store.current()->webPort, WRITER_THREADS * INCREMENTS_PER_WRITER);
}

void test_aBurstOfUpdatesIsCoalescedAndTheLastOneWins() {
    TEST("100 updates within 50 ms persist at most three times, the last one the latest");
    Persister persister;
    ConfigStore store(counterConfig(0), persister.hook());
    const Clock::time_point start = Clock::now();
    for (int value = 1; value <= BURST_UPDATES; ++value) {
        store.update(SetCounter{value});
        spinUntil(start + BURST_STEP * value);
    }
    EXPECT(store.flush(SETTLE_LIMIT));
    EXPECT(persister.saves() >= 1);
    EXPECT(persister.saves() <= MAX_BURST_SAVES);
    EXPECT_EQ(persister.lastSaved(), BURST_UPDATES);
    EXPECT_EQ(store.current()->udpPort, BURST_UPDATES);
}

void test_theSaveWaitsForTheBurstToSettleOnItsOwn() {
    TEST("without a flush the latest snapshot is persisted on its own, after the delay");
    Persister persister;
    ConfigStore store(counterConfig(0), persister.hook());
    const Clock::time_point began = Clock::now();
    store.update(SetCounter{FIRST_VALUE});
    EXPECT(persister.waitForSaves(1));
    EXPECT(Clock::now() - began >= SAVE_DELAY - 10ms);
    EXPECT_EQ(persister.lastSaved(), FIRST_VALUE);
    EXPECT_EQ(persister.saves(), 1);
}

void test_flushReturnsOnceTheGenerationBeforeItIsPersisted() {
    TEST("flush returns true at once when nothing is waiting to be persisted");
    Persister persister;
    ConfigStore store(counterConfig(0), persister.hook());
    EXPECT(store.flush(0ms));
    EXPECT_EQ(persister.calls(), 0);

    TEST("flush returns true only after persist ran for what was published before it");
    store.update(SetCounter{FIRST_VALUE + 1});
    EXPECT(store.flush(PROMPT_FLUSH));
    EXPECT_EQ(persister.lastSaved(), FIRST_VALUE + 1);
    EXPECT_EQ(persister.saves(), 1);
}

void test_flushGivesUpAtItsDeadlineWhilePersistIsBlocked() {
    TEST("flush returns false at its deadline while persist is blocked, true once it is let go");
    Persister persister;
    ConfigStore store(counterConfig(0), persister.hook());
    store.update(SetCounter{FIRST_VALUE + 1});
    EXPECT(store.flush(PROMPT_FLUSH));

    persister.block();
    store.update(SetCounter{FIRST_VALUE + 2});
    const Clock::time_point began = Clock::now();
    EXPECT(!store.flush(SHORT_DEADLINE));
    EXPECT(Clock::now() - began >= SHORT_DEADLINE - 10ms);
    EXPECT(persister.waitForCalls(2));
    EXPECT_EQ(persister.lastSaved(), FIRST_VALUE + 1);

    persister.release();
    EXPECT(store.flush(SETTLE_LIMIT));
    EXPECT_EQ(persister.lastSaved(), FIRST_VALUE + 2);
}

void test_anUpdateDuringASlowPersistIsPersistedNext() {
    TEST("an update published while persist is running is persisted by the next pass");
    Persister persister;
    ConfigStore store(counterConfig(0), persister.hook());
    persister.block();
    store.update(SetCounter{FIRST_VALUE + 1});
    EXPECT(!store.flush(SHORT_DEADLINE));
    EXPECT(persister.waitForCalls(1));
    store.update(SetCounter{FIRST_VALUE + 2});
    persister.release();
    EXPECT(store.flush(SETTLE_LIMIT));
    EXPECT_EQ(persister.lastSaved(), FIRST_VALUE + 2);
    EXPECT(persister.saves() <= 2);
}

void test_aFailingPersistIsRetriedAndTheNextSaveCarriesTheLatest() {
    TEST("a failing persist is retried, logged, and the next success carries the latest snapshot");
    RecordingLog log;
    Persister persister;
    persister.failNext(FAILED_ATTEMPTS);
    ConfigStore store(counterConfig(0), persister.hook(), &log);
    store.update(SetCounter{FIRST_VALUE + 1});
    EXPECT(persister.waitForCalls(1));
    EXPECT_EQ(persister.saves(), 0);
    store.update(SetCounter{FIRST_VALUE + 2});
    EXPECT(persister.waitForSaves(1));
    EXPECT(persister.calls() > FAILED_ATTEMPTS);
    EXPECT_EQ(persister.lastSaved(), FIRST_VALUE + 2);
    EXPECT(store.flush(SETTLE_LIMIT));
    EXPECT(log.count(LogLevel::WARN) >= 1);
    EXPECT(log.count(LogLevel::INFO) >= 1);
}

void test_theAudioPolicyFollowsUpdates() {
    TEST("the audio policy read from the store starts from the initial config");
    Config initial;
    initial.controllerAudioSpeaker = false;
    ConfigStore store(initial, nullptr);
    EXPECT(store.audioPolicy().mic);
    EXPECT(!store.audioPolicy().speaker);
    EXPECT(store.audioPolicy().haptics);

    TEST("the audio policy follows every update, one field at a time");
    store.update(SetAudio{false, true, true, true});
    EXPECT(!store.audioPolicy().mic);
    EXPECT(store.audioPolicy().speaker);
    EXPECT(store.audioPolicy().haptics);
    store.update(SetAudio{false, false, true, true});
    EXPECT(!store.audioPolicy().mic);
    EXPECT(!store.audioPolicy().speaker);
    EXPECT(store.audioPolicy().haptics);
    store.update(SetAudio{true, true, false, true});
    EXPECT(store.audioPolicy().mic);
    EXPECT(store.audioPolicy().speaker);
    EXPECT(!store.audioPolicy().haptics);

    TEST("the receive and screen ports follow updates too");
    EXPECT_EQ(store.udpPort(), DEFAULT_UDP_PORT);
    EXPECT_EQ(store.screenPort(), static_cast<uint16_t>(DEFAULT_SCREEN_PORT));
    store.update(SetCounter{CHANGED_PORT});
    EXPECT_EQ(store.udpPort(), CHANGED_PORT);
    store.update([](Config& cfg) {
        cfg.screenPort = CHANGED_PORT + 4;
        return true;
    });
    EXPECT_EQ(store.screenPort(), static_cast<uint16_t>(CHANGED_PORT + 4));
}

void test_stopFlushesThenJoins() {
    TEST("stop persists what is pending before it returns, and nothing is persisted after");
    Persister persister;
    ConfigStore store(counterConfig(0), persister.hook());
    store.update(SetCounter{FIRST_VALUE + 1});
    store.stop();
    EXPECT_EQ(persister.lastSaved(), FIRST_VALUE + 1);
    EXPECT_EQ(persister.saves(), 1);

    store.update(SetCounter{FIRST_VALUE + 2});
    EXPECT(!store.flush(SHORT_DEADLINE));
    EXPECT_EQ(store.current()->udpPort, FIRST_VALUE + 2);
    store.stop();
    EXPECT_EQ(persister.saves(), 1);
}

void test_destroyingTheStoreFlushesIt() {
    TEST("destroying a store persists what is pending");
    Persister persister;
    {
        ConfigStore store(counterConfig(0), persister.hook());
        store.update(SetCounter{FIRST_VALUE + 3});
    }
    EXPECT_EQ(persister.lastSaved(), FIRST_VALUE + 3);
    EXPECT_EQ(persister.saves(), 1);
}

void test_aStopThatCannotPersistGivesUpInsteadOfHanging() {
    TEST("stop gives up on a persist that fails rather than retrying forever");
    RecordingLog log;
    Persister persister;
    persister.failNext(1000);
    ConfigStore store(counterConfig(0), persister.hook(), &log);
    store.update(SetCounter{FIRST_VALUE + 1});
    store.stop();
    EXPECT_EQ(persister.saves(), 0);
    EXPECT(persister.calls() >= 1);
    EXPECT(log.count(LogLevel::WARN) >= 1);
}

// The settings' file, as loading and saving have it from net/config_io.cpp. A test says what a look
// at it finds, lets its disk be full, and writes it as somebody else would.
class StandInFile {
  public:
    explicit StandInFile(LoadedConfig found) { finds(std::move(found)); }

    void finds(LoadedConfig found) {
        const std::lock_guard<std::mutex> lk(mtx_);
        found_ = std::move(found);
        found_.path = "config.json";
        isWrittenSince_ = true;
    }
    void isFull(bool full) {
        const std::lock_guard<std::mutex> lk(mtx_);
        isFull_ = full;
    }

    ConfigStore::Load load() {
        return [this] {
#ifdef SATELLITE_LOCK_STATS
            EXPECT(lockstats::heldByThisThread().empty());
#endif
            const std::lock_guard<std::mutex> lk(mtx_);
            isWrittenSince_ = false;
            return found_;
        };
    }

    ConfigStore::Persist save() {
        return [this](const Config& cfg) {
            const std::lock_guard<std::mutex> lk(mtx_);
            if (!found_.isSettled || isWrittenSince_ || isFull_) return false;
            found_.config = cfg;
            found_.isToBeSaved = false;
            ++saves_;
            return true;
        };
    }

    Config has() const {
        const std::lock_guard<std::mutex> lk(mtx_);
        return found_.config;
    }
    int saves() const {
        const std::lock_guard<std::mutex> lk(mtx_);
        return saves_;
    }

  private:
    mutable std::mutex mtx_;
    LoadedConfig found_;
    bool isWrittenSince_ = false;
    bool isFull_ = false;
    int saves_ = 0;
};

// What loading finds, in the three ways that count for the store.
LoadedConfig readFile(const Config& cfg) {
    LoadedConfig found;
    found.config = cfg;
    found.from = StartFrom::File;
    found.file = FileState::Read;
    found.isSettled = true;
    return found;
}

LoadedConfig heldButForItsCopy(const Config& copy) {
    LoadedConfig found;
    found.config = copy;
    found.from = StartFrom::Copy;
    found.file = FileState::Unreadable;
    return found;
}

LoadedConfig heldWithItsCopy() {
    LoadedConfig found;
    found.file = FileState::Unreadable;
    return found;
}

template <typename Condition> bool comesTrue(const Condition& condition) {
    const Clock::time_point giveUp = Clock::now() + SETTLE_LIMIT;
    while (!condition()) {
        if (Clock::now() > giveUp) return false;
        std::this_thread::sleep_for(5ms);
    }
    return true;
}

bool tells(const ConfigStore& store, const std::vector<FileTrouble>& wanted) {
    const std::vector<FileNotice> told = store.notices();
    return std::ranges::equal(told, wanted, {}, &FileNotice::trouble);
}

Config withDevice(int udpPort, const std::string& id) {
    Config cfg = counterConfig(udpPort);
    PairedDevice device;
    device.id = id;
    cfg.pairedDevices.push_back(device);
    return cfg;
}

// What the callbacks were given, in their order.
struct CallbackLog {
    void listenTo(ConfigStore& store) {
        store.setChangeCallback([this] { ++changes; });
        store.setTakenOverCallback([this, &store](const Config& before) {
#ifdef SATELLITE_LOCK_STATS
            EXPECT(lockstats::heldByThisThread().empty());
#endif
            takenOverFrom = before.udpPort;
            takenOverTo = store.current()->udpPort;
            ++takeOvers;
        });
    }

    std::atomic<int> changes{0};
    std::atomic<int> takeOvers{0};
    std::atomic<int> takenOverFrom{0};
    std::atomic<int> takenOverTo{0};
};

void test_whatAStartTells() {
    struct Row {
        StartFrom from;
        FileState file;
        bool isSettled;
        std::optional<FileTrouble> told;
    };
    const Row rows[] = {
        {StartFrom::File, FileState::Read, true, std::nullopt},
        {StartFrom::Nothing, FileState::Absent, true, std::nullopt}, // the first start
        {StartFrom::Copy, FileState::Absent, true, FileTrouble::SettingsGone},
        {StartFrom::Copy, FileState::Damaged, true, FileTrouble::SettingsFromCopy},
        {StartFrom::Nothing, FileState::Damaged, true, FileTrouble::SettingsLost},
        {StartFrom::Copy, FileState::Unreadable, false, FileTrouble::SettingsUnsaved},
        {StartFrom::Copy, FileState::Damaged, false, FileTrouble::SettingsUnsaved},
        {StartFrom::Nothing, FileState::Unreadable, false, FileTrouble::SettingsUnread},
        {StartFrom::Nothing, FileState::Absent, false, FileTrouble::SettingsUnread},
        {StartFrom::Nothing, FileState::Damaged, false, FileTrouble::SettingsUnread},
    };
    TEST("each way a start can find the settings says what the person has to know of it");
    for (const Row& row : rows) {
        LoadedConfig found;
        found.from = row.from;
        found.file = row.file;
        found.isSettled = row.isSettled;
        found.path = "where it is";
        const std::optional<FileNotice> notice = found.notice();
        EXPECT_EQ(notice.has_value(), row.told.has_value());
        if (notice && row.told) EXPECT(*notice == (FileNotice{*row.told, "where it is"}));
        EXPECT_EQ(found.isKnown(), row.told != FileTrouble::SettingsUnread);
    }
}

void test_aFileThatIsLetGoOfWithinAMoment() {
    TEST("a file that is held for a moment: the store waits for it, and nobody hears of it");
    RecordingLog log;
    StandInFile file(heldWithItsCopy());
    std::thread letsGo([&file] {
        std::this_thread::sleep_for(70ms);
        file.finds(readFile(counterConfig(FIRST_VALUE)));
    });
    const Clock::time_point began = Clock::now();
    ConfigStore store(file.load(), file.save(), &log);
    EXPECT(Clock::now() - began < 1s);
    letsGo.join();
    EXPECT_EQ(store.current()->udpPort, FIRST_VALUE);
    EXPECT(store.isKnown() && store.notices().empty());
    EXPECT_EQ(log.count(LogLevel::WARN), 0);
    store.stop();
    EXPECT_EQ(file.saves(), 0);
}

void test_settingsThatNobodyCanRead() {
    TEST("neither the file nor its copy can be read: the store says so, and has the defaults");
    RecordingLog log;
    StandInFile file(heldWithItsCopy());
    const Clock::time_point began = Clock::now();
    ConfigStore store(file.load(), file.save(), &log);
    EXPECT(Clock::now() - began < 1s);
    CallbackLog heard;
    heard.listenTo(store);
    EXPECT(!store.isKnown());
    EXPECT(tells(store, {FileTrouble::SettingsUnread}));
    EXPECT_EQ(log.count(LogLevel::WARN), 1);
    EXPECT_EQ(store.current()->udpPort, DEFAULT_UDP_PORT);

    TEST("a change is in use, and not saved");
    store.update(SetAudio{false, true, true, true});
    EXPECT(!store.audioPolicy().mic);
    EXPECT(!store.flush(SHORT_DEADLINE));
    EXPECT_EQ(file.saves(), 0);

    TEST("once the file can be read its settings are in use, with the change on top, and that is "
         "saved");
    const int heardBefore = heard.changes;
    file.finds(readFile(withDevice(FIRST_VALUE, "paired long ago")));
    EXPECT(comesTrue([&] { return file.saves() > 0; }));
    EXPECT(store.isKnown());
    EXPECT_EQ(store.udpPort(), FIRST_VALUE);
    EXPECT_EQ(store.current()->pairedDevices.size(), size_t{1});
    EXPECT(!store.audioPolicy().mic);
    EXPECT(isSameConfig(file.has(), *store.current()));
    EXPECT(comesTrue([&] { return store.notices().empty(); }));

    TEST("and whoever listens hears of it, with what was in use before");
    EXPECT(heard.changes > heardBefore);
    EXPECT_EQ(heard.takeOvers.load(), 1);
    EXPECT_EQ(heard.takenOverFrom.load(), DEFAULT_UDP_PORT);
    EXPECT_EQ(heard.takenOverTo.load(), FIRST_VALUE);
}

void test_settingsFromTheCopy() {
    TEST("the copy can be read: it is in use, and nothing is saved");
    StandInFile file(heldButForItsCopy(withDevice(FIRST_VALUE, "paired long ago")));
    ConfigStore store(file.load(), file.save());
    CallbackLog heard;
    heard.listenTo(store);
    EXPECT(store.isKnown());
    EXPECT(tells(store, {FileTrouble::SettingsUnsaved}));
    EXPECT_EQ(store.udpPort(), FIRST_VALUE);
    store.update(SetAudio{false, true, true, true});
    EXPECT(!store.flush(SHORT_DEADLINE));
    EXPECT_EQ(file.saves(), 0);

    TEST("once the file can be read, and has the same, the change is saved and nobody is bothered");
    file.finds(readFile(withDevice(FIRST_VALUE, "paired long ago")));
    EXPECT(comesTrue([&] { return file.saves() == 1; }));
    EXPECT(!file.has().controllerAudioMic);
    EXPECT(comesTrue([&] { return store.notices().empty(); }));
    EXPECT_EQ(heard.takeOvers.load(), 0);
}

void test_aFileThatHasMoreThanItsCopy() {
    TEST("where the file has other settings than its copy had, they are taken over");
    StandInFile file(heldButForItsCopy(counterConfig(FIRST_VALUE)));
    ConfigStore store(file.load(), file.save());
    CallbackLog heard;
    heard.listenTo(store);
    file.finds(readFile(withDevice(CHANGED_PORT, "paired since")));
    EXPECT(comesTrue([&] { return heard.takeOvers == 1; }));
    EXPECT_EQ(heard.takenOverFrom.load(), FIRST_VALUE);
    EXPECT_EQ(heard.takenOverTo.load(), CHANGED_PORT);
    EXPECT_EQ(store.current()->pairedDevices.size(), size_t{1});

    TEST("and without a change there is nothing to save");
    store.stop();
    EXPECT_EQ(file.saves(), 0);
}

void test_aFileThatTurnsOutDamaged() {
    TEST("where the file turns out to be damaged, whoever listens hears of it, though the copy's "
         "settings stay in use");
    StandInFile file(heldButForItsCopy(counterConfig(FIRST_VALUE)));
    ConfigStore store(file.load(), file.save());
    CallbackLog heard;
    heard.listenTo(store);
    EXPECT(tells(store, {FileTrouble::SettingsUnsaved}));
    LoadedConfig damaged = readFile(counterConfig(FIRST_VALUE));
    damaged.from = StartFrom::Copy;
    damaged.file = FileState::Damaged;
    file.finds(damaged);
    EXPECT(comesTrue([&] { return heard.changes > 0; }));
    EXPECT(tells(store, {FileTrouble::SettingsFromCopy}));
    EXPECT_EQ(heard.takeOvers.load(), 0);
    TEST("where the file becomes damaged after a clean start, whoever listens still hears of it");
    StandInFile clean(readFile(counterConfig(FIRST_VALUE)));
    ConfigStore running(clean.load(), clean.save());
    CallbackLog heardLater;
    heardLater.listenTo(running);
    EXPECT(running.notices().empty());
    LoadedConfig midRunDamage = readFile(counterConfig(FIRST_VALUE));
    midRunDamage.from = StartFrom::Copy;
    midRunDamage.file = FileState::Damaged;
    clean.finds(midRunDamage);
    running.update(SetCounter{FIRST_VALUE + 1});
    EXPECT(running.flush(SETTLE_LIMIT));
    EXPECT(tells(running, {FileTrouble::SettingsFromCopy}));
    EXPECT(heardLater.changes > 0);
}

void test_aFileThatSomebodyElseWrites() {
    TEST("what somebody else has written since is not lost in the next save, and neither is the "
         "change");
    StandInFile file(readFile(counterConfig(FIRST_VALUE)));
    ConfigStore store(file.load(), file.save());
    file.finds(readFile(withDevice(CHANGED_PORT, "paired elsewhere")));
    store.update(SetAudio{false, true, true, true});
    EXPECT(store.flush(SETTLE_LIMIT));
    EXPECT_EQ(file.has().udpPort, CHANGED_PORT);
    EXPECT_EQ(file.has().pairedDevices.size(), size_t{1});
    EXPECT(!file.has().controllerAudioMic);
    EXPECT(isSameConfig(file.has(), *store.current()));
    EXPECT(store.notices().empty());
}

void test_savesThatFailForLong() {
    TEST("a save that fails for more than a moment is worth a word, and the word ends with it");
    StandInFile file(readFile(counterConfig(FIRST_VALUE)));
    ConfigStore store(file.load(), file.save());
    CallbackLog heard;
    heard.listenTo(store);
    file.isFull(true);
    store.update(SetCounter{FIRST_VALUE + 1});
    EXPECT(!store.flush(SHORT_DEADLINE));
    EXPECT(store.notices().empty());
    const int changes = heard.changes;
    EXPECT(comesTrue([&] { return tells(store, {FileTrouble::SettingsUnsaved}); }));
    EXPECT(comesTrue([&] { return heard.changes > changes; }));
    file.isFull(false);
    EXPECT(store.flush(SETTLE_LIMIT));
    EXPECT_EQ(file.has().udpPort, FIRST_VALUE + 1);
    EXPECT(comesTrue([&] { return store.notices().empty(); }));
    EXPECT_EQ(heard.takeOvers.load(), 0);
}

void test_whatHasHappenedStaysTold() {
    TEST("that the file was damaged is told for as long as the program runs, whatever comes after");
    LoadedConfig damaged = readFile(counterConfig(FIRST_VALUE));
    damaged.from = StartFrom::Copy;
    damaged.file = FileState::Damaged;
    StandInFile file(damaged);
    ConfigStore store(file.load(), file.save());
    EXPECT(tells(store, {FileTrouble::SettingsFromCopy}));
    file.finds(readFile(counterConfig(FIRST_VALUE)));
    store.update(SetCounter{FIRST_VALUE + 1});
    EXPECT(store.flush(SETTLE_LIMIT));
    EXPECT(tells(store, {FileTrouble::SettingsFromCopy}));
}

void test_settingsThatHaveMoreThanTheFile() {
    TEST("what loading added to the settings is saved without anybody changing them");
    LoadedConfig found = readFile(counterConfig(FIRST_VALUE));
    found.isToBeSaved = true;
    StandInFile file(found);
    ConfigStore store(file.load(), file.save());
    EXPECT(comesTrue([&] { return file.saves() == 1; }));
}

void test_stopWhileTheFileIsHeld() {
    TEST("a stop does not wait for a file that cannot be read");
    StandInFile file(heldWithItsCopy());
    ConfigStore store(file.load(), file.save());
    store.update(SetCounter{FIRST_VALUE});
    const Clock::time_point began = Clock::now();
    store.stop();
    EXPECT(Clock::now() - began < 1s);
    EXPECT_EQ(file.saves(), 0);

    TEST("but tries once more, and keeps what was changed if it can be read by then");
    StandInFile free(heldWithItsCopy());
    ConfigStore last(free.load(), free.save());
    last.update(SetAudio{false, true, true, true});
    free.finds(readFile(withDevice(FIRST_VALUE, "paired long ago")));
    last.stop();
    EXPECT_EQ(free.has().udpPort, FIRST_VALUE);
    EXPECT_EQ(free.has().pairedDevices.size(), size_t{1});
    EXPECT(!free.has().controllerAudioMic);
}

#ifdef SATELLITE_LOCK_STATS

std::set<std::string> locksTakenByReceive() {
    std::set<std::string> names;
    for (const lockstats::LockStats& lock : lockstats::snapshot().locks) {
        if (lock.role(ThreadRole::Receive).touched()) names.insert(lock.name);
    }
    return names;
}

void test_persistRunsOnTheSaverThreadHoldingNoLock() {
    TEST("persist runs on the saver thread with no lock held");
    Persister persister;
    ConfigStore store(counterConfig(0), persister.hook());
    store.update(SetCounter{FIRST_VALUE + 1});
    store.update(SetCounter{FIRST_VALUE + 2});
    EXPECT(store.flush(SETTLE_LIMIT));
    EXPECT(persister.calls() >= 1);
    EXPECT_EQ(persister.callsHoldingALock(), 0);
    EXPECT_EQ(persister.callsOffTheSaverThread(), 0);
}

void test_theHotFieldsTakeNoLockAndASnapshotTakesOnlyTheSnapshotLock() {
    TEST("the audio policy and the port take no lock, and a snapshot only the snapshot lock");
    ConfigStore store(Config{}, nullptr);
    lockstats::reset();
    {
        ScopedThreadRole role(ThreadRole::Receive);
        const ControllerAudioPolicy policy = store.audioPolicy();
        const int port = store.udpPort();
        const uint16_t screenPort = store.screenPort();
        const bool allowScreen = store.allowScreen();
        const auto strategy = store.screenDisplayStrategy();
        const bool matchClient = store.screenMatchClientMode();
        const auto mult = store.screenRefreshMultiplier();
        const bool blank = store.screenBlankPhysicalMonitors();
        const auto hdr = store.screenHdrMode();
        const auto soundStrat = store.screenSoundStrategy();
        EXPECT(policy.mic);
        EXPECT_EQ(port, DEFAULT_UDP_PORT);
        EXPECT_EQ(screenPort, static_cast<uint16_t>(DEFAULT_SCREEN_PORT));
        EXPECT(!allowScreen);
        EXPECT(strategy == satellite::screen::DisplayStrategy::Auto);
        EXPECT(matchClient);
        EXPECT(mult == satellite::screen::RefreshMultiplier::X2);
        EXPECT(!blank);
        EXPECT(hdr == satellite::screen::HdrMode::Auto);
        EXPECT(soundStrat == satellite::screen::SoundStrategy::Auto);
    }
    EXPECT(locksTakenByReceive().empty());
    store.update([](Config& cfg) {
        cfg.screenDisplayStrategy = "virtual_capture";
        cfg.screenMatchClientMode = false;
        cfg.screenRefreshMultiplier = "4x";
        cfg.screenBlankPhysicalMonitors = true;
        cfg.screenHdrMode = "hdr10";
        cfg.screenSoundStrategy = "virtual_sink";
        return true;
    });
    EXPECT(store.screenDisplayStrategy() == satellite::screen::DisplayStrategy::VirtualCapture);
    EXPECT(!store.screenMatchClientMode());
    EXPECT(store.screenRefreshMultiplier() == satellite::screen::RefreshMultiplier::X4);
    EXPECT(store.screenBlankPhysicalMonitors());
    EXPECT(store.screenHdrMode() == satellite::screen::HdrMode::Hdr10);
    EXPECT(store.screenSoundStrategy() == satellite::screen::SoundStrategy::VirtualSink);
    {
        ScopedThreadRole role(ThreadRole::Receive);
        const std::shared_ptr<const Config> snapshot = store.current();
        EXPECT_EQ(snapshot->udpPort, DEFAULT_UDP_PORT);
    }
    EXPECT(locksTakenByReceive() == std::set<std::string>{"config.snapshot"});
}

#endif

} // namespace

int main() {
    return satellite::test::runMain("test_config_store", [] {
        test_anOldSnapshotIsUnchangedByLaterUpdates();
        test_updateReturnsTheSnapshotItPublished();
        test_aNoChangeUpdatePublishesAndPersistsNothing();
        test_aMutateMayReadTheStoreItIsUpdating();
        test_readersNeverSeeATornSnapshot();
        test_concurrentUpdatesAreNeverLost();
        test_aBurstOfUpdatesIsCoalescedAndTheLastOneWins();
        test_theSaveWaitsForTheBurstToSettleOnItsOwn();
        test_flushReturnsOnceTheGenerationBeforeItIsPersisted();
        test_flushGivesUpAtItsDeadlineWhilePersistIsBlocked();
        test_anUpdateDuringASlowPersistIsPersistedNext();
        test_aFailingPersistIsRetriedAndTheNextSaveCarriesTheLatest();
        test_theAudioPolicyFollowsUpdates();
        test_stopFlushesThenJoins();
        test_destroyingTheStoreFlushesIt();
        test_aStopThatCannotPersistGivesUpInsteadOfHanging();
        test_whatAStartTells();
        test_aFileThatIsLetGoOfWithinAMoment();
        test_settingsThatNobodyCanRead();
        test_settingsFromTheCopy();
        test_aFileThatHasMoreThanItsCopy();
        test_aFileThatTurnsOutDamaged();
        test_aFileThatSomebodyElseWrites();
        test_savesThatFailForLong();
        test_whatHasHappenedStaysTold();
        test_settingsThatHaveMoreThanTheFile();
        test_stopWhileTheFileIsHeld();
#ifdef SATELLITE_LOCK_STATS
        test_persistRunsOnTheSaverThreadHoldingNoLock();
        test_theHotFieldsTakeNoLockAndASnapshotTakesOnlyTheSnapshotLock();
#endif
    });
}

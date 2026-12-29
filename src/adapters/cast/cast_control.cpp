// SPDX-License-Identifier: LGPL-3.0-or-later
#include "adapters/cast/cast_control.h"

#include "net/cast_visit.h"

#include <algorithm>
#include <chrono>
#include <random>
#include <set>
#include <utility>

namespace satellite::cast {

using screen::CastEnding;
using screen::CastRef;
using screen::CastSearch;
using screen::EndReason;

namespace {

// A receiver that is stopped is gone within two seconds, or is not waited for.
constexpr TimeMs CLOSE_LIMIT = 2500;
constexpr uint32_t SENDER_NUMBERS = 1'000'000; // as many as Chrome draws from

TimeMs timeNow() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               net::SocketWait::Clock::now().time_since_epoch())
        .count();
}
std::optional<net::SocketWait::Clock::time_point> timeOf(TimeMs at) {
    if (at == NEVER) return std::nullopt;
    return net::SocketWait::Clock::time_point(std::chrono::milliseconds(at));
}

uint32_t randomNumber() { return std::random_device{}(); }

} // namespace

// What the thread has in hand while it runs.
class CastControl::Duty {
  public:
    explicit Duty(CastControl& owner)
        : owner_(owner), host_{owner.setup_.anchors, *owner.setup_.media, owner.setup_.wallClockS},
          sender_("sender-" + std::to_string(randomNumber() % SENDER_NUMBERS)),
          searcher_(owner.setup_.search, randomNumber()) {}

    // False once it is closed and nothing is left open.
    bool goOn();
    void sleep();

  private:
    struct Visit {
        Visit(CastRef device, const AnnouncedDevice& where, const Duty& duty)
            : at(device, where, duty.host_, duty.sender_, duty.owner_.setup_.maxReconnectRetries) {}
        CastVisit at;
        uint32_t play = 0; // the picture that is wanted there
    };

    void follow(const Orders& orders);
    void follow(const Order& order);
    void play(const Order& order);
    void close();
    void lookAround();
    void noteEnds(CastRef device, Visit& visit);
    void report();

    CastControl& owner_;
    const VisitHost host_;
    const std::string sender_;
    CastSearcher searcher_;
    std::vector<screen::CastDevice> around_;
    std::map<CastRef, Visit> visits_;
    std::vector<CastEnding> endings_;
    TimeMs now_ = 0;
    TimeMs closeBy_ = NEVER;
};

bool CastControl::Duty::goOn() {
    now_ = timeNow();
    follow(owner_.takeOrders());
    searcher_.goOn(now_, !visits_.empty());
    lookAround();
    for (auto& [device, visit] : visits_) {
        visit.at.goOn(now_);
        noteEnds(device, visit);
    }
    std::erase_if(visits_, [](const auto& entry) { return entry.second.at.isOver(); });
    report();
    return closeBy_ == NEVER || (!visits_.empty() && now_ < closeBy_);
}

void CastControl::Duty::sleep() {
    TimeMs until = std::min(searcher_.wakeAt(), closeBy_);
    std::vector<net::SocketWatch> watched;
    if (const auto watch = searcher_.watch()) watched.push_back(*watch);
    for (const auto& [device, visit] : visits_) {
        if (visit.at.hasPending()) return;
        until = std::min(until, visit.at.wakeAt());
        if (const auto watch = visit.at.watch()) watched.push_back(*watch);
    }
    blockingRegion("cast.wait");
    owner_.wait_.wait(watched, timeOf(until));
}

void CastControl::Duty::follow(const Orders& orders) {
    if (orders.search) searcher_.askedFor(now_);
    for (const Order& order : orders.list) follow(order);
    if (orders.close) close();
}

void CastControl::Duty::follow(const Order& order) {
    if (std::holds_alternative<PlayAsked>(order.event)) {
        play(order);
        return;
    }
    const auto visit = visits_.find(order.device);
    if (visit == visits_.end()) return; // it is over, and so is what this is about
    visit->second.at.tell(order.event, now_);
    noteEnds(order.device, visit->second);
}

void CastControl::Duty::play(const Order& order) {
    const AnnouncedDevice* const where = owner_.roster_.find(order.device);
    if (where == nullptr) {
        endings_.push_back({order.device, order.play, EndReason::ViewerLost,
                            CastTrouble::Unreachable, troubleText(CastTrouble::Unreachable)});
        return;
    }
    Visit& visit = visits_.try_emplace(order.device, order.device, *where, *this).first->second;
    visit.play = order.play;
    visit.at.tell(order.event, now_);
    noteEnds(order.device, visit);
}

void CastControl::Duty::close() {
    closeBy_ = now_ + CLOSE_LIMIT;
    for (auto& [device, visit] : visits_) {
        visit.at.tell(StopAsked{false, StopReason::Stopped}, now_);
    }
}

void CastControl::Duty::lookAround() {
    std::set<CastRef> inUse;
    for (const auto& [device, visit] : visits_) inUse.insert(device);
    around_ = owner_.roster_.meet(searcher_.devices(), inUse);
    for (auto& [device, visit] : visits_) {
        if (const auto* const where = owner_.roster_.find(device)) visit.at.isAt(*where);
    }
}

void CastControl::Duty::noteEnds(CastRef device, Visit& visit) {
    for (const ReportEnd& end : visit.at.takeEnds()) {
        endings_.push_back({device, visit.play, end.reason, end.trouble, end.why});
    }
}

void CastControl::Duty::report() {
    Report report{{searcher_.isLooking(), around_, searcher_.isBlocked()}, {}};
    for (const auto& [device, visit] : visits_) {
        const CastSession& session = visit.at.session();
        if (session.standing() == CastStanding::Off) continue;
        report.pictures[device] = {session.standing(), session.display(), session.figures(),
                                   std::nullopt};
    }
    owner_.publish(std::move(report));
    for (const CastEnding& ending : std::exchange(endings_, {})) owner_.failed_(ending);
}

// -------------------------------------------------------------------------------------

CastControl::CastControl(CastControlSetup setup)
    : setup_(std::move(setup)), roster_(setup_.machineId) {
    setup_.media->listen(this);
}

CastControl::~CastControl() {
    close();
    setup_.media->listen(nullptr);
}

CastSearch CastControl::search() {
    begin();
    CastSearch out;
    {
        const std::lock_guard lock(mutex_);
        orders_.search = true;
        out = report_.search;
    }
    wait_.wake();
    out.searching = !out.blocked;
    return out;
}

CastSearch CastControl::found() const {
    const std::lock_guard lock(mutex_);
    return report_.search;
}

void CastControl::start(CastRef device, uint32_t play, bool sound) {
    startWith(device, play, sound, StreamOverlayMode::Off, std::nullopt, true, std::nullopt);
}
void CastControl::startWith(CastRef device, uint32_t play, bool sound, StreamOverlayMode overlay,
                            std::optional<screen::CaptureStrategy> captureStrategy,
                            bool hostSoundCapable, const std::optional<LaunchAppInfo>& app,
                            std::optional<uint32_t> viewerCount) {
    begin();
    post({device, PlayAsked{sound, overlay, captureStrategy, hostSoundCapable, app, viewerCount},
          play});
}
void CastControl::setSound(CastRef device, bool sound) { post({device, SoundAsked{sound}}); }
void CastControl::setOverlay(CastRef device, StreamOverlayMode overlay) {
    post({device, OverlayAsked{overlay}});
}
void CastControl::prepareApp(CastRef device, const LaunchAppInfo& app) {
    post({device, AppPrepareAsked{app}});
}
void CastControl::sendNotice(CastRef device, const std::string& kind, const std::string& text,
                             uint32_t /*durationMs*/, std::optional<uint32_t> viewerCount) {
    post({device, NoticeAsked{kind, text, viewerCount}});
}
void CastControl::stop(CastRef device, EndReason reason) {
    const StopReason stopReason = stopReasonFor(reason);
    post({device, StopAsked{stopReason == StopReason::Failed, stopReason}});
}

std::optional<screen::CastPicture> CastControl::picture(CastRef device) const {
    const std::lock_guard lock(mutex_);
    const auto picture = report_.pictures.find(device);
    if (picture == report_.pictures.end()) return std::nullopt;
    return picture->second;
}

void CastControl::answer(CastRef device, std::string stream, std::string sdp) {
    post({device, StreamAnswered{std::move(stream), std::move(sdp)}});
}
void CastControl::addCandidate(CastRef device, std::string stream, IceCandidate candidate) {
    post({device, CandidateFound{std::move(stream), std::move(candidate)}});
}
void CastControl::loseStream(CastRef device, std::string stream) {
    post({device, StreamBroken{std::move(stream)}});
}

void CastControl::begin() {
    if (thread_.joinable()) return;
    {
        const std::lock_guard lock(mutex_);
        running_ = true;
    }
    thread_ = std::thread([this] { run(); });
}

void CastControl::run() {
    const ScopedThreadRole role(ThreadRole::CastControl);
    Duty duty(*this);
    while (duty.goOn()) {
        duty.sleep();
        turns_.fetch_add(1, std::memory_order_relaxed);
    }
}

void CastControl::close() {
    if (!thread_.joinable()) return;
    {
        const std::lock_guard lock(mutex_);
        orders_.close = true;
    }
    wait_.wake();
    blockingRegion("thread.join");
    thread_.join();
    const std::lock_guard lock(mutex_);
    running_ = false;
    orders_ = {};
    report_ = {};
}

void CastControl::post(Order order) {
    {
        const std::lock_guard lock(mutex_);
        if (!running_) return; // and so nothing is open that it could be about
        orders_.list.push_back(std::move(order));
    }
    wait_.wake();
}

CastControl::Orders CastControl::takeOrders() {
    const std::lock_guard lock(mutex_);
    return std::exchange(orders_, {});
}

void CastControl::publish(Report report) {
    {
        const std::lock_guard lock(mutex_);
        if (report == report_) return;
        report_ = std::move(report);
    }
    changed_();
}

} // namespace satellite::cast

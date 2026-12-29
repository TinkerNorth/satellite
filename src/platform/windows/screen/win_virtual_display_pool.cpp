// SPDX-License-Identifier: LGPL-3.0-or-later

#ifdef _WIN32

#include "platform/windows/screen/win_virtual_display_pool.h"

#include "platform/windows/screen/win_display_enum.h"
#include "platform/windows/screen/win_dll_loader.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <random>

namespace satellite::screen::win {

namespace {

constexpr DWORD IOCTL_TIMEOUT_MS = 6'000U;
constexpr uint32_t LEASE_TIMEOUT_MS = 30'000U;
constexpr uint32_t LEASE_FEED_INTERVAL_MS = 10'000U;

void fillRandomBytes(void* dst, size_t len) noexcept {
    using RtlGenRandomFn = BOOLEAN(NTAPI*)(PVOID, ULONG);
    static const RtlGenRandomFn rtlGenRandom = []() noexcept -> RtlGenRandomFn {
        HMODULE mod = GetModuleHandleW(L"advapi32.dll");
        if (mod == nullptr) {
            mod = LoadLibraryExW(L"advapi32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        }
        return procAddress<RtlGenRandomFn>(mod, "SystemFunction036");
    }();
    if (rtlGenRandom != nullptr && rtlGenRandom(dst, static_cast<ULONG>(len)) != 0) return;
    std::random_device rd;
    auto* bytes = static_cast<uint8_t*>(dst);
    for (size_t i = 0; i < len; ++i) bytes[i] = static_cast<uint8_t>(rd());
}

uint64_t randomNonZero64() noexcept {
    uint64_t v = 0ULL;
    while (v == 0ULL) fillRandomBytes(&v, sizeof(v));
    return v;
}

void fillEdidName(std::array<char, satdisplay::NAME_BYTES>& dst, std::string_view label,
                  uint8_t slot) noexcept {
    dst.fill('\0');
    std::string text;
    if (!label.empty()) {
        for (char c : label) {
            if (text.size() >= satdisplay::NAME_CHARS) break;
            if (c >= 0x20 && c <= 0x7e) text.push_back(c);
        }
    }
    while (!text.empty() && text.front() == ' ') text.erase(text.begin());
    while (!text.empty() && text.back() == ' ') text.pop_back();
    if (text.empty()) text = "Satellite" + std::to_string(std::max<uint8_t>(slot, 1U));
    if (text.size() > satdisplay::NAME_CHARS) text.resize(satdisplay::NAME_CHARS);
    std::copy(text.begin(), text.end(), dst.begin());
}

satdisplay::CreateRequest makeCreateRequest(const VirtualDisplayAcquireSpec& spec, uint64_t leaseId,
                                            uint64_t stableDisplayId,
                                            const satdisplay::Capability& capability) {
    satdisplay::CreateRequest req{};
    req.api = satdisplay::API_NAMESPACE;
    req.leaseId = leaseId;
    req.displayId = stableDisplayId;
    req.capability = capability;
    req.leaseTimeoutMs = LEASE_TIMEOUT_MS;
    req.flags = 0U;
    if (spec.hdr10 || spec.mode.hdr10) req.flags |= satdisplay::CREATE_FLAG_HDR10;
    if (spec.wideColor) req.flags |= satdisplay::CREATE_FLAG_WIDE_COLOR;
    req.widthMillimetres = satdisplay::DEFAULT_WIDTH_MILLIMETRES;
    req.heightMillimetres = satdisplay::DEFAULT_HEIGHT_MILLIMETRES;
    fillEdidName(req.name, spec.label, spec.clientIdentitySlot);

    const uint32_t w = std::clamp(spec.mode.width, satdisplay::MIN_WIDTH, satdisplay::MAX_WIDTH);
    const uint32_t h = std::clamp(spec.mode.height, satdisplay::MIN_HEIGHT, satdisplay::MAX_HEIGHT);
    const uint32_t hz = std::clamp(std::max(spec.mode.virtualRefreshHz, 60U), 30U, 480U);
    const auto addMode = [&](uint32_t mw, uint32_t mh, uint32_t mhz) {
        if (req.modeCount >= satdisplay::MAX_MODES) return;
        const satdisplay::WireMode cand{mw, mh, mhz * 1000U};
        for (uint32_t i = 0; i < req.modeCount; ++i) {
            if (req.modes[i] == cand) return;
        }
        req.modes[req.modeCount++] = cand;
    };
    addMode(w, h, hz);
    if (hz != 60U) addMode(w, h, 60U);
    addMode(1920U, 1080U, 60U);
    addMode(2560U, 1440U, 60U);
    addMode(3840U, 2160U, 60U);
    return req;
}

} // namespace

WinVirtualDisplayPool::WinVirtualDisplayPool(uint32_t configuredMaxDisplays)
    : maxDisplays_(std::clamp(configuredMaxDisplays, 1U, satdisplay::MAX_DISPLAYS)) {}

WinVirtualDisplayPool::~WinVirtualDisplayPool() {
    stopLeaseKeeper();
    std::vector<Entry> toRelease;
    bool releaseThirdParty = false;
    {
        const std::lock_guard<TrackedMutex> lock(mtx_);
        for (const auto& [h, e] : entries_) toRelease.push_back(e);
        entries_.clear();
        compatHandle_ = INVALID_VIRTUAL_DISPLAY_HANDLE;
        releaseThirdParty = thirdPartyActive_;
        thirdPartyActive_ = false;
    }
    if (auto dev = satdisplay::ControlDevice::open()) {
        for (const Entry& e : toRelease) {
            if (!e.isSatdisplay) continue;
            satdisplay::ReleaseRequest rel{};
            rel.leaseId = e.leaseId;
            (void)dev->release(rel, 2000U);
        }
    }
    if (releaseThirdParty) thirdParty_.stop();
}

VirtualDisplayDriverInfo WinVirtualDisplayPool::probeDriver() {
    // 1. Direct user-mode IOCTL_VERSION probe against SatelliteDisplay.dll.
    if (auto dev = satdisplay::ControlDevice::open()) {
        const auto res = dev->version(1500U);
        if (res.ok() && res.reply.header.status == satdisplay::wire(satdisplay::ReplyStatus::Ok)) {
            VirtualDisplayDriverInfo info;
            info.id = VirtualDisplayDriverId::Satellite;
            info.installed = true;
            info.version =
                std::to_string(res.reply.major) + "." + std::to_string(res.reply.minor) + ".0";
            info.bundledVersion = "1.2.0";
            // Honest 6-state version comparison against bundled Protocol 1.2 (RES-3 / ERR-WIRE-10).
            if (res.reply.healthy == 0U) {
                info.versionState = DriverVersionState::Unhealthy;
            } else if (res.reply.major < satdisplay::PROTOCOL_MAJOR ||
                       (res.reply.major == satdisplay::PROTOCOL_MAJOR &&
                        res.reply.minor < satdisplay::PROTOCOL_MINOR)) {
                info.versionState = DriverVersionState::Outdated;
            } else if (res.reply.major > satdisplay::PROTOCOL_MAJOR ||
                       (res.reply.major == satdisplay::PROTOCOL_MAJOR &&
                        res.reply.minor > satdisplay::PROTOCOL_MINOR)) {
                info.versionState = DriverVersionState::Newer;
            } else {
                info.versionState = DriverVersionState::Current;
            }
            // Phase B driver pushes GPU frames via FrameRing; encoding runs in satellite.exe.
            info.inDriverEncode = false;
            info.maxRefreshHz = 480U;
            info.maxDisplays = (info.versionState == DriverVersionState::Current ||
                                info.versionState == DriverVersionState::Newer)
                                   ? maxDisplays_
                                   : 1U;
            return info;
        }
    }
    // 2. Fallback: detect installed signed 3rd-party VDD (SudoVDA / MttVDD / Parsec).
    VirtualDisplayDriverInfo tp = thirdParty_.probeDriver();
    tp.bundledVersion = "1.2.0";
    if (!tp.installed) {
        tp.versionState = DriverVersionState::NotInstalled;
        tp.maxDisplays = 0U;
    } else if (tp.maxDisplays == 0U) {
        tp.maxDisplays = 1U;
    }
    return tp;
}

std::string WinVirtualDisplayPool::resolveOsDisplayId(uint32_t luidLow, int32_t luidHigh,
                                                      uint32_t targetId) {
    const std::vector<EnumeratedWinDisplay> enumerated = enumerateWindowsDisplays();
    for (const auto& d : enumerated) {
        if (d.adapterLuidLow == luidLow && d.adapterLuidHigh == luidHigh &&
            d.targetId == targetId) {
            return d.descriptor.id;
        }
    }
    for (const auto& d : enumerated) {
        if (d.descriptor.isVirtual && d.virtualDriverId == VirtualDisplayDriverId::Satellite) {
            return d.descriptor.id;
        }
    }
    return computeStableDisplayId(luidLow, luidHigh, targetId, "");
}

void WinVirtualDisplayPool::ensureLeaseKeeperRunningLocked() {
    if (keeperThread_.joinable()) return;
    keeperStop_ = false;
    keeperThread_ = std::thread([this]() { leaseKeeperLoop(); });
}

void WinVirtualDisplayPool::stopLeaseKeeper() noexcept {
    {
        const std::lock_guard<TrackedMutex> lock(mtx_);
        keeperStop_ = true;
    }
    keeperCv_.notify_all();
    if (keeperThread_.joinable()) keeperThread_.join();
}

void WinVirtualDisplayPool::leaseKeeperLoop() {
    ScopedThreadRole role(ThreadRole::Background);
    std::unique_lock<TrackedMutex> lock(mtx_);
    while (!keeperStop_) {
        if (entries_.empty()) {
            // 0 Hz idle wakeup: sleep indefinitely when no virtual display is leased.
            keeperCv_.wait(lock, [this]() { return keeperStop_ || !entries_.empty(); });
            continue;
        }
        std::vector<std::pair<uint64_t, uint32_t>> leases;
        for (const auto& [h, e] : entries_) {
            if (e.isSatdisplay) leases.emplace_back(e.leaseId, e.leaseTimeoutMs);
        }
        if (leases.empty()) {
            // Wake immediately if a SatelliteDisplay lease is acquired while a 3rd-party VDD is up.
            keeperCv_.wait(lock, [this]() {
                if (keeperStop_) return true;
                for (const auto& [h, e] : entries_) {
                    if (e.isSatdisplay) return true;
                }
                return false;
            });
            continue;
        }
        lock.unlock();
        if (auto dev = satdisplay::ControlDevice::open()) {
            for (const auto& [leaseId, timeoutMs] : leases) {
                satdisplay::FeedRequest feed{};
                feed.leaseId = leaseId;
                feed.leaseTimeoutMs = timeoutMs;
                (void)dev->feed(feed, 2000U);
            }
        }
        lock.lock();
        keeperCv_.wait_for(lock, std::chrono::milliseconds(LEASE_FEED_INTERVAL_MS),
                           [this]() { return keeperStop_ || entries_.empty(); });
    }
}

VirtualDisplayHandle WinVirtualDisplayPool::acquire(const VirtualDisplayAcquireSpec& spec,
                                                    VirtualDisplayHandleInfo& outInfo,
                                                    std::string& errorDetail) {
    outInfo = {};
    {
        const std::lock_guard<TrackedMutex> lock(mtx_);
        if (entries_.size() >= maxDisplays_) {
            errorDetail = "Virtual display pool limit reached";
            return INVALID_VIRTUAL_DISPLAY_HANDLE;
        }
    }

    // Primary path: direct SatelliteDisplay Protocol 1.2 IOCTL_CREATE.
    if (auto dev = satdisplay::ControlDevice::open()) {
        const uint64_t leaseId = randomNonZero64();
        // MS-SAT-4B: collision-free stable display ID across concurrent virtual displays.
        const uint64_t seq = nextStableSeq_.fetch_add(1ULL, std::memory_order_relaxed);
        const uint64_t stableId = spec.stableDisplayId != 0ULL
                                      ? spec.stableDisplayId
                                      : (0x5341544449535000ULL | ((seq & 0xFFFFULL) << 8U) |
                                         static_cast<uint64_t>(spec.clientIdentitySlot));
        satdisplay::Capability cap{};
        fillRandomBytes(cap.data(), cap.size());
        const satdisplay::CreateRequest req = makeCreateRequest(spec, leaseId, stableId, cap);
        const auto res = dev->create(req, IOCTL_TIMEOUT_MS);
        if (res.ok() && res.reply.header.status == satdisplay::wire(satdisplay::ReplyStatus::Ok)) {
            Entry entry;
            entry.isSatdisplay = true;
            entry.leaseId = res.reply.leaseId;
            entry.stableDisplayId = res.reply.displayId;
            entry.capability = cap;
            entry.leaseTimeoutMs =
                res.reply.leaseTimeoutMs > 0U ? res.reply.leaseTimeoutMs : LEASE_TIMEOUT_MS;
            entry.info.driverId = VirtualDisplayDriverId::Satellite;
            entry.info.stableDisplayId = res.reply.displayId;
            entry.info.adapterLuidLow = res.reply.adapter.low;
            entry.info.adapterLuidHigh = res.reply.adapter.high;
            entry.info.targetId = res.reply.targetId;
            entry.info.connectorIndex = res.reply.connectorIndex;
            entry.info.width = req.modes[0].width;
            entry.info.height = req.modes[0].height;
            entry.info.refreshHz = req.modes[0].refreshMillihertz / 1000U;
            entry.info.hdr10 = (req.flags & satdisplay::CREATE_FLAG_HDR10) != 0U;
            entry.info.active = true;
            entry.info.displayId = resolveOsDisplayId(res.reply.adapter.low, res.reply.adapter.high,
                                                      res.reply.targetId);

            {
                const std::lock_guard<TrackedMutex> lock(mtx_);
                entry.handle = nextHandle_++;
                entry.info.handle = entry.handle;
                outInfo = entry.info;
                entries_[entry.handle] = entry;
                ensureLeaseKeeperRunningLocked();
            }
            keeperCv_.notify_all();
            return outInfo.handle;
        }
        errorDetail = "SatelliteDisplay IOCTL_CREATE failed (status=" +
                      std::to_string(res.reply.header.status) +
                      ", err=" + std::to_string(res.error) + ")";
        return INVALID_VIRTUAL_DISPLAY_HANDLE;
    }

    // Fallback path: single installed signed 3rd-party VDD (SudoVDA / MttVDD / Parsec).
    {
        const std::lock_guard<TrackedMutex> lock(mtx_);
        if (thirdPartyActive_) {
            errorDetail = "Third-party virtual display already in use";
            return INVALID_VIRTUAL_DISPLAY_HANDLE;
        }
    }
    VirtualDisplayStartSpec tpSpec;
    tpSpec.strategy = DisplayStrategy::VirtualCapture;
    tpSpec.mode = spec.mode;
    tpSpec.clientIdentitySlot = spec.clientIdentitySlot;
    tpSpec.cursorSeparate = spec.cursorSeparate;
    const VirtualDisplayState tpState = thirdParty_.start(tpSpec, errorDetail);
    if (!tpState.active) return INVALID_VIRTUAL_DISPLAY_HANDLE;

    Entry entry;
    entry.isSatdisplay = false;
    entry.info.driverId = tpState.driverId;
    entry.info.displayId = tpState.displayId;
    entry.info.width = tpState.width;
    entry.info.height = tpState.height;
    entry.info.refreshHz = tpState.refreshHz;
    entry.info.hdr10 = tpState.hdr10;
    entry.info.active = true;
    {
        const std::lock_guard<TrackedMutex> lock(mtx_);
        entry.handle = nextHandle_++;
        entry.info.handle = entry.handle;
        thirdPartyActive_ = true;
        outInfo = entry.info;
        entries_[entry.handle] = entry;
    }
    return outInfo.handle;
}

bool WinVirtualDisplayPool::updateMode(VirtualDisplayHandle handle,
                                       const VirtualDisplayAcquireSpec& spec,
                                       VirtualDisplayHandleInfo& outInfo,
                                       std::string& errorDetail) {
    Entry existing;
    {
        const std::lock_guard<TrackedMutex> lock(mtx_);
        const auto it = entries_.find(handle);
        if (it == entries_.end()) {
            errorDetail = "Virtual display handle not found";
            return false;
        }
        existing = it->second;
    }
    // Check if the display already matches width/height/refresh/hdr10; if so keep in place.
    const uint32_t reqHz = std::max(spec.mode.virtualRefreshHz, 60U);
    if (existing.info.width == spec.mode.width && existing.info.height == spec.mode.height &&
        existing.info.refreshHz == reqHz && existing.info.hdr10 == spec.hdr10) {
        outInfo = existing.info;
        return true;
    }
    // For third-party VDD, ChangeDisplaySettingsExW can switch mode in place.
    if (!existing.isSatdisplay) {
        VirtualDisplayStartSpec tpSpec;
        tpSpec.strategy = DisplayStrategy::VirtualCapture;
        tpSpec.mode = spec.mode;
        tpSpec.clientIdentitySlot = spec.clientIdentitySlot;
        const VirtualDisplayState next = thirdParty_.start(tpSpec, errorDetail);
        if (!next.active) return false;
        const std::lock_guard<TrackedMutex> lock(mtx_);
        if (const auto it = entries_.find(handle); it != entries_.end()) {
            it->second.info.width = next.width;
            it->second.info.height = next.height;
            it->second.info.refreshHz = next.refreshHz;
            it->second.info.hdr10 = next.hdr10;
            outInfo = it->second.info;
            return true;
        }
        return false;
    }
    // SatelliteDisplay Protocol 1.2 binds modes & HDR10 capability at monitor arrival;
    // honestly report false so callers recreate cleanly when dimensions/refresh/HDR change.
    errorDetail = "SatelliteDisplay requires virtual display recreate for mode or HDR change";
    return false;
}

void WinVirtualDisplayPool::release(VirtualDisplayHandle handle) {
    if (handle == INVALID_VIRTUAL_DISPLAY_HANDLE) return;
    Entry removed;
    bool found = false;
    {
        const std::lock_guard<TrackedMutex> lock(mtx_);
        const auto it = entries_.find(handle);
        if (it != entries_.end()) {
            removed = it->second;
            entries_.erase(it);
            if (compatHandle_ == handle) compatHandle_ = INVALID_VIRTUAL_DISPLAY_HANDLE;
            if (!removed.isSatdisplay) thirdPartyActive_ = false;
            found = true;
        }
    }
    if (!found) return;
    keeperCv_.notify_all();

    if (removed.isSatdisplay) {
        if (auto dev = satdisplay::ControlDevice::open()) {
            satdisplay::RemoveRequest rm{};
            rm.leaseId = removed.leaseId;
            rm.displayId = removed.stableDisplayId;
            (void)dev->remove(rm, IOCTL_TIMEOUT_MS);
            satdisplay::ReleaseRequest rel{};
            rel.leaseId = removed.leaseId;
            (void)dev->release(rel, 2000U);
        }
    } else {
        thirdParty_.stop();
    }
}

std::optional<VirtualDisplayHandleInfo>
WinVirtualDisplayPool::info(VirtualDisplayHandle handle) const {
    const std::lock_guard<TrackedMutex> lock(mtx_);
    const auto it = entries_.find(handle);
    if (it == entries_.end()) return std::nullopt;
    return it->second.info;
}

std::vector<VirtualDisplayHandleInfo> WinVirtualDisplayPool::activeDisplays() const {
    const std::lock_guard<TrackedMutex> lock(mtx_);
    std::vector<VirtualDisplayHandleInfo> out;
    out.reserve(entries_.size());
    for (const auto& [h, e] : entries_) out.push_back(e.info);
    return out;
}

std::unique_ptr<satdisplay::RingReader>
WinVirtualDisplayPool::openFrameRing(VirtualDisplayHandle handle, ID3D11Device& device,
                                     std::string& errorDetail) {
    Entry entry;
    {
        const std::lock_guard<TrackedMutex> lock(mtx_);
        const auto it = entries_.find(handle);
        if (it == entries_.end() || !it->second.isSatdisplay) {
            errorDetail = "Handle is not an active SatelliteDisplay virtual monitor";
            return nullptr;
        }
        entry = it->second;
    }
    auto dev = satdisplay::ControlDevice::open();
    if (!dev) {
        errorDetail = "SatelliteDisplay control device unavailable";
        return nullptr;
    }
    satdisplay::FramesOpenRequest req{};
    req.leaseId = entry.leaseId;
    req.displayId = entry.stableDisplayId;
    req.capability = entry.capability;
    const auto res = dev->framesOpen(req, IOCTL_TIMEOUT_MS);
    if (!res.ok() || res.reply.header.status != satdisplay::wire(satdisplay::ReplyStatus::Ok)) {
        satdisplay::closeHandles(res.reply);
        errorDetail =
            "IOCTL_FRAMES_OPEN refused (status=" + std::to_string(res.reply.header.status) + ")";
        return nullptr;
    }
    auto reader = satdisplay::RingReader::open(res.reply, device);
    if (!reader) errorDetail = "Failed to open SatelliteDisplay frame ring on D3D11 device";
    return reader;
}

// ---- IVirtualDisplayPort compatibility bridge -------------------------------------

VirtualDisplayState WinVirtualDisplayPool::startVirtualDisplay(const VirtualDisplayStartSpec& spec,
                                                               std::string& errorDetail) {
    stopVirtualDisplay();
    VirtualDisplayAcquireSpec acq;
    acq.mode = spec.mode;
    acq.clientIdentitySlot = spec.clientIdentitySlot;
    acq.stableDisplayId = 0x5341544449535000ULL |
                          static_cast<uint64_t>(std::max<uint8_t>(spec.clientIdentitySlot, 1U));
    acq.hdr10 = spec.mode.hdr10;
    acq.wideColor = spec.mode.hdr10;
    acq.cursorSeparate = spec.cursorSeparate;
    VirtualDisplayHandleInfo hinfo{};
    const VirtualDisplayHandle h = acquire(acq, hinfo, errorDetail);
    if (h == INVALID_VIRTUAL_DISPLAY_HANDLE) return {};
    {
        const std::lock_guard<TrackedMutex> lock(mtx_);
        compatHandle_ = h;
    }
    VirtualDisplayState st;
    st.active = hinfo.active;
    st.driverId = hinfo.driverId;
    st.displayId = hinfo.displayId;
    st.width = hinfo.width;
    st.height = hinfo.height;
    st.refreshHz = hinfo.refreshHz;
    st.hdr10 = hinfo.hdr10;
    return st;
}

bool WinVirtualDisplayPool::updateVirtualDisplayMode(const VirtualDisplayStartSpec& spec,
                                                     std::string& errorDetail) {
    const VirtualDisplayHandle h = primarySingleHandle();
    if (h == INVALID_VIRTUAL_DISPLAY_HANDLE) return false;
    VirtualDisplayAcquireSpec acq;
    acq.mode = spec.mode;
    acq.clientIdentitySlot = spec.clientIdentitySlot;
    acq.hdr10 = spec.mode.hdr10;
    acq.wideColor = spec.mode.hdr10;
    acq.cursorSeparate = spec.cursorSeparate;
    VirtualDisplayHandleInfo hinfo{};
    return updateMode(h, acq, hinfo, errorDetail);
}

void WinVirtualDisplayPool::stopVirtualDisplay() {
    const VirtualDisplayHandle h = primarySingleHandle();
    if (h != INVALID_VIRTUAL_DISPLAY_HANDLE) release(h);
}

VirtualDisplayState WinVirtualDisplayPool::currentState() const {
    const std::lock_guard<TrackedMutex> lock(mtx_);
    const auto it = entries_.find(compatHandle_);
    if (it == entries_.end()) return {};
    VirtualDisplayState st;
    st.active = it->second.info.active;
    st.driverId = it->second.info.driverId;
    st.displayId = it->second.info.displayId;
    st.width = it->second.info.width;
    st.height = it->second.info.height;
    st.refreshHz = it->second.info.refreshHz;
    st.hdr10 = it->second.info.hdr10;
    return st;
}

VirtualDisplayHandle WinVirtualDisplayPool::primarySingleHandle() const noexcept {
    const std::lock_guard<TrackedMutex> lock(mtx_);
    return compatHandle_;
}

} // namespace satellite::screen::win

#endif

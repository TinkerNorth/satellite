// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/library_index.h"

#include "core/hex.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <fstream>
#include <utility>

namespace satellite::screen {

namespace {

uint64_t fnv1a64(std::string_view data, uint64_t seed = 14695981039346656037ULL) noexcept {
    uint64_t h = seed;
    for (const char ch : data) {
        h ^= static_cast<uint8_t>(ch);
        h *= 1099511628211ULL;
    }
    return h;
}

std::string formatHexU64(uint64_t value) {
    std::array<uint8_t, 8> bytes{};
    for (size_t i = 0; i < 8U; ++i) {
        bytes[7U - i] = static_cast<uint8_t>((value >> (i * 8U)) & 0xFFU);
    }
    return hexEncode(bytes.data(), bytes.size());
}

char variantEtagPrefix(AppArtVariant variant) noexcept {
    switch (variant) {
    case AppArtVariant::Capsule:
        return 'c';
    case AppArtVariant::Hero:
        return 'h';
    case AppArtVariant::Logo:
        return 'l';
    case AppArtVariant::Icon:
        return 'i';
    }
    return 'c';
}

std::string makeFileArtEtag(AppArtVariant variant, const std::filesystem::path& canonicalPath,
                            uint64_t sizeBytes, int64_t mtimeTicks) {
    const std::u8string u8Path = canonicalPath.generic_u8string();
    uint64_t h =
        fnv1a64(std::string_view(reinterpret_cast<const char*>(u8Path.data()), u8Path.size()));
    const std::string meta = "|" + std::to_string(sizeBytes) + "|" + std::to_string(mtimeTicks);
    h = fnv1a64(meta, h);
    std::string out;
    out.reserve(22U);
    out.push_back('"');
    out.push_back(variantEtagPrefix(variant));
    out.push_back('-');
    out.append(formatHexU64(h));
    out.push_back('"');
    return out;
}

bool ifNoneMatchMatches(std::string_view header, std::string_view etag) {
    if (header.empty() || etag.empty()) return false;
    size_t pos = 0;
    while (pos < header.size()) {
        const size_t comma = header.find(',', pos);
        const size_t end = comma == std::string_view::npos ? header.size() : comma;
        std::string_view tag = header.substr(pos, end - pos);
        pos = comma == std::string_view::npos ? header.size() : (comma + 1U);
        while (!tag.empty() && (tag.front() == ' ' || tag.front() == '\t')) tag.remove_prefix(1U);
        while (!tag.empty() && (tag.back() == ' ' || tag.back() == '\t')) tag.remove_suffix(1U);
        if (tag.empty()) continue;
        if (tag == "*") return true;
        if (tag.starts_with("W/")) tag.remove_prefix(2U);
        if (tag == etag) return true;
    }
    return false;
}

std::string makeInlineArtEtag(AppArtVariant variant, std::string_view bytes,
                              std::string_view explicitEtag) {
    if (!explicitEtag.empty()) {
        if (explicitEtag.size() >= 2U && explicitEtag.front() == '"' &&
            explicitEtag.back() == '"') {
            return std::string(explicitEtag);
        }
        return "\"" + std::string(explicitEtag) + "\"";
    }
    std::string out;
    out.reserve(22U);
    out.push_back('"');
    out.push_back(variantEtagPrefix(variant));
    out.push_back('-');
    out.append(formatHexU64(fnv1a64(bytes)));
    out.push_back('"');
    return out;
}

bool readFileHeader(const std::filesystem::path& path, std::array<uint8_t, 16>& out,
                    size_t& outLen) {
    outLen = 0;
    std::ifstream f(path, std::ios::binary);
    if (!f.is_open()) return false;
    f.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(out.size()));
    const auto got = f.gcount();
    if (got <= 0) return false;
    outLen = static_cast<size_t>(got);
    return true;
}

std::optional<std::filesystem::path>
firstExistingRegularFile(const std::filesystem::path& baseDir,
                         const std::vector<std::string>& relativeNames) {
    std::error_code ec;
    if (!std::filesystem::is_directory(baseDir, ec)) return std::nullopt;
    for (const std::string& rel : relativeNames) {
        std::filesystem::path cand = baseDir / rel;
        if (std::filesystem::is_regular_file(cand, ec)) return cand;
    }
    return std::nullopt;
}

std::vector<std::string> discoverSteamHashedSubdirs(const std::filesystem::path& cacheDir,
                                                    uint64_t appId) {
    std::vector<std::string> subdirs;
    const std::filesystem::path appDir = cacheDir / std::to_string(appId);
    std::error_code ec;
    if (!std::filesystem::is_directory(appDir, ec)) return subdirs;
    for (const auto& entry : std::filesystem::directory_iterator(appDir, ec)) {
        if (!entry.is_directory(ec)) continue;
        const std::string name = entry.path().filename().string();
        if (isSteamHashedCacheSubdirName(name)) subdirs.push_back(name);
    }
    std::sort(subdirs.begin(), subdirs.end());
    return subdirs;
}

void assignArtManifestFromEntry(FoundApp& app, const IndexedArtEntry& entry) {
    const auto fillVariant = [](const IndexedArtSlot& slot, ArtVariantInfo& dst) {
        dst.available = slot.available;
        dst.etag = slot.available ? slot.etag : std::string();
        dst.aspect = slot.available ? slot.aspect : std::string();
    };
    fillVariant(entry.variants[appArtVariantIndex(AppArtVariant::Capsule)], app.art.cover);
    fillVariant(entry.variants[appArtVariantIndex(AppArtVariant::Hero)], app.art.hero);
    fillVariant(entry.variants[appArtVariantIndex(AppArtVariant::Logo)], app.art.logo);
    fillVariant(entry.variants[appArtVariantIndex(AppArtVariant::Icon)], app.art.icon);

    // Legacy `hasArt` / `artEtag` reflect opaque artwork variants (cover/hero/icon)
    // and never advertise logo-only entries as a full card backdrop.
    app.hasArt = app.art.cover.available || app.art.hero.available || app.art.icon.available;
    if (app.art.cover.available) {
        app.artEtag = app.art.cover.etag;
    } else if (app.art.hero.available) {
        app.artEtag = app.art.hero.etag;
    } else if (app.art.icon.available) {
        app.artEtag = app.art.icon.etag;
    } else {
        app.artEtag.clear();
    }
}

std::filesystem::path joinRelativeNormalized(const std::filesystem::path& root,
                                             std::string_view rel) {
    std::string norm(rel);
    for (char& ch : norm) {
        if (ch == '\\') ch = '/';
    }
    while (!norm.empty() && norm.front() == '/') norm.erase(norm.begin());
    return root / norm;
}

bool pathComponentEqual(const std::filesystem::path& a, const std::filesystem::path& b) {
#ifdef _WIN32
    const std::wstring& sa = a.native();
    const std::wstring& sb = b.native();
    if (sa.size() != sb.size()) return false;
    for (size_t i = 0; i < sa.size(); ++i) {
        wchar_t ca = sa[i];
        wchar_t cb = sb[i];
        if (ca == L'/') ca = L'\\';
        if (cb == L'/') cb = L'\\';
        if (ca >= L'A' && ca <= L'Z') ca = static_cast<wchar_t>(ca - L'A' + L'a');
        if (cb >= L'A' && cb <= L'Z') cb = static_cast<wchar_t>(cb - L'A' + L'a');
        if (ca != cb) return false;
    }
    return true;
#else
    return a == b;
#endif
}

std::string stripOuterQuotes(std::string_view raw) {
    while (!raw.empty() && std::isspace(static_cast<unsigned char>(raw.front())) != 0) {
        raw.remove_prefix(1U);
    }
    while (!raw.empty() && std::isspace(static_cast<unsigned char>(raw.back())) != 0) {
        raw.remove_suffix(1U);
    }
    if (raw.size() >= 2U && ((raw.front() == '"' && raw.back() == '"') ||
                             (raw.front() == '\'' && raw.back() == '\''))) {
        raw.remove_prefix(1U);
        raw.remove_suffix(1U);
    }
    return std::string(raw);
}

bool isSafeNonRootTrustedDirectory(const std::filesystem::path& dir) {
    if (dir.empty()) return false;
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec) || ec) return false;
    const std::filesystem::path canon = std::filesystem::weakly_canonical(dir, ec);
    if (ec || canon.empty()) return false;
    return canon != canon.root_path();
}

std::optional<ArtCandidate>
resolveContainedArtCandidate(const std::filesystem::path& candidatePath,
                             const std::vector<std::filesystem::path>& trustedRoots) {
    if (candidatePath.empty()) return std::nullopt;
    std::error_code ec;
    const std::filesystem::path canonFile = std::filesystem::weakly_canonical(candidatePath, ec);
    if (ec || canonFile.empty() || !std::filesystem::is_regular_file(canonFile, ec) || ec) {
        return std::nullopt;
    }
    for (const std::filesystem::path& root : trustedRoots) {
        if (!isSafeNonRootTrustedDirectory(root)) continue;
        const std::filesystem::path canonRoot = std::filesystem::weakly_canonical(root, ec);
        if (ec || canonRoot.empty()) continue;
        if (isCanonicalPathWithinRoot(canonFile, canonRoot)) {
            return ArtCandidate{candidatePath, root, {}, {}};
        }
    }
    return std::nullopt;
}

} // namespace

std::string readBoundedFile(const std::filesystem::path& path, size_t maxBytes) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec)) return {};
    const auto sz = std::filesystem::file_size(path, ec);
    if (ec || sz == 0U || sz > maxBytes) return {};
    std::ifstream f(path, std::ios::binary);
    if (!f.is_open()) return {};
    std::string out(static_cast<size_t>(sz), '\0');
    f.read(out.data(), static_cast<std::streamsize>(out.size()));
    out.resize(static_cast<size_t>(f.gcount()));
    return out;
}

bool isCanonicalPathWithinRoot(const std::filesystem::path& canonicalPath,
                               const std::filesystem::path& canonicalRoot) {
    if (canonicalPath.empty() || canonicalRoot.empty()) return false;
    auto rootIt = canonicalRoot.begin();
    const auto rootEnd = canonicalRoot.end();
    auto pathIt = canonicalPath.begin();
    const auto pathEnd = canonicalPath.end();

    while (rootIt != rootEnd) {
        // Ignore trailing empty component from paths ending with a separator.
        if (rootIt->empty()) {
            ++rootIt;
            continue;
        }
        if (*rootIt == "..") return false;
        if (pathIt == pathEnd || *pathIt == ".." || !pathComponentEqual(*pathIt, *rootIt)) {
            return false;
        }
        ++rootIt;
        ++pathIt;
    }
    // Must refer to a descendant strictly inside canonicalRoot, with zero ".." traversal
    // tokens anywhere in the remaining suffix (even if called without weakly_canonical).
    bool hasDescendant = false;
    for (; pathIt != pathEnd; ++pathIt) {
        if (pathIt->empty() || *pathIt == ".") continue;
        if (*pathIt == "..") return false;
        hasDescendant = true;
    }
    return hasDescendant;
}

std::optional<IndexedArtSlot> validateArtCandidate(const ArtCandidate& candidate,
                                                   AppArtVariant variant) {
    if (!candidate.inlineBytes.empty()) {
        if (candidate.inlineBytes.size() > MAX_ART_FILE_BYTES) return std::nullopt;
        const std::string_view contentType = sniffImageContentType(candidate.inlineBytes);
        if (contentType.empty()) return std::nullopt;
        IndexedArtSlot slot;
        slot.available = true;
        slot.contentType = std::string(contentType);
        slot.etag = makeInlineArtEtag(variant, candidate.inlineBytes, candidate.inlineEtag);
        slot.aspect = appArtVariantAspect(variant);
        slot.sizeBytes = candidate.inlineBytes.size();
        slot.inlineBytes = candidate.inlineBytes;
        return slot;
    }

    if (candidate.filePath.empty() || candidate.trustedRoot.empty()) return std::nullopt;

    std::error_code ec;
    const std::filesystem::path canonRoot =
        std::filesystem::weakly_canonical(candidate.trustedRoot, ec);
    if (ec || canonRoot.empty()) return std::nullopt;
    const std::filesystem::path canonFile =
        std::filesystem::weakly_canonical(candidate.filePath, ec);
    if (ec || canonFile.empty()) return std::nullopt;

    // 1. Strict canonical prefix containment inside the trusted root.
    if (!isCanonicalPathWithinRoot(canonFile, canonRoot)) return std::nullopt;

    // 2. Regular file check (rejects directories, FIFOs, sockets, device nodes, broken links).
    if (!std::filesystem::is_regular_file(canonFile, ec) || ec) return std::nullopt;

    // 3. 4 MiB hard cap.
    const auto sizeBytes = std::filesystem::file_size(canonFile, ec);
    if (ec || sizeBytes == 0U || sizeBytes > MAX_ART_FILE_BYTES) return std::nullopt;

    // 4. Verified magic-byte sniffing (JPEG / PNG / WebP only).
    std::array<uint8_t, 16> header{};
    size_t headerLen = 0;
    if (!readFileHeader(canonFile, header, headerLen)) return std::nullopt;
    const std::string_view contentType =
        sniffImageContentType(std::span<const uint8_t>(header.data(), headerLen));
    if (contentType.empty()) return std::nullopt;

    const auto mtime = std::filesystem::last_write_time(canonFile, ec);
    const int64_t mtimeTicks = ec ? 0LL : static_cast<int64_t>(mtime.time_since_epoch().count());

    IndexedArtSlot slot;
    slot.available = true;
    slot.canonicalPath = canonFile;
    slot.contentType = std::string(contentType);
    slot.etag = makeFileArtEtag(variant, canonFile, sizeBytes, mtimeTicks);
    slot.aspect = appArtVariantAspect(variant);
    slot.sizeBytes = sizeBytes;
    return slot;
}

size_t LibraryIndexService::CacheKeyHash::operator()(const CacheKey& k) const noexcept {
    uint64_t h = fnv1a64(k.appId);
    const char v = static_cast<char>(k.variant);
    h = fnv1a64(std::string_view(&v, 1U), h);
    h = fnv1a64(k.etag, h);
    return static_cast<size_t>(h);
}

LibraryIndexService::LibraryIndexService(ScanFn scanFn)
    : LibraryIndexService(std::move(scanFn), Config{}) {}

LibraryIndexService::LibraryIndexService(ScanFn scanFn, Config config)
    : scanFn_(std::move(scanFn)), config_(std::move(config)),
      snapshot_(std::make_shared<const LibrarySnapshot>()) {}

LibraryIndexService::~LibraryIndexService() { stop(); }

void LibraryIndexService::start() {
    if (started_.exchange(true, std::memory_order_acq_rel)) return;
    {
        std::lock_guard<std::mutex> lock(workerMutex_);
        stopping_ = false;
    }
    worker_ = std::thread([this] { workerLoop(); });
}

void LibraryIndexService::stop() {
    if (!started_.exchange(false, std::memory_order_acq_rel)) return;
    {
        std::lock_guard<std::mutex> lock(workerMutex_);
        stopping_ = true;
    }
    workerCv_.notify_all();
    if (worker_.joinable()) worker_.join();
}

void LibraryIndexService::requestRefresh(bool immediate) {
    const auto now = std::chrono::steady_clock::now();
    const auto target = immediate ? now : (now + config_.scanDebounce);
    {
        std::lock_guard<std::mutex> lock(workerMutex_);
        if (!scanPending_) {
            scanPending_ = true;
            scanDueAt_ = target;
        } else if (immediate) {
            scanDueAt_ = now;
        } else if (target > scanDueAt_) {
            // Coalesce burst events by pushing the debounced deadline forward.
            scanDueAt_ = target;
        }
    }
    workerCv_.notify_one();
}

std::shared_ptr<const LibrarySnapshot>
LibraryIndexService::buildSnapshot(LibraryScanResult&& raw, uint64_t nextVersion) const {
    auto snap = std::make_shared<LibrarySnapshot>();
    snap->catalogVersion = nextVersion;
    snap->apps.reserve(raw.entries.size());

    std::unordered_set<std::string> seenIds;
    for (ScannedAppEntry& entry : raw.entries) {
        if (entry.app.id.empty() || !seenIds.insert(entry.app.id).second) continue;

        if (entry.app.sortTitle.empty()) {
            entry.app.sortTitle = normalizeSortTitle(entry.app.name);
        }

        IndexedArtEntry artEntry;
        bool anyArt = false;
        for (size_t i = 0; i < APP_ART_VARIANT_COUNT; ++i) {
            const auto& cand = entry.artCandidates[i];
            if (!cand.has_value()) continue;
            const auto variant = static_cast<AppArtVariant>(i);
            if (auto validated = validateArtCandidate(*cand, variant)) {
                artEntry.variants[i] = std::move(*validated);
                anyArt = true;
            }
        }
        assignArtManifestFromEntry(entry.app, artEntry);
        if (anyArt) snap->artIndex.emplace(entry.app.id, std::move(artEntry));
        snap->apps.push_back(std::move(entry.app));
    }

    sortLibraryApps(snap->apps);
    return snap;
}

std::shared_ptr<const LibrarySnapshot> LibraryIndexService::scanNow() {
    LibraryScanResult raw = scanFn_ ? scanFn_() : LibraryScanResult{};
    std::shared_ptr<const LibrarySnapshot> published;
    uint64_t version = 0;
    {
        std::lock_guard<TrackedMutex> lock(cacheMutex_);
        version = nextVersion_++;
    }
    published = buildSnapshot(std::move(raw), version);
    {
        std::lock_guard<TrackedMutex> lock(cacheMutex_);
        snapshot_ = published;
    }
    if (config_.onSnapshotUpdated) config_.onSnapshotUpdated(version);
    return published;
}

std::shared_ptr<const LibrarySnapshot> LibraryIndexService::ensureInitialScan() {
    {
        std::lock_guard<TrackedMutex> lock(cacheMutex_);
        if (snapshot_ && snapshot_->catalogVersion > 0U) return snapshot_;
    }
    std::lock_guard<std::mutex> initLock(initialScanMutex_);
    {
        std::lock_guard<TrackedMutex> lock(cacheMutex_);
        if (snapshot_ && snapshot_->catalogVersion > 0U) return snapshot_;
    }
    return scanNow();
}

std::shared_ptr<const LibrarySnapshot> LibraryIndexService::snapshot() const {
    std::lock_guard<TrackedMutex> lock(cacheMutex_);
    return snapshot_;
}

ArtLookupResult LibraryIndexService::getArt(const std::string& appId, std::string_view variantName,
                                            std::string_view ifNoneMatch,
                                            bool allowFallback) const {
    return getArt(appId, parseAppArtVariant(variantName), ifNoneMatch, allowFallback);
}

ArtLookupResult LibraryIndexService::getArt(const std::string& appId, AppArtVariant variant,
                                            std::string_view ifNoneMatch,
                                            bool allowFallback) const {
    if (appId.empty()) return {ArtLookupStatus::NotFound, std::nullopt, {}, variant, {}};

    IndexedArtSlot slotCopy;
    CacheKey key;
    AppArtVariant resolvedVariant = variant;
    {
        std::lock_guard<TrackedMutex> lock(cacheMutex_);
        if (!snapshot_) return {ArtLookupStatus::NotFound, std::nullopt, {}, variant, {}};
        const auto artIt = snapshot_->artIndex.find(appId);
        if (artIt == snapshot_->artIndex.end()) {
            return {ArtLookupStatus::NotFound, std::nullopt, {}, variant, {}};
        }

        size_t orderCount = 1U;
        const std::array<AppArtVariant, 3> order = artFallbackOrder(variant, orderCount);
        const size_t limit = allowFallback ? orderCount : 1U;
        const IndexedArtSlot* selected = nullptr;
        size_t resolvedIdx = appArtVariantIndex(variant);
        for (size_t i = 0; i < limit; ++i) {
            const AppArtVariant cand = order[i];
            const size_t idx = appArtVariantIndex(cand);
            if (artIt->second.variants[idx].available) {
                selected = &artIt->second.variants[idx];
                resolvedVariant = cand;
                resolvedIdx = idx;
                break;
            }
        }
        if (selected == nullptr) {
            return {ArtLookupStatus::NotFound, std::nullopt, {}, variant, {}};
        }

        const std::string resolvedAspect = selected->aspect.empty()
                                               ? std::string(appArtVariantAspect(resolvedVariant))
                                               : selected->aspect;
        if (ifNoneMatchMatches(ifNoneMatch, selected->etag)) {
            return {ArtLookupStatus::NotModified, std::nullopt, selected->etag, resolvedVariant,
                    resolvedAspect};
        }

        key = CacheKey{appId, static_cast<uint8_t>(resolvedIdx), selected->etag};
        const auto cacheIt = lruMap_.find(key);
        if (cacheIt != lruMap_.end()) {
            lruOrder_.splice(lruOrder_.begin(), lruOrder_, cacheIt->second);
            return {ArtLookupStatus::Found, cacheIt->second->file, selected->etag, resolvedVariant,
                    resolvedAspect};
        }
        slotCopy = *selected;
        if (slotCopy.aspect.empty()) slotCopy.aspect = resolvedAspect;
    }

    // Perform all disk reads strictly outside library.cache.
    AppArtFile loaded;
    loaded.etag = slotCopy.etag;
    if (!slotCopy.inlineBytes.empty()) {
        if (slotCopy.inlineBytes.size() > MAX_ART_FILE_BYTES) {
            return {ArtLookupStatus::NotFound, std::nullopt, {}, resolvedVariant, {}};
        }
        const std::string_view ct = sniffImageContentType(slotCopy.inlineBytes);
        if (ct.empty()) return {ArtLookupStatus::NotFound, std::nullopt, {}, resolvedVariant, {}};
        loaded.contentType = std::string(ct);
        loaded.bytes = std::move(slotCopy.inlineBytes);
    } else {
        std::string bytes = readBoundedFile(slotCopy.canonicalPath, MAX_ART_FILE_BYTES);
        if (bytes.empty()) {
            return {ArtLookupStatus::NotFound, std::nullopt, {}, resolvedVariant, {}};
        }
        const std::string_view ct = sniffImageContentType(bytes);
        if (ct.empty()) return {ArtLookupStatus::NotFound, std::nullopt, {}, resolvedVariant, {}};
        loaded.contentType = std::string(ct);
        loaded.bytes = std::move(bytes);
    }

    // Populate bounded LRU cache under short leaf lock.
    const size_t entryBytes = loaded.bytes.size();
    if (entryBytes <= config_.maxCacheBytes) {
        std::lock_guard<TrackedMutex> lock(cacheMutex_);
        const auto existing = lruMap_.find(key);
        if (existing != lruMap_.end()) {
            lruOrder_.splice(lruOrder_.begin(), lruOrder_, existing->second);
        } else {
            while (!lruOrder_.empty() && cacheBytes_ + entryBytes > config_.maxCacheBytes) {
                const auto& victim = lruOrder_.back();
                cacheBytes_ -= victim.file.bytes.size();
                lruMap_.erase(victim.key);
                lruOrder_.pop_back();
            }
            lruOrder_.push_front(CacheNode{key, loaded});
            lruMap_[key] = lruOrder_.begin();
            cacheBytes_ += entryBytes;
        }
    }

    std::string etag = loaded.etag;
    return {ArtLookupStatus::Found, std::move(loaded), std::move(etag), resolvedVariant,
            slotCopy.aspect};
}

size_t LibraryIndexService::cacheBytesUsed() const {
    std::lock_guard<TrackedMutex> lock(cacheMutex_);
    return cacheBytes_;
}

size_t LibraryIndexService::cacheEntryCount() const {
    std::lock_guard<TrackedMutex> lock(cacheMutex_);
    return lruMap_.size();
}

void LibraryIndexService::clearArtCache() {
    std::lock_guard<TrackedMutex> lock(cacheMutex_);
    lruMap_.clear();
    lruOrder_.clear();
    cacheBytes_ = 0;
}

void LibraryIndexService::workerLoop() {
    const ScopedThreadRole role(ThreadRole::Background);
    while (true) {
        {
            std::unique_lock<std::mutex> lock(workerMutex_);
            workerCv_.wait(lock, [this] { return stopping_ || scanPending_; });
            if (stopping_) return;

            while (!stopping_ && scanPending_) {
                const auto now = std::chrono::steady_clock::now();
                if (now >= scanDueAt_) {
                    scanPending_ = false;
                    break;
                }
                workerCv_.wait_until(lock, scanDueAt_);
            }
            if (stopping_) return;
        }
        (void)scanNow();
    }
}

// ---- Pure Cross-Platform Offline Launcher Directory Scanners ----------------

std::array<std::optional<ArtCandidate>, APP_ART_VARIANT_COUNT>
resolveSteamArtCandidates(const std::filesystem::path& steamRoot, uint64_t appId,
                          const std::vector<std::filesystem::path>& userGridDirs) {
    std::array<std::optional<ArtCandidate>, APP_ART_VARIANT_COUNT> out;
    const std::filesystem::path cacheDir = steamRoot / "appcache" / "librarycache";
    const std::vector<std::string> hashedSubdirs = discoverSteamHashedSubdirs(cacheDir, appId);

    constexpr std::array<AppArtVariant, APP_ART_VARIANT_COUNT> VARIANTS = {
        AppArtVariant::Capsule,
        AppArtVariant::Hero,
        AppArtVariant::Logo,
        AppArtVariant::Icon,
    };

    for (const AppArtVariant variant : VARIANTS) {
        const size_t idx = appArtVariantIndex(variant);
        const std::string_view varName = appArtVariantName(variant);

        // Priority 1: User custom grid overrides (`userdata/<uid>/config/grid/`).
        const auto gridNames = steamCustomGridCandidateNames(appId, varName);
        for (const std::filesystem::path& gridDir : userGridDirs) {
            if (const auto hit = firstExistingRegularFile(gridDir, gridNames)) {
                out[idx] = ArtCandidate{*hit, gridDir, {}, {}};
                break;
            }
        }
        if (out[idx]) continue;

        // Priority 2 & 3: 2024+ hashed librarycache subfolders, then legacy direct/flat.
        const auto relPaths = steamArtCandidateRelativePaths(appId, varName, hashedSubdirs);
        if (const auto hit = firstExistingRegularFile(cacheDir, relPaths)) {
            out[idx] = ArtCandidate{*hit, cacheDir, {}, {}};
        }
    }
    return out;
}

std::array<std::optional<ArtCandidate>, APP_ART_VARIANT_COUNT>
resolveSteamShortcutArtCandidates(uint32_t appId32, const std::string& shortcutIconPath,
                                  const std::vector<std::filesystem::path>& userGridDirs,
                                  const std::filesystem::path& steamRoot,
                                  const std::vector<std::filesystem::path>& appTrustedRoots) {
    std::array<std::optional<ArtCandidate>, APP_ART_VARIANT_COUNT> out;
    constexpr std::array<AppArtVariant, APP_ART_VARIANT_COUNT> VARIANTS = {
        AppArtVariant::Capsule,
        AppArtVariant::Hero,
        AppArtVariant::Logo,
        AppArtVariant::Icon,
    };
    for (const AppArtVariant variant : VARIANTS) {
        const size_t idx = appArtVariantIndex(variant);
        const auto gridNames = steamCustomGridCandidateNames(appId32, appArtVariantName(variant));
        for (const std::filesystem::path& gridDir : userGridDirs) {
            if (const auto hit = firstExistingRegularFile(gridDir, gridNames)) {
                out[idx] = ArtCandidate{*hit, gridDir, {}, {}};
                break;
            }
        }
    }
    const size_t iconIdx = appArtVariantIndex(AppArtVariant::Icon);
    const std::string cleanIcon = stripOuterQuotes(shortcutIconPath);
    if (!out[iconIdx] && !cleanIcon.empty() && !isRemoteUrl(cleanIcon)) {
        std::vector<std::filesystem::path> trustedRoots;
        trustedRoots.reserve(userGridDirs.size() + appTrustedRoots.size() + 1U);
        if (!steamRoot.empty()) trustedRoots.push_back(steamRoot);
        for (const auto& g : userGridDirs) trustedRoots.push_back(g);
        for (const auto& r : appTrustedRoots) trustedRoots.push_back(r);
        out[iconIdx] = resolveContainedArtCandidate(std::filesystem::path(cleanIcon), trustedRoots);
    }
    return out;
}

void scanSteamRootDirectory(const std::filesystem::path& steamRoot, LauncherScanContext& ctx) {
    std::error_code ec;
    if (steamRoot.empty() || !std::filesystem::is_directory(steamRoot, ec)) return;

    // 1. Scan userdata/<uid>/config/{localconfig.vdf, shortcuts.vdf, grid/}.
    std::unordered_map<uint64_t, SteamLocalConfigEntry> localConfigs;
    std::vector<std::filesystem::path> userGridDirs;
    std::vector<SteamShortcut> shortcuts;

    const std::filesystem::path userdataDir = steamRoot / "userdata";
    if (std::filesystem::is_directory(userdataDir, ec)) {
        for (const auto& userEntry : std::filesystem::directory_iterator(userdataDir, ec)) {
            if (!userEntry.is_directory(ec)) continue;
            const std::filesystem::path cfgDir = userEntry.path() / "config";
            if (!std::filesystem::is_directory(cfgDir, ec)) continue;

            const std::filesystem::path gridDir = cfgDir / "grid";
            if (std::filesystem::is_directory(gridDir, ec)) userGridDirs.push_back(gridDir);

            // Local playtime & lastPlayed metadata (allow up to 16 MiB for large libraries).
            const std::string lcText =
                readBoundedFile(cfgDir / "localconfig.vdf", size_t{16} * 1024U * 1024U);
            if (!lcText.empty()) {
                for (const auto& [appId, info] : parseSteamLocalConfigVdf(lcText)) {
                    auto& dst = localConfigs[appId];
                    dst.appId = appId;
                    dst.playtimeMinutes = std::max(dst.playtimeMinutes, info.playtimeMinutes);
                    dst.playtime2wksMinutes =
                        std::max(dst.playtime2wksMinutes, info.playtime2wksMinutes);
                    dst.lastPlayed = std::max(dst.lastPlayed, info.lastPlayed);
                    if (dst.launchOptions.empty()) dst.launchOptions = info.launchOptions;
                }
            }

            // Binary non-Steam shortcuts.vdf.
            const std::string scBytes =
                readBoundedFile(cfgDir / "shortcuts.vdf", size_t{4} * 1024U * 1024U);
            if (!scBytes.empty()) {
                for (SteamShortcut& sc : parseSteamShortcutsVdf(scBytes)) {
                    shortcuts.push_back(std::move(sc));
                }
            }
        }
    }
    std::sort(userGridDirs.begin(), userGridDirs.end());

    // 2. Discover all Steam library folders from libraryfolders.vdf + steamRoot itself.
    std::vector<std::filesystem::path> libs = {steamRoot};
    const std::string vdf =
        readBoundedFile(steamRoot / "steamapps" / "libraryfolders.vdf", size_t{2} * 1024U * 1024U);
    if (!vdf.empty()) {
        for (const std::string& p : parseSteamLibraryFolders(vdf)) {
            const std::filesystem::path lp(p);
            if (std::find(libs.begin(), libs.end(), lp) == libs.end()) libs.push_back(lp);
        }
    }

    // 3. Scan installed Steam store games (`appmanifest_*.acf`).
    for (const std::filesystem::path& lib : libs) {
        const std::filesystem::path steamapps = lib / "steamapps";
        if (!std::filesystem::is_directory(steamapps, ec)) continue;
        for (const auto& entry : std::filesystem::directory_iterator(steamapps, ec)) {
            const std::string fname = entry.path().filename().string();
            if (!fname.starts_with("appmanifest_") || !fname.ends_with(".acf")) continue;
            const auto parsed =
                parseSteamAppManifest(readBoundedFile(entry.path(), size_t{256} * 1024U));
            if (!parsed || !parsed->fullyInstalled()) continue;
            if (isSteamToolOrRuntime(parsed->appId, parsed->name, parsed->installDir)) continue;

            const std::string id = "steam:" + std::to_string(parsed->appId);
            if (!ctx.seenAppIds.insert(id).second) continue;

            ScannedAppEntry scanned;
            scanned.app.id = id;
            scanned.app.kind = "game";
            scanned.app.name = parsed->name;
            scanned.app.sortTitle = normalizeSortTitle(parsed->name);
            scanned.app.source = "steam";
            scanned.app.category = "game";
            scanned.app.steamAppId = parsed->appId;
            scanned.app.installed = true;
            scanned.app.closable = true;
            scanned.app.sessionModeHint = "game";
            scanned.app.lastPlayed = parsed->lastPlayed;
            scanned.app.sizeOnDiskBytes = parsed->sizeOnDisk;

            if (const auto lcIt = localConfigs.find(parsed->appId); lcIt != localConfigs.end()) {
                scanned.app.playtimeMinutes = lcIt->second.playtimeMinutes;
                scanned.app.lastPlayed = std::max(scanned.app.lastPlayed, lcIt->second.lastPlayed);
            }

            scanned.artCandidates =
                resolveSteamArtCandidates(steamRoot, parsed->appId, userGridDirs);
            if (!parsed->installDir.empty()) {
                ctx.installDirs[id] = (steamapps / "common" / parsed->installDir).string();
            }
            ctx.entries.push_back(std::move(scanned));
        }
    }

    // 4. Add non-Steam shortcuts (`shortcuts.vdf`).
    for (const SteamShortcut& sc : shortcuts) {
        if (sc.launchAppId64 == 0U || sc.appName.empty()) continue;
        const std::string id = "steam:" + std::to_string(sc.launchAppId64);
        if (!ctx.seenAppIds.insert(id).second) continue;

        ScannedAppEntry scanned;
        scanned.app.id = id;
        scanned.app.kind = "game";
        scanned.app.name = sc.appName;
        scanned.app.sortTitle = normalizeSortTitle(sc.appName);
        scanned.app.source = "steam";
        scanned.app.category = "game";
        scanned.app.steamAppId = sc.launchAppId64;
        scanned.app.installed = true;
        scanned.app.closable = true;
        scanned.app.sessionModeHint = "game";
        scanned.app.lastPlayed = sc.lastPlayTime;
        scanned.app.genres = sc.tags;
        std::vector<std::filesystem::path> shortcutTrustedRoots;
        const std::string cleanStartDir = stripOuterQuotes(sc.startDir);
        if (!cleanStartDir.empty() && !isRemoteUrl(cleanStartDir)) {
            const std::filesystem::path startPath(cleanStartDir);
            if (isSafeNonRootTrustedDirectory(startPath)) shortcutTrustedRoots.push_back(startPath);
        }
        const std::string cleanExe = stripOuterQuotes(sc.exe);
        if (!cleanExe.empty() && !isRemoteUrl(cleanExe)) {
            const std::filesystem::path exePath(cleanExe);
            if (std::filesystem::is_regular_file(exePath, ec) && exePath.has_parent_path() &&
                isSafeNonRootTrustedDirectory(exePath.parent_path())) {
                shortcutTrustedRoots.push_back(exePath.parent_path());
            }
        }
        scanned.artCandidates = resolveSteamShortcutArtCandidates(sc.appId32, sc.icon, userGridDirs,
                                                                  steamRoot, shortcutTrustedRoots);

        if (!cleanStartDir.empty()) {
            ctx.installDirs[id] = cleanStartDir;
        } else if (!cleanExe.empty()) {
            const std::filesystem::path exePath(cleanExe);
            if (exePath.has_parent_path()) ctx.installDirs[id] = exePath.parent_path().string();
        }
        ctx.entries.push_back(std::move(scanned));
    }
}

void buildPlayniteScannedEntries(const std::filesystem::path& dbRoot,
                                 std::span<const uint8_t> gamesDbBytes,
                                 std::span<const uint8_t> sourcesDbBytes,
                                 std::span<const uint8_t> genresDbBytes, LauncherScanContext& ctx) {
    const auto games = parsePlayniteLiteDbGames(gamesDbBytes);
    if (games.empty()) return;
    const auto genresById = parsePlayniteLiteDbNamedRefs(genresDbBytes);
    (void)sourcesDbBytes;
    const std::filesystem::path filesRoot = dbRoot / "files";

    for (const PlayniteGameRecord& rec : games) {
        if (!rec.installed || rec.hidden) continue;
        const std::string id = "playnite:" + rec.guid;
        if (!ctx.seenAppIds.insert(id).second) continue;

        ScannedAppEntry scanned;
        scanned.app.id = id;
        scanned.app.kind = "game";
        scanned.app.name = rec.name;
        scanned.app.sortTitle =
            normalizeSortTitle(rec.sortTitle.empty() ? rec.name : rec.sortTitle);
        scanned.app.source = "playnite";
        scanned.app.category = "game";
        scanned.app.installed = rec.installed;
        scanned.app.hidden = rec.hidden;
        scanned.app.favorite = rec.favorite;
        scanned.app.closable = true;
        scanned.app.sessionModeHint = "game";
        scanned.app.lastPlayed = rec.lastPlayed;
        scanned.app.playtimeMinutes = rec.playtimeMinutes;
        scanned.app.releaseYear = rec.releaseYear;

        for (const std::string& gid : rec.genreIds) {
            if (const auto it = genresById.find(gid); it != genresById.end()) {
                scanned.app.genres.push_back(it->second);
            }
        }

        if (!rec.coverImage.empty()) {
            scanned.artCandidates[appArtVariantIndex(AppArtVariant::Capsule)] =
                ArtCandidate{joinRelativeNormalized(filesRoot, rec.coverImage), filesRoot, {}, {}};
        }
        if (!rec.backgroundImage.empty()) {
            scanned.artCandidates[appArtVariantIndex(AppArtVariant::Hero)] = ArtCandidate{
                joinRelativeNormalized(filesRoot, rec.backgroundImage), filesRoot, {}, {}};
        }
        if (!rec.iconImage.empty()) {
            scanned.artCandidates[appArtVariantIndex(AppArtVariant::Icon)] =
                ArtCandidate{joinRelativeNormalized(filesRoot, rec.iconImage), filesRoot, {}, {}};
        }

        if (!rec.installDir.empty()) ctx.installDirs[id] = rec.installDir;
        ctx.launchUris[id] = "playnite://playnite/start/" + rec.guid;
        ctx.entries.push_back(std::move(scanned));
    }
}

void scanPlayniteDatabaseDirectory(const std::filesystem::path& dbRoot, LauncherScanContext& ctx) {
    std::error_code ec;
    if (dbRoot.empty() || !std::filesystem::is_directory(dbRoot, ec)) return;

    // Playnite 9/10 LiteDB v5 (`games.db`, `sources.db`, `genres.db`).
    const std::string gamesBytes = readBoundedFile(dbRoot / "games.db", size_t{64} * 1024U * 1024U);
    if (!gamesBytes.empty()) {
        const std::string sourcesBytes =
            readBoundedFile(dbRoot / "sources.db", size_t{4} * 1024U * 1024U);
        const std::string genresBytes =
            readBoundedFile(dbRoot / "genres.db", size_t{4} * 1024U * 1024U);
        buildPlayniteScannedEntries(
            dbRoot,
            std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(gamesBytes.data()),
                                     gamesBytes.size()),
            std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(sourcesBytes.data()),
                                     sourcesBytes.size()),
            std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(genresBytes.data()),
                                     genresBytes.size()),
            ctx);
        return;
    }

    // Playnite 8 fallback (`games/*.json`).
    const std::filesystem::path gamesDir = dbRoot / "games";
    const std::filesystem::path filesRoot = dbRoot / "files";
    if (!std::filesystem::is_directory(gamesDir, ec)) return;
    for (const auto& entry : std::filesystem::directory_iterator(gamesDir, ec)) {
        if (entry.path().extension() != ".json") continue;
        const auto parsed =
            parsePlayniteGameJson(readBoundedFile(entry.path(), size_t{512} * 1024U));
        if (!parsed || !ctx.seenAppIds.insert(parsed->id).second) continue;

        ScannedAppEntry scanned;
        scanned.app.id = parsed->id;
        scanned.app.kind = "game";
        scanned.app.name = parsed->name;
        scanned.app.sortTitle =
            normalizeSortTitle(parsed->sortTitle.empty() ? parsed->name : parsed->sortTitle);
        scanned.app.source = "playnite";
        scanned.app.category = "game";
        scanned.app.installed = true;
        scanned.app.favorite = parsed->favorite;
        scanned.app.closable = true;
        scanned.app.sessionModeHint = "game";
        scanned.app.lastPlayed = parsed->lastPlayed;
        scanned.app.playtimeMinutes = parsed->playtimeMinutes;
        scanned.app.releaseYear = parsed->releaseYear;

        if (!parsed->artPath.empty()) {
            scanned.artCandidates[appArtVariantIndex(AppArtVariant::Capsule)] =
                ArtCandidate{joinRelativeNormalized(filesRoot, parsed->artPath), filesRoot, {}, {}};
        }
        if (!parsed->heroArtPath.empty()) {
            scanned.artCandidates[appArtVariantIndex(AppArtVariant::Hero)] = ArtCandidate{
                joinRelativeNormalized(filesRoot, parsed->heroArtPath), filesRoot, {}, {}};
        }
        if (!parsed->iconArtPath.empty()) {
            scanned.artCandidates[appArtVariantIndex(AppArtVariant::Icon)] = ArtCandidate{
                joinRelativeNormalized(filesRoot, parsed->iconArtPath), filesRoot, {}, {}};
        }

        const std::string guid = parsed->id.substr(std::string_view("playnite:").size());
        if (!parsed->installDir.empty()) ctx.installDirs[parsed->id] = parsed->installDir;
        ctx.launchUris[parsed->id] = "playnite://playnite/start/" + guid;
        ctx.entries.push_back(std::move(scanned));
    }
}

// Scans a Heroic Games Launcher config root (Legendary/GOG/Nile installed
// manifests, store_cache metadata, timestamp playtime, images-cache hashed art,
// and sideloaded games) strictly offline within validated local roots.
void scanHeroicConfigDirectory(const std::filesystem::path& heroicRoot, LauncherScanContext& ctx) {
    std::error_code ec;
    if (heroicRoot.empty() || !std::filesystem::is_directory(heroicRoot, ec)) return;

    // Load playtime/last-played timestamps and per-runner offline metadata caches.
    const std::filesystem::path imagesCacheDir = heroicRoot / "images-cache";
    const auto timestamps = parseHeroicTimestampJson(
        readBoundedFile(heroicRoot / "store" / "timestamp.json", size_t{4} * 1024U * 1024U));

    std::unordered_map<std::string, HeroicLibraryMeta> metaByApp;
    const std::array<std::pair<std::filesystem::path, std::string_view>, 3> cacheFiles = {{
        {heroicRoot / "store_cache" / "legendary_library.json", "legendary"},
        {heroicRoot / "store_cache" / "gog_library.json", "gog"},
        {heroicRoot / "store_cache" / "nile_library.json", "nile"},
    }};
    for (const auto& [path, runner] : cacheFiles) {
        const std::string text = readBoundedFile(path, size_t{16} * 1024U * 1024U);
        if (text.empty()) continue;
        for (auto& [appName, meta] : parseHeroicLibraryCacheJson(text, runner)) {
            metaByApp[appName] = std::move(meta);
        }
    }

    // Merge installed game records with timestamps, metadata, and cached art.
    auto ingestGames = [&](std::vector<DiscoveredLauncherGame>&& games) {
        for (DiscoveredLauncherGame& g : games) {
            if (!ctx.seenAppIds.insert(g.id).second) continue;

            ScannedAppEntry scanned;
            scanned.app.id = g.id;
            scanned.app.kind = "game";
            scanned.app.name = g.name;
            scanned.app.sortTitle = normalizeSortTitle(g.name);
            scanned.app.source = "heroic";
            scanned.app.category = "game";
            scanned.app.installed = true;
            scanned.app.closable = true;
            scanned.app.sessionModeHint = "game";
            scanned.app.sizeOnDiskBytes = g.sizeOnDiskBytes;

            if (const auto tsIt = timestamps.find(g.slug); tsIt != timestamps.end()) {
                scanned.app.lastPlayed = tsIt->second.lastPlayed;
                scanned.app.playtimeMinutes = tsIt->second.totalPlayedMinutes;
            }
            if (const auto mIt = metaByApp.find(g.slug); mIt != metaByApp.end()) {
                const HeroicLibraryMeta& m = mIt->second;
                if (!m.title.empty() && scanned.app.name == g.slug) {
                    scanned.app.name = m.title;
                    scanned.app.sortTitle = normalizeSortTitle(m.title);
                }
                scanned.app.releaseYear = m.releaseYear;
                scanned.app.genres = m.genres;

                // Resolve SHA-256 cached artwork files inside images-cache/.
                const auto tryCacheHash = [&](const std::string& hash, AppArtVariant variant) {
                    if (hash.empty()) return;
                    const size_t idx = appArtVariantIndex(variant);
                    if (scanned.artCandidates[idx]) return;
                    const std::filesystem::path p = imagesCacheDir / hash;
                    if (std::filesystem::is_regular_file(p, ec)) {
                        scanned.artCandidates[idx] = ArtCandidate{p, imagesCacheDir, {}, {}};
                    }
                };
                tryCacheHash(m.squareCacheHash, AppArtVariant::Capsule);
                tryCacheHash(m.coverCacheHash, AppArtVariant::Capsule);
                tryCacheHash(m.backgroundCacheHash, AppArtVariant::Hero);
                tryCacheHash(m.coverCacheHash, AppArtVariant::Hero);
                tryCacheHash(m.logoCacheHash, AppArtVariant::Logo);
                tryCacheHash(m.squareCacheHash, AppArtVariant::Icon);
            }

            // Local sideload artwork files: strictly restricted to heroicRoot (including
            // images-cache) or this sideload app's own verified local install/executable dir.
            std::vector<std::filesystem::path> sideloadTrustedRoots;
            sideloadTrustedRoots.push_back(heroicRoot);
            if (!g.installDir.empty() && !isRemoteUrl(g.installDir)) {
                const std::filesystem::path instDir(g.installDir);
                if (isSafeNonRootTrustedDirectory(instDir)) sideloadTrustedRoots.push_back(instDir);
            }
            if (!g.executable.empty() && !isRemoteUrl(g.executable)) {
                const std::filesystem::path exePath(g.executable);
                if (std::filesystem::is_regular_file(exePath, ec) && exePath.has_parent_path() &&
                    isSafeNonRootTrustedDirectory(exePath.parent_path())) {
                    sideloadTrustedRoots.push_back(exePath.parent_path());
                }
            }
            if (!g.artPath.empty() && !isRemoteUrl(g.artPath) &&
                !scanned.artCandidates[appArtVariantIndex(AppArtVariant::Capsule)]) {
                scanned.artCandidates[appArtVariantIndex(AppArtVariant::Capsule)] =
                    resolveContainedArtCandidate(std::filesystem::path(g.artPath),
                                                 sideloadTrustedRoots);
            }
            if (!g.heroArtPath.empty() && !isRemoteUrl(g.heroArtPath) &&
                !scanned.artCandidates[appArtVariantIndex(AppArtVariant::Hero)]) {
                scanned.artCandidates[appArtVariantIndex(AppArtVariant::Hero)] =
                    resolveContainedArtCandidate(std::filesystem::path(g.heroArtPath),
                                                 sideloadTrustedRoots);
            }

            if (!g.installDir.empty()) ctx.installDirs[g.id] = g.installDir;
            const std::string runner = g.runner.empty() ? "legendary" : g.runner;
            ctx.launchUris[g.id] = "heroic://launch/" + runner + "/" + g.slug;
            ctx.entries.push_back(std::move(scanned));
        }
    };

    const std::array<std::pair<std::filesystem::path, std::string_view>, 3> installedFiles = {{
        {heroicRoot / "legendaryConfig" / "legendary" / "installed.json", "legendary"},
        {heroicRoot / "gog_store" / "installed.json", "gog"},
        {heroicRoot / "nile_config" / "nile" / "installed.json", "nile"},
    }};
    for (const auto& [path, runner] : installedFiles) {
        const std::string text = readBoundedFile(path, size_t{4} * 1024U * 1024U);
        if (!text.empty()) ingestGames(parseHeroicInstalledJson(text, runner));
    }

    const std::string sideloadText =
        readBoundedFile(heroicRoot / "sideload_apps" / "library.json", size_t{4} * 1024U * 1024U);
    if (!sideloadText.empty()) ingestGames(parseHeroicSideloadJson(sideloadText));
}

void scanLutrisDirectories(const std::filesystem::path& configGamesDir,
                           const std::filesystem::path& cacheDir,
                           const std::filesystem::path& hicolorIconsDir, LauncherScanContext& ctx) {
    std::error_code ec;
    if (configGamesDir.empty() || !std::filesystem::is_directory(configGamesDir, ec)) return;

    const std::filesystem::path coverDir = cacheDir / "coverart";
    const std::filesystem::path bannerDir = cacheDir / "banners";

    for (const auto& entry : std::filesystem::directory_iterator(configGamesDir, ec)) {
        const auto ext = entry.path().extension();
        if (ext != ".yml" && ext != ".yaml") continue;
        const std::string text = readBoundedFile(entry.path(), size_t{256} * 1024U);
        if (text.empty()) continue;
        const auto parsed = parseLutrisYamlGame(text, entry.path().stem().string());
        if (!parsed || !ctx.seenAppIds.insert(parsed->id).second) continue;

        ScannedAppEntry scanned;
        scanned.app.id = parsed->id;
        scanned.app.kind = "game";
        scanned.app.name = parsed->name;
        scanned.app.sortTitle = normalizeSortTitle(parsed->name);
        scanned.app.source = "lutris";
        scanned.app.category = "game";
        scanned.app.installed = true;
        scanned.app.closable = true;
        scanned.app.sessionModeHint = "game";
        scanned.app.releaseYear = parsed->releaseYear;

        const std::vector<std::string> artExts = {".jpg", ".png", ".webp"};
        for (const std::string& ae : artExts) {
            const std::filesystem::path coverPath = coverDir / (parsed->slug + ae);
            if (!scanned.artCandidates[appArtVariantIndex(AppArtVariant::Capsule)] &&
                std::filesystem::is_regular_file(coverPath, ec)) {
                scanned.artCandidates[appArtVariantIndex(AppArtVariant::Capsule)] =
                    ArtCandidate{coverPath, coverDir, {}, {}};
            }
            const std::filesystem::path bannerPath = bannerDir / (parsed->slug + ae);
            if (!scanned.artCandidates[appArtVariantIndex(AppArtVariant::Hero)] &&
                std::filesystem::is_regular_file(bannerPath, ec)) {
                scanned.artCandidates[appArtVariantIndex(AppArtVariant::Hero)] =
                    ArtCandidate{bannerPath, bannerDir, {}, {}};
            }
        }
        if (!hicolorIconsDir.empty()) {
            const std::array<std::string, 3> iconSubpaths = {
                "256x256/apps/lutris_" + parsed->slug + ".png",
                "128x128/apps/lutris_" + parsed->slug + ".png",
                "64x64/apps/lutris_" + parsed->slug + ".png",
            };
            for (const std::string& rel : iconSubpaths) {
                const std::filesystem::path iconPath = hicolorIconsDir / rel;
                if (std::filesystem::is_regular_file(iconPath, ec)) {
                    scanned.artCandidates[appArtVariantIndex(AppArtVariant::Icon)] =
                        ArtCandidate{iconPath, hicolorIconsDir, {}, {}};
                    break;
                }
            }
        }

        if (!parsed->installDir.empty()) ctx.installDirs[parsed->id] = parsed->installDir;
        ctx.launchUris[parsed->id] = "lutris:rungame/" + parsed->slug;
        ctx.entries.push_back(std::move(scanned));
    }
}

void scanEpicManifestsDirectory(const std::filesystem::path& manifestsDir,
                                LauncherScanContext& ctx) {
    std::error_code ec;
    if (manifestsDir.empty() || !std::filesystem::is_directory(manifestsDir, ec)) return;

    for (const auto& entry : std::filesystem::directory_iterator(manifestsDir, ec)) {
        if (entry.path().extension() != ".item") continue;
        const auto parsed =
            parseEpicManifestItem(readBoundedFile(entry.path(), size_t{512} * 1024U));
        if (!parsed) continue;
        const std::string id = "epic:" + parsed->appName;
        if (!ctx.seenAppIds.insert(id).second) continue;

        ScannedAppEntry scanned;
        scanned.app.id = id;
        scanned.app.kind = "game";
        scanned.app.name = parsed->displayName;
        scanned.app.sortTitle = normalizeSortTitle(parsed->displayName);
        scanned.app.source = "epic";
        scanned.app.category = "game";
        scanned.app.installed = true;
        scanned.app.closable = true;
        scanned.app.sessionModeHint = "game";
        scanned.app.sizeOnDiskBytes = parsed->installSize;

        if (!parsed->installLocation.empty()) ctx.installDirs[id] = parsed->installLocation;
        const std::string uri = parsed->launchUri();
        if (!uri.empty()) ctx.launchUris[id] = uri;
        if (!parsed->installLocation.empty() && !parsed->launchExecutable.empty()) {
            ctx.launchExes[id] =
                joinRelativeNormalized(parsed->installLocation, parsed->launchExecutable).string();
        }
        ctx.entries.push_back(std::move(scanned));
    }
}

void scanGogInstallDirectory(const std::filesystem::path& installDir,
                             const std::filesystem::path& webcacheRoot, LauncherScanContext& ctx) {
    std::error_code ec;
    if (installDir.empty() || !std::filesystem::is_directory(installDir, ec)) return;

    for (const auto& entry : std::filesystem::directory_iterator(installDir, ec)) {
        const std::string fname = entry.path().filename().string();
        if (!fname.starts_with("goggame-") || !fname.ends_with(".info")) continue;
        const auto parsed = parseGogGameInfo(readBoundedFile(entry.path(), size_t{256} * 1024U));
        if (!parsed) continue;
        const std::string id = "gog:" + parsed->gameId;
        if (!ctx.seenAppIds.insert(id).second) continue;

        ScannedAppEntry scanned;
        scanned.app.id = id;
        scanned.app.kind = "game";
        scanned.app.name = parsed->name;
        scanned.app.sortTitle = normalizeSortTitle(parsed->name);
        scanned.app.source = "gog";
        scanned.app.category = "game";
        scanned.app.installed = true;
        scanned.app.closable = true;
        scanned.app.sessionModeHint = "game";

        // Look for local GOG Galaxy webcache images strictly inside webcacheRoot.
        if (!webcacheRoot.empty() && std::filesystem::is_directory(webcacheRoot, ec)) {
            const std::string gameKey = "gog_" + parsed->gameId;
            for (const auto& userDir : std::filesystem::directory_iterator(webcacheRoot, ec)) {
                if (!userDir.is_directory(ec)) continue;
                const std::filesystem::path gameCache = userDir.path() / gameKey;
                if (!std::filesystem::is_directory(gameCache, ec)) continue;
                for (const auto& img : std::filesystem::directory_iterator(gameCache, ec)) {
                    if (!img.is_regular_file(ec)) continue;
                    const std::string lowerName =
                        normalizeSortTitle(img.path().filename().string());
                    if (lowerName.find("vertical") != std::string::npos ||
                        lowerName.find("cover") != std::string::npos) {
                        if (!scanned.artCandidates[appArtVariantIndex(AppArtVariant::Capsule)]) {
                            scanned.artCandidates[appArtVariantIndex(AppArtVariant::Capsule)] =
                                ArtCandidate{img.path(), webcacheRoot, {}, {}};
                        }
                    } else if (lowerName.find("background") != std::string::npos ||
                               lowerName.find("hero") != std::string::npos) {
                        if (!scanned.artCandidates[appArtVariantIndex(AppArtVariant::Hero)]) {
                            scanned.artCandidates[appArtVariantIndex(AppArtVariant::Hero)] =
                                ArtCandidate{img.path(), webcacheRoot, {}, {}};
                        }
                    } else if (lowerName.find("logo") != std::string::npos) {
                        if (!scanned.artCandidates[appArtVariantIndex(AppArtVariant::Logo)]) {
                            scanned.artCandidates[appArtVariantIndex(AppArtVariant::Logo)] =
                                ArtCandidate{img.path(), webcacheRoot, {}, {}};
                        }
                    }
                }
            }
        }

        ctx.installDirs[id] = installDir.string();
        if (!parsed->primaryExecutable.empty()) {
            ctx.launchExes[id] =
                joinRelativeNormalized(installDir, parsed->primaryExecutable).string();
            if (!parsed->primaryArguments.empty()) ctx.launchArgs[id] = parsed->primaryArguments;
        }
        ctx.entries.push_back(std::move(scanned));
    }
}

void scanXboxPackageRoot(const std::filesystem::path& packageRoot,
                         const std::string& packageFamilyName, LauncherScanContext& ctx) {
    std::error_code ec;
    if (packageRoot.empty() || packageFamilyName.empty() ||
        !std::filesystem::is_directory(packageRoot, ec)) {
        return;
    }
    const std::string xmlText =
        readBoundedFile(packageRoot / "MicrosoftGame.config", size_t{256} * 1024U);
    if (xmlText.empty()) return;
    const auto cfg = parseXboxMicrosoftGameConfig(xmlText);
    if (!cfg) return;

    const std::string id = "xbox:" + packageFamilyName;
    if (!ctx.seenAppIds.insert(id).second) return;

    ScannedAppEntry scanned;
    scanned.app.id = id;
    scanned.app.kind = "game";
    scanned.app.name = cfg->displayName;
    scanned.app.sortTitle = normalizeSortTitle(cfg->displayName);
    scanned.app.source = "xbox";
    scanned.app.category = "game";
    scanned.app.installed = true;
    scanned.app.closable = true;
    scanned.app.sessionModeHint = "game";

    const auto tryPkgArt = [&](const std::string& rel, AppArtVariant variant) {
        if (rel.empty()) return;
        const size_t idx = appArtVariantIndex(variant);
        if (scanned.artCandidates[idx]) return;
        const std::filesystem::path full = joinRelativeNormalized(packageRoot, rel);
        if (std::filesystem::is_regular_file(full, ec)) {
            scanned.artCandidates[idx] = ArtCandidate{full, packageRoot, {}, {}};
        }
    };
    tryPkgArt(cfg->square480Logo, AppArtVariant::Capsule);
    tryPkgArt(cfg->square150Logo, AppArtVariant::Capsule);
    tryPkgArt(cfg->splashScreenImage, AppArtVariant::Hero);
    tryPkgArt(cfg->storeLogo, AppArtVariant::Icon);
    tryPkgArt(cfg->square150Logo, AppArtVariant::Icon);

    ctx.installDirs[id] = packageRoot.string();
    const std::string exeId = cfg->executableId.empty() ? "App" : cfg->executableId;
    ctx.xboxAumids[id] = packageFamilyName + "!" + exeId;
    ctx.entries.push_back(std::move(scanned));
}

} // namespace satellite::screen

// SPDX-License-Identifier: LGPL-3.0-or-later

// Thin Win32 collector, launcher, multi-launcher offline library scanner
// (Steam, Playnite 9/10 LiteDB v5 + Playnite 8, Heroic, Epic, GOG, Xbox/GDK),
// and event-driven watcher. Backed by LibraryIndexService (ThreadRole::Background,
// 5 s debounce, 32 MiB LRU art cache) so list() and library() never duplicate
// disk rescans and app names/paths are never written to logs.
#pragma once

#include "core/screen/apps_port.h"
#include "core/screen/library_index.h"
#include "core/screen/win_apps_decision.h"

#include <winsock2.h>
#include <windows.h>

#include "platform/windows/screen/win_dll_loader.h"

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace satellite::screen {

class WinAppsPort final : public IAppsPort {
  public:
    WinAppsPort();
    ~WinAppsPort() override;
    WinAppsPort(const WinAppsPort&) = delete;
    WinAppsPort& operator=(const WinAppsPort&) = delete;

    void setDiscoverLocalGames(bool enabled) override;
    std::vector<FoundApp> list() override;
    std::vector<FoundApp> library() override;
    std::optional<AppArtFile> appArt(const std::string& id, std::string_view variant) override;
    ArtLookupResult lookupArt(const std::string& id, std::string_view variant,
                              std::string_view ifNoneMatch = {},
                              bool allowFallback = true) override;
    uint64_t catalogVersion() const override;
    void requestLibraryRefresh(bool immediate = false) override;
    std::optional<int64_t> start(const std::string& id) override;
    void bringForward(const std::string& id) override;
    AppCloseAttempt askToClose(const std::string& id, bool force) override;
    void cancelStart(const std::string& id, bool force) override;
    void setChangeCallback(std::function<void()> changed) override;

    // Detailed detection snapshot for local Check now / Debug inspection; never logged.
    WinAppsEvaluation lastEvaluation() const;

    // Invoked on the watcher thread by SetWinEventHook.
    void onWindowEvent(HWND hwnd) noexcept;

  private:
    struct LocalizationCache {
        std::wstring filePath;
        uint64_t writeTime = 0;
        std::string title;
    };

    using DwmGetWindowAttributeFn = HRESULT(WINAPI*)(HWND, DWORD, PVOID, DWORD);

    void startWatcher();
    void stopWatcher();
    void watcherLoop();
    void armFastPoll(bool steamClosing);
    bool isAppRunningNow(const std::string& id);
    bool waitForAppExit(const std::string& id, int64_t timeoutMs);
    WinAppsEvaluation refreshLocked(bool seedInitial);
    WinAppsSnapshot collectSnapshot();
    LibraryScanResult scanLocalGamesCatalog();
    std::vector<FoundApp> buildMergedCatalog(bool capToMaxApps);
    std::vector<std::string> loadSteamLocalizedTitles(const std::string& steamDir,
                                                      const std::string& language);
    std::string resolvePlayniteExe();
    std::string resolveSteamDir();

    win::UniqueModule dwmMod_;
    DwmGetWindowAttributeFn dwmGetWindowAttr_ = nullptr;

    mutable std::mutex mtx_;
    HysteresisState steamHysteresis_;
    bool seeded_ = false;
    WinAppsEvaluation lastEval_;
    LocalizationCache locCache_;
    std::function<void()> onChanged_;

    mutable std::mutex metaMtx_;
    std::unordered_map<std::string, std::string> installDirsLower_;
    std::unordered_map<std::string, std::string> launchUris_;
    std::unordered_map<std::string, std::string> launchExes_;
    std::unordered_map<std::string, std::string> launchArgs_;
    std::unordered_map<std::string, std::string> xboxAumids_;

    std::unique_ptr<LibraryIndexService> libraryIndex_;

    HANDLE stopEvent_ = nullptr;
    HANDLE wakeEvent_ = nullptr;
    std::atomic<DWORD> watcherThreadId_{0};
    std::atomic<bool> eventsPending_{false};
    std::atomic<bool> discoverLocalGames_{true};
    std::atomic<int64_t> fastPollUntilMs_{0};
    std::atomic<bool> closingSteam_{false};
    std::thread watcherThread_;
};

} // namespace satellite::screen

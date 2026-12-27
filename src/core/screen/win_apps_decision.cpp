// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/win_apps_decision.h"

#include "core/bits.h"

#include <algorithm>
#include <cctype>

namespace satellite::screen {

namespace {

constexpr char asciiLower(char c) noexcept {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

constexpr bool isPathSlash(char c) noexcept { return c == '\\' || c == '/'; }

bool hexValue(char c, uint32_t& out) noexcept {
    if (c >= '0' && c <= '9') {
        out = static_cast<uint32_t>(c - '0');
        return true;
    }
    if (c >= 'a' && c <= 'f') {
        out = static_cast<uint32_t>(c - 'a' + 10);
        return true;
    }
    if (c >= 'A' && c <= 'F') {
        out = static_cast<uint32_t>(c - 'A' + 10);
        return true;
    }
    return false;
}

bool parseHex4(std::string_view s, size_t pos, uint32_t& out) noexcept {
    if (pos + 4 > s.size()) return false;
    uint32_t value = 0;
    for (size_t i = 0; i < 4; ++i) {
        uint32_t digit = 0;
        if (!hexValue(s[pos + i], digit)) return false;
        value = (value << 4U) | digit;
    }
    out = value;
    return true;
}

void appendUtf8(std::string& out, uint32_t codePoint) {
    if (codePoint <= 0x7FU) {
        out.push_back(static_cast<char>(codePoint));
    } else if (codePoint <= 0x7FFU) {
        out.push_back(static_cast<char>(0xC0U | ((codePoint >> 6U) & 0x1FU)));
        out.push_back(static_cast<char>(0x80U | (codePoint & 0x3FU)));
    } else if (codePoint <= 0xFFFFU) {
        out.push_back(static_cast<char>(0xE0U | ((codePoint >> 12U) & 0x0FU)));
        out.push_back(static_cast<char>(0x80U | ((codePoint >> 6U) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | (codePoint & 0x3FU)));
    } else if (codePoint <= 0x10FFFFU) {
        out.push_back(static_cast<char>(0xF0U | ((codePoint >> 18U) & 0x07U)));
        out.push_back(static_cast<char>(0x80U | ((codePoint >> 12U) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | ((codePoint >> 6U) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | (codePoint & 0x3FU)));
    }
}

bool isWhitespace(char c) noexcept { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

const WinInstalledProduct* findProduct(const WinAppsSnapshot& snapshot, std::string_view id) {
    for (const WinInstalledProduct& p : snapshot.installedProducts) {
        if (p.id == id) return &p;
    }
    return nullptr;
}

bool matchesSteamTitle(std::string_view title, const std::vector<std::string>& localizedTitles) {
    if (title.empty()) return false;
    if (asciiEqualCi(title, STEAM_BP_DEFAULT_TITLE)) return true;
    for (const std::string& candidate : localizedTitles) {
        if (!candidate.empty() && (title == candidate || asciiEqualCi(title, candidate))) {
            return true;
        }
    }
    return false;
}

bool windowCoversAnyMonitor(const WinRect& window, const std::vector<WinMonitorInfo>& monitors) {
    for (const WinMonitorInfo& monitor : monitors) {
        if (rectCoversMonitor(window, monitor.rect)) return true;
    }
    return false;
}

WinAppEvaluation evaluateDesktop() {
    WinAppEvaluation eval;
    eval.id = std::string(DESKTOP_APP_ID);
    eval.kind = std::string(DESKTOP_APP_ID);
    eval.name = "Desktop";
    eval.offered = true;
    eval.rawRunning = true;
    eval.running = true;
    eval.matchReason = WinMatchReason::AlwaysRunning;
    return eval;
}

WinAppEvaluation evaluateSteam(const WinAppsSnapshot& snapshot, HysteresisState& hysteresis,
                               int64_t nowMs, bool seedInitial, bool closingSteam) {
    WinAppEvaluation eval;
    eval.id = std::string(STEAM_APP_ID);
    eval.kind = std::string(STEAM_APP_KIND);
    eval.name = std::string(STEAM_APP_NAME);

    const WinInstalledProduct* product = findProduct(snapshot, STEAM_APP_ID);
    if (product == nullptr || product->installDir.empty()) {
        hysteresis = {};
        return eval;
    }

    eval.offered = true;
    eval.installSource = product->source;
    eval.detectedPath = product->installDir;

    std::vector<uint32_t> helperPids;
    for (const WinProcessInfo& proc : snapshot.processes) {
        const bool isHelper = asciiEqualCi(winPathFileName(proc.imagePath), STEAM_HELPER_EXE);
        const bool inSteamDir = winPathIsUnderDirectory(proc.imagePath, product->installDir);
        if (isHelper && inSteamDir) helperPids.push_back(proc.pid);
    }

    const WinWindowInfo* titleMatch = nullptr;
    const WinWindowInfo* monitorMatch = nullptr;
    for (const WinWindowInfo& win : snapshot.topLevelWindows) {
        // Hidden or DWM-cloaked background SDL_app windows must never keep Big Picture stuck
        // running.
        if (!win.visible || win.cloaked) continue;
        if (!asciiEqualCi(win.className, STEAM_BP_WINDOW_CLASS)) continue;
        const bool ownedBySteam =
            std::find(helperPids.begin(), helperPids.end(), win.ownerPid) != helperPids.end();
        if (!ownedBySteam) continue;

        if (matchesSteamTitle(win.title, product->localizedTitles)) {
            titleMatch = &win;
            break;
        }
        if (monitorMatch == nullptr && windowCoversAnyMonitor(win.rect, snapshot.monitors)) {
            monitorMatch = &win;
        }
    }

    if (titleMatch != nullptr) {
        eval.rawRunning = true;
        eval.matchReason = WinMatchReason::WindowTitleMatch;
        eval.matchedPid = titleMatch->ownerPid;
        eval.matchedHwnd = titleMatch->hwnd;
        eval.matchedWindowClass = titleMatch->className;
        eval.matchedWindowTitle = titleMatch->title;
    } else if (monitorMatch != nullptr) {
        eval.rawRunning = true;
        eval.matchReason = WinMatchReason::WindowCoversMonitor;
        eval.matchedPid = monitorMatch->ownerPid;
        eval.matchedHwnd = monitorMatch->hwnd;
        eval.matchedWindowClass = monitorMatch->className;
        eval.matchedWindowTitle = monitorMatch->title;
    }

    if (seedInitial) {
        hysteresis.confirmed = eval.rawRunning;
        hysteresis.pendingSinceMs.reset();
        eval.running = eval.rawRunning;
    } else {
        const int64_t leaveMs =
            closingSteam ? STEAM_CLOSING_LEAVE_HYSTERESIS_MS : STEAM_LEAVE_HYSTERESIS_MS;
        eval.running =
            stepHysteresis(hysteresis, eval.rawRunning, nowMs, STEAM_ENTER_HYSTERESIS_MS, leaveMs);
    }
    return eval;
}

WinAppEvaluation evaluatePlaynite(const WinAppsSnapshot& snapshot) {
    WinAppEvaluation eval;
    eval.id = std::string(PLAYNITE_APP_ID);
    eval.kind = std::string(PLAYNITE_APP_KIND);
    eval.name = std::string(PLAYNITE_APP_NAME);

    const WinInstalledProduct* product = findProduct(snapshot, PLAYNITE_APP_ID);
    if (product == nullptr || (product->executable.empty() && product->installDir.empty())) {
        return eval;
    }

    eval.offered = true;
    eval.installSource = product->source;
    eval.detectedPath = !product->executable.empty() ? product->executable : product->installDir;

    for (const WinProcessInfo& proc : snapshot.processes) {
        if (asciiEqualCi(winPathFileName(proc.imagePath), PLAYNITE_FULLSCREEN_EXE)) {
            eval.rawRunning = true;
            eval.running = true;
            eval.matchReason = WinMatchReason::ProcessRunning;
            eval.matchedPid = proc.pid;
            break;
        }
    }
    return eval;
}

} // namespace

const char* winInstallSourceName(WinInstallSource source) noexcept {
    switch (source) {
    case WinInstallSource::None:
        return "none";
    case WinInstallSource::SteamRegistry:
        return "steamRegistry";
    case WinInstallSource::RunningProcess:
        return "runningProcess";
    case WinInstallSource::UriHandler:
        return "uriHandler";
    case WinInstallSource::UninstallRegistry:
        return "uninstallRegistry";
    case WinInstallSource::DefaultLocalAppData:
        return "defaultLocalAppData";
    }
    return "none";
}

const char* winMatchReasonName(WinMatchReason reason) noexcept {
    switch (reason) {
    case WinMatchReason::None:
        return "none";
    case WinMatchReason::AlwaysRunning:
        return "alwaysRunning";
    case WinMatchReason::WindowTitleMatch:
        return "windowTitle";
    case WinMatchReason::WindowCoversMonitor:
        return "monitorRect";
    case WinMatchReason::ProcessRunning:
        return "processRunning";
    }
    return "none";
}

bool asciiEqualCi(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (asciiLower(a[i]) != asciiLower(b[i])) return false;
    }
    return true;
}

bool asciiStartsWithCi(std::string_view text, std::string_view prefix) noexcept {
    if (text.size() < prefix.size()) return false;
    for (size_t i = 0; i < prefix.size(); ++i) {
        if (asciiLower(text[i]) != asciiLower(prefix[i])) return false;
    }
    return true;
}

std::string_view winPathFileName(std::string_view path) noexcept {
    size_t end = path.size();
    while (end > 0 && isPathSlash(path[end - 1])) --end;
    size_t pos = end;
    while (pos > 0 && !isPathSlash(path[pos - 1])) --pos;
    path.remove_suffix(path.size() - end);
    path.remove_prefix(pos);
    return path;
}

std::string winPathDirectory(std::string_view path) {
    size_t end = path.size();
    while (end > 0 && isPathSlash(path[end - 1])) --end;
    size_t pos = end;
    while (pos > 0 && !isPathSlash(path[pos - 1])) --pos;
    if (pos == 0) return {};
    while (pos > 1 && isPathSlash(path[pos - 1])) --pos;
    // Keep trailing slash on drive root like "C:\".
    if (pos == 2 && path[1] == ':') return std::string(path.substr(0, 3));
    return std::string(path.substr(0, pos));
}

bool winPathIsUnderDirectory(std::string_view path, std::string_view dir) noexcept {
    if (path.empty() || dir.empty()) return false;
    size_t dirLen = dir.size();
    while (dirLen > 0 && isPathSlash(dir[dirLen - 1])) --dirLen;
    if (dirLen == 0) return false;
    if (path.size() <= dirLen + 1) return false;

    for (size_t i = 0; i < dirLen; ++i) {
        const char a = path[i];
        const char b = dir[i];
        if (isPathSlash(a) && isPathSlash(b)) continue;
        if (asciiLower(a) != asciiLower(b)) return false;
    }
    return isPathSlash(path[dirLen]);
}

std::string extractWinExePathFromCommandLine(std::string_view commandLine) {
    size_t start = 0;
    while (start < commandLine.size() && isWhitespace(commandLine[start])) ++start;
    if (start >= commandLine.size()) return {};

    if (commandLine[start] == '"') {
        const size_t close = commandLine.find('"', start + 1);
        if (close == std::string_view::npos || close == start + 1) return {};
        return std::string(commandLine.substr(start + 1, close - start - 1));
    }

    size_t end = start;
    while (end < commandLine.size() && !isWhitespace(commandLine[end])) ++end;
    return std::string(commandLine.substr(start, end - start));
}

std::optional<std::string> parseSteamBigPictureTitle(std::string_view localizationContent) {
    const std::string needle = "\"" + std::string(STEAM_LOCALIZATION_TITLE_KEY) + "\"";
    const size_t keyPos = localizationContent.find(needle);
    if (keyPos == std::string_view::npos) return std::nullopt;

    size_t pos = keyPos + needle.size();
    while (pos < localizationContent.size() && isWhitespace(localizationContent[pos])) ++pos;
    if (pos >= localizationContent.size() || localizationContent[pos] != ':') return std::nullopt;
    ++pos;
    while (pos < localizationContent.size() && isWhitespace(localizationContent[pos])) ++pos;
    if (pos >= localizationContent.size() || localizationContent[pos] != '"') return std::nullopt;
    ++pos;

    std::string out;
    while (pos < localizationContent.size()) {
        const char ch = localizationContent[pos++];
        if (ch == '"') {
            return out.empty() ? std::nullopt : std::optional<std::string>(std::move(out));
        }
        if (ch != '\\') {
            out.push_back(ch);
            continue;
        }
        if (pos >= localizationContent.size()) return std::nullopt;
        char esc = localizationContent[pos++];
        // Webpack bundles wrap JSON inside single-quoted JS strings, so JSON
        // escapes appear double-backslashed (e.g. \\uXXXX or \\").
        if (esc == '\\' && pos < localizationContent.size()) {
            const char next = localizationContent[pos];
            if (next == 'u' || next == '"' || next == '/' || next == 'n' || next == 'r' ||
                next == 't') {
                esc = localizationContent[pos++];
            } else {
                out.push_back('\\');
                continue;
            }
        }
        switch (esc) {
        case '"':
        case '\'':
        case '\\':
        case '/':
            out.push_back(esc);
            break;
        case 'n':
            out.push_back('\n');
            break;
        case 'r':
            out.push_back('\r');
            break;
        case 't':
            out.push_back('\t');
            break;
        case 'u': {
            uint32_t unit = 0;
            if (!parseHex4(localizationContent, pos, unit)) return std::nullopt;
            pos += 4;
            if (unit >= 0xD800U && unit <= 0xDBFFU) {
                // High surrogate: consume trailing \uXXXX (or \\uXXXX) low surrogate.
                size_t lowStart = pos;
                if (lowStart + 1 < localizationContent.size() &&
                    localizationContent[lowStart] == '\\' &&
                    localizationContent[lowStart + 1] == '\\') {
                    ++lowStart;
                }
                uint32_t low = 0;
                if (lowStart + 6 <= localizationContent.size() &&
                    localizationContent[lowStart] == '\\' &&
                    localizationContent[lowStart + 1] == 'u' &&
                    parseHex4(localizationContent, lowStart + 2, low) && low >= 0xDC00U &&
                    low <= 0xDFFFU) {
                    const uint32_t cp = 0x10000U + (((unit - 0xD800U) << 10U) | (low - 0xDC00U));
                    appendUtf8(out, cp);
                    pos = lowStart + 6;
                    break;
                }
            }
            appendUtf8(out, unit);
            break;
        }
        default:
            out.push_back(esc);
            break;
        }
    }
    return std::nullopt;
}

bool rectCoversMonitor(const WinRect& window, const WinRect& monitor,
                       int32_t tolerancePx) noexcept {
    const bool validMonitor = monitor.right > monitor.left && monitor.bottom > monitor.top;
    if (!validMonitor) return false;
    const bool coversLeft = window.left <= monitor.left + tolerancePx;
    const bool coversTop = window.top <= monitor.top + tolerancePx;
    const bool coversRight = window.right >= monitor.right - tolerancePx;
    const bool coversBottom = window.bottom >= monitor.bottom - tolerancePx;
    return coversLeft && coversTop && coversRight && coversBottom;
}

bool stepHysteresis(HysteresisState& state, bool rawRunning, int64_t nowMs, int64_t enterMs,
                    int64_t leaveMs) noexcept {
    if (rawRunning == state.confirmed) {
        state.pendingSinceMs.reset();
        return state.confirmed;
    }
    if (!state.pendingSinceMs) { state.pendingSinceMs = nowMs; }
    const int64_t requiredMs = rawRunning ? enterMs : leaveMs;
    if (nowMs - *state.pendingSinceMs >= requiredMs) {
        state.confirmed = rawRunning;
        state.pendingSinceMs.reset();
    }
    return state.confirmed;
}

std::optional<int64_t> hysteresisNextTransitionMs(const HysteresisState& state, int64_t enterMs,
                                                  int64_t leaveMs) noexcept {
    if (!state.pendingSinceMs) return std::nullopt;
    const int64_t requiredMs = state.confirmed ? leaveMs : enterMs;
    return *state.pendingSinceMs + requiredMs;
}

bool isWinProcessTargetSafe(const WinProcessIdentity& target, uint32_t selfPid,
                            std::string_view expectedExeName,
                            std::string_view expectedDir) noexcept {
    if (!isProcessKillSafe(target.pid, selfPid, target.imagePath)) return false;
    if (expectedExeName.empty()) return false;
    if (!asciiEqualCi(winPathFileName(target.imagePath), expectedExeName)) return false;
    if (!expectedDir.empty() && !winPathIsUnderDirectory(target.imagePath, expectedDir)) {
        return false;
    }
    return true;
}

bool winProcessIdentityMatches(const WinProcessIdentity& before,
                               const WinProcessIdentity& after) noexcept {
    return before.pid != 0U && before.pid == after.pid && before.createTime100ns != 0U &&
           before.createTime100ns == after.createTime100ns &&
           asciiEqualCi(before.imagePath, after.imagePath);
}

WinAppsEvaluation evaluateWinAppsSnapshot(const WinAppsSnapshot& snapshot,
                                          HysteresisState& steamHysteresis, int64_t nowMs,
                                          bool seedInitial, bool closingSteam) {
    WinAppsEvaluation result;
    result.details.reserve(3);
    result.details.push_back(evaluateDesktop());
    result.details.push_back(
        evaluateSteam(snapshot, steamHysteresis, nowMs, seedInitial, closingSteam));
    result.details.push_back(evaluatePlaynite(snapshot));

    for (const WinAppEvaluation& app : result.details) {
        if (!app.offered) continue;
        result.listed.push_back(FoundApp{app.id, app.kind, app.name, app.running});
    }
    return result;
}

} // namespace satellite::screen

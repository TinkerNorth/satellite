// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure offline Lutris JSON/YAML, Epic .item, GOG goggame-*.info, Xbox
// MicrosoftGame.config XML, and Linux XDG .desktop manifest parsers.
#include "core/screen/steam_vdf.h"

#include "core/json.h"
#include "core/screen/parsers/parser_common.h"

#include <cctype>
#include <charconv>

namespace satellite::screen {

namespace {

using namespace parsers;

void appendUtf8CodePoint(std::string& out, uint32_t cp) {
    if (cp == 0U || (cp < 0x20U && cp != '\t' && cp != '\n' && cp != '\r') ||
        (cp >= 0xD800U && cp <= 0xDFFFU) || cp > 0x10FFFFU) {
        return;
    }
    if (cp <= 0x7FU) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FFU) {
        out.push_back(static_cast<char>(0xC0U | ((cp >> 6U) & 0x1FU)));
        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    } else if (cp <= 0xFFFFU) {
        out.push_back(static_cast<char>(0xE0U | ((cp >> 12U) & 0x0FU)));
        out.push_back(static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    } else {
        out.push_back(static_cast<char>(0xF0U | ((cp >> 18U) & 0x07U)));
        out.push_back(static_cast<char>(0x80U | ((cp >> 12U) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    }
}

std::string decodeXmlEntities(std::string_view input) {
    std::string out;
    out.reserve(input.size());
    size_t i = 0;
    while (i < input.size()) {
        if (input[i] == '&') {
            const std::string_view rem = input.substr(i);
            if (rem.starts_with("&amp;")) {
                out.push_back('&');
                i += 5U;
                continue;
            }
            if (rem.starts_with("&lt;")) {
                out.push_back('<');
                i += 4U;
                continue;
            }
            if (rem.starts_with("&gt;")) {
                out.push_back('>');
                i += 4U;
                continue;
            }
            if (rem.starts_with("&quot;")) {
                out.push_back('"');
                i += 6U;
                continue;
            }
            if (rem.starts_with("&apos;")) {
                out.push_back('\'');
                i += 6U;
                continue;
            }
            if (rem.starts_with("&#")) {
                const size_t semi = rem.find(';');
                if (semi != std::string_view::npos && semi > 2U && semi <= 12U) {
                    const bool hex = rem[2] == 'x' || rem[2] == 'X';
                    const std::string_view digits =
                        rem.substr(hex ? 3U : 2U, semi - (hex ? 3U : 2U));
                    uint32_t cp = 0;
                    if (!digits.empty()) {
                        const auto [ptr, ec] = std::from_chars(
                            digits.data(), digits.data() + digits.size(), cp, hex ? 16 : 10);
                        if (ec == std::errc{} && ptr == digits.data() + digits.size()) {
                            appendUtf8CodePoint(out, cp);
                            i += semi + 1U;
                            continue;
                        }
                    }
                }
            }
        }
        out.push_back(input[i]);
        ++i;
    }
    return out;
}

std::string extractXmlAttr(std::string_view tagBody, std::string_view attrName) {
    size_t pos = 0;
    while (pos < tagBody.size()) {
        while (pos < tagBody.size() &&
               std::isspace(static_cast<unsigned char>(tagBody[pos])) != 0) {
            ++pos;
        }
        const size_t nameStart = pos;
        while (pos < tagBody.size() && tagBody[pos] != '=' && tagBody[pos] != '/' &&
               std::isspace(static_cast<unsigned char>(tagBody[pos])) == 0) {
            ++pos;
        }
        const std::string_view name = tagBody.substr(nameStart, pos - nameStart);
        while (pos < tagBody.size() &&
               std::isspace(static_cast<unsigned char>(tagBody[pos])) != 0) {
            ++pos;
        }
        if (pos >= tagBody.size() || tagBody[pos] != '=') {
            if (pos < tagBody.size()) ++pos;
            continue;
        }
        ++pos;
        while (pos < tagBody.size() &&
               std::isspace(static_cast<unsigned char>(tagBody[pos])) != 0) {
            ++pos;
        }
        if (pos >= tagBody.size()) break;
        const char quote = tagBody[pos];
        if (quote != '"' && quote != '\'') continue;
        ++pos;
        const size_t valStart = pos;
        while (pos < tagBody.size() && tagBody[pos] != quote) ++pos;
        const std::string_view val = tagBody.substr(valStart, pos - valStart);
        if (pos < tagBody.size()) ++pos;
        if (eqCi(name, attrName)) return decodeXmlEntities(val);
    }
    return {};
}

std::string unquoteYamlScalar(std::string_view raw) {
    raw = trimSv(raw);
    if (raw.size() >= 2U && ((raw.front() == '"' && raw.back() == '"') ||
                             (raw.front() == '\'' && raw.back() == '\''))) {
        raw.remove_prefix(1U);
        raw.remove_suffix(1U);
    }
    return std::string(raw);
}

} // namespace

std::vector<DiscoveredLauncherGame> parseLutrisGamesJson(std::string_view jsonText) {
    std::vector<DiscoveredLauncherGame> out;
    Json root;
    if (!jsonParse(std::string(jsonText), root) || !root.is_array()) return out;
    for (const Json& item : root) {
        if (!item.is_object()) continue;
        if (item.contains("installed") && !jsonBool(item, "installed", true)) continue;
        std::string slug = jsonStr(item, "slug");
        if (slug.empty()) slug = jsonStr(item, "id");
        const std::string name = jsonStr(item, "name");
        if (slug.empty() || name.empty()) continue;
        DiscoveredLauncherGame g;
        g.id = "lutris:" + slug;
        g.source = "lutris";
        g.slug = slug;
        g.name = name;
        g.installDir = jsonStr(item, "directory");
        g.runner = jsonStr(item, "runner");
        out.push_back(std::move(g));
    }
    return out;
}

std::optional<DiscoveredLauncherGame> parseLutrisYamlGame(std::string_view yamlText,
                                                          std::string_view filenameStem) {
    DiscoveredLauncherGame g;
    g.source = "lutris";
    std::string currentSection;

    size_t pos = 0;
    while (pos < yamlText.size()) {
        size_t eol = yamlText.find('\n', pos);
        std::string_view line = (eol == std::string_view::npos) ? yamlText.substr(pos)
                                                                : yamlText.substr(pos, eol - pos);
        pos = (eol == std::string_view::npos) ? yamlText.size() : (eol + 1U);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1U);

        size_t indent = 0;
        while (indent < line.size() && line[indent] == ' ') ++indent;
        std::string_view content = line.substr(indent);
        if (content.empty() || content.front() == '#') continue;

        const size_t colon = content.find(':');
        if (colon == std::string_view::npos) continue;
        const std::string_view key = trimSv(content.substr(0, colon));
        const std::string_view rest = trimSv(content.substr(colon + 1U));

        if (indent == 0U) {
            if (rest.empty()) {
                currentSection = std::string(key);
                continue;
            }
            currentSection.clear();
            const std::string val = unquoteYamlScalar(rest);
            if (eqCi(key, "name")) {
                g.name = val;
            } else if (eqCi(key, "game_slug") || eqCi(key, "slug")) {
                g.slug = val;
            } else if (eqCi(key, "runner")) {
                g.runner = val;
            } else if (eqCi(key, "year")) {
                if (const auto y = parseU64(val); y && *y >= 1970U && *y <= 2100U) {
                    g.releaseYear = static_cast<uint16_t>(*y);
                }
            } else if (eqCi(key, "hidden") && eqCi(val, "true")) {
                g.hidden = true;
            }
        } else if (eqCi(currentSection, "game")) {
            const std::string val = unquoteYamlScalar(rest);
            if (eqCi(key, "exe")) {
                g.executable = val;
            } else if (eqCi(key, "working_dir") || eqCi(key, "prefix")) {
                if (g.installDir.empty() || eqCi(key, "working_dir")) g.installDir = val;
            }
        }
    }

    if (g.hidden) return std::nullopt;
    if (g.slug.empty() && !filenameStem.empty()) {
        std::string_view stem = filenameStem;
        const size_t dash = stem.rfind('-');
        if (dash != std::string_view::npos && dash > 0U && isAllDigits(stem.substr(dash + 1U))) {
            stem = stem.substr(0, dash);
        }
        g.slug = std::string(stem);
    }
    if (g.slug.empty()) return std::nullopt;
    if (g.name.empty()) g.name = g.slug;
    g.id = "lutris:" + g.slug;
    return g;
}

std::string EpicManifestItem::launchUri() const {
    if (catalogNamespace.empty() || catalogItemId.empty() || appName.empty()) return {};
    return "com.epicgames.launcher://apps/" + catalogNamespace + "%3A" + catalogItemId + "%3A" +
           appName + "?action=launch&silent=true";
}

std::optional<EpicManifestItem> parseEpicManifestItem(std::string_view jsonText) {
    Json obj;
    if (!jsonParse(std::string(jsonText), obj) || !obj.is_object()) return std::nullopt;
    if (jsonBool(obj, "bIsIncompleteInstall", false)) return std::nullopt;

    const std::string appName = jsonStr(obj, "AppName");
    const std::string displayName = jsonStr(obj, "DisplayName");
    if (appName.empty() || displayName.empty()) return std::nullopt;

    const std::string mainGame = jsonStr(obj, "MainGameAppName");
    if (!mainGame.empty() && mainGame != appName) return std::nullopt;

    if (obj.contains("AppCategories") && obj["AppCategories"].is_array() &&
        !obj["AppCategories"].empty()) {
        bool hasGames = false;
        for (const Json& cat : obj["AppCategories"]) {
            if (cat.is_string() && eqCi(cat.get<std::string>(), "games")) {
                hasGames = true;
                break;
            }
        }
        if (!hasGames) return std::nullopt;
    }

    EpicManifestItem item;
    item.appName = appName;
    item.displayName = displayName;
    item.installLocation = jsonStr(obj, "InstallLocation");
    item.launchExecutable = jsonStr(obj, "LaunchExecutable");
    item.catalogNamespace = jsonStr(obj, "CatalogNamespace");
    item.catalogItemId = jsonStr(obj, "CatalogItemId");
    uint64_t sz = 0;
    if (jsonTryU64(obj, "InstallSize", sz)) item.installSize = sz;
    return item;
}

std::optional<GogGameInfo> parseGogGameInfo(std::string_view jsonText) {
    Json obj;
    if (!jsonParse(std::string(jsonText), obj) || !obj.is_object()) return std::nullopt;
    const std::string gameId = jsonStr(obj, "gameId");
    const std::string name = jsonStr(obj, "name");
    if (gameId.empty() || name.empty()) return std::nullopt;

    const std::string rootGameId = jsonStr(obj, "rootGameId");
    if (!rootGameId.empty() && rootGameId != gameId) return std::nullopt;

    GogGameInfo info;
    info.gameId = gameId;
    info.name = name;
    if (obj.contains("playTasks") && obj["playTasks"].is_array()) {
        const Json* fallback = nullptr;
        const Json* primary = nullptr;
        for (const Json& task : obj["playTasks"]) {
            if (!task.is_object()) continue;
            if (!eqCi(jsonStr(task, "type"), "FileTask")) continue;
            if (jsonStr(task, "path").empty()) continue;
            if (jsonBool(task, "isPrimary", false)) {
                primary = &task;
                break;
            }
            if (fallback == nullptr) fallback = &task;
        }
        const Json* chosen = primary != nullptr ? primary : fallback;
        if (chosen != nullptr) {
            info.primaryExecutable = jsonStr(*chosen, "path");
            info.primaryArguments = jsonStr(*chosen, "arguments");
            info.workingDir = jsonStr(*chosen, "workingDir");
        }
    }
    return info;
}

std::optional<XboxGameConfig> parseXboxMicrosoftGameConfig(std::string_view xmlText) {
    XboxGameConfig cfg;
    size_t pos = 0;
    while (pos < xmlText.size()) {
        const size_t lt = xmlText.find('<', pos);
        if (lt == std::string_view::npos) break;
        if (xmlText.substr(lt).starts_with("<!--")) {
            const size_t endComment = xmlText.find("-->", lt + 4U);
            if (endComment == std::string_view::npos) break;
            pos = endComment + 3U;
            continue;
        }
        // Scan to closing '>' while respecting quoted attribute values.
        size_t gt = lt + 1U;
        char inQuote = '\0';
        while (gt < xmlText.size()) {
            const char c = xmlText[gt];
            if (inQuote != '\0') {
                if (c == inQuote) inQuote = '\0';
            } else if (c == '"' || c == '\'') {
                inQuote = c;
            } else if (c == '>') {
                break;
            }
            ++gt;
        }
        if (gt >= xmlText.size()) break;
        const std::string_view inner = trimSv(xmlText.substr(lt + 1U, gt - lt - 1U));
        pos = gt + 1U;
        if (inner.empty() || inner.front() == '?' || inner.front() == '!' || inner.front() == '/') {
            continue;
        }
        size_t nameEnd = 0;
        while (nameEnd < inner.size() && inner[nameEnd] != '/' &&
               std::isspace(static_cast<unsigned char>(inner[nameEnd])) == 0) {
            ++nameEnd;
        }
        const std::string_view tagName = inner.substr(0, nameEnd);
        const std::string_view attrs = inner.substr(nameEnd);

        if (eqCi(tagName, "Identity")) {
            if (cfg.identityName.empty()) cfg.identityName = extractXmlAttr(attrs, "Name");
        } else if (eqCi(tagName, "ShellVisuals")) {
            if (cfg.displayName.empty()) {
                cfg.displayName = extractXmlAttr(attrs, "DefaultDisplayName");
            }
            if (cfg.square480Logo.empty()) {
                cfg.square480Logo =
                    sanitizeOfflineLocalPath(extractXmlAttr(attrs, "Square480x480Logo"));
            }
            if (cfg.square150Logo.empty()) {
                cfg.square150Logo =
                    sanitizeOfflineLocalPath(extractXmlAttr(attrs, "Square150x150Logo"));
            }
            if (cfg.splashScreenImage.empty()) {
                cfg.splashScreenImage =
                    sanitizeOfflineLocalPath(extractXmlAttr(attrs, "SplashScreenImage"));
            }
            if (cfg.storeLogo.empty()) {
                cfg.storeLogo = sanitizeOfflineLocalPath(extractXmlAttr(attrs, "StoreLogo"));
            }
        } else if (eqCi(tagName, "Executable")) {
            if (cfg.executableName.empty()) {
                cfg.executableName = extractXmlAttr(attrs, "Name");
                cfg.executableId = extractXmlAttr(attrs, "Id");
            }
        }
    }
    if (cfg.displayName.empty()) return std::nullopt;
    return cfg;
}

std::optional<XdgDesktopGameEntry> parseXdgDesktopGameEntry(std::string_view desktopText,
                                                            std::string_view filenameStem) {
    if (filenameStem.empty()) return std::nullopt;
    bool inDesktopEntry = false;
    bool isApplication = false;
    bool isGame = false;
    bool noDisplay = false;
    bool hidden = false;
    XdgDesktopGameEntry entry;
    entry.id = "xdg:" + std::string(filenameStem);

    size_t pos = 0;
    while (pos < desktopText.size()) {
        const size_t eol = desktopText.find('\n', pos);
        std::string_view line = (eol == std::string_view::npos)
                                    ? desktopText.substr(pos)
                                    : desktopText.substr(pos, eol - pos);
        pos = (eol == std::string_view::npos) ? desktopText.size() : (eol + 1U);
        line = trimSv(line);
        if (line.empty() || line.front() == '#') continue;
        if (line.front() == '[' && line.back() == ']') {
            inDesktopEntry = (line == "[Desktop Entry]");
            continue;
        }
        if (!inDesktopEntry) continue;
        const size_t eq = line.find('=');
        if (eq == std::string_view::npos) continue;
        const std::string_view key = trimSv(line.substr(0, eq));
        const std::string_view val = trimSv(line.substr(eq + 1U));

        if (key == "Type") {
            isApplication = (val == "Application");
        } else if (key == "NoDisplay") {
            noDisplay = eqCi(val, "true");
        } else if (key == "Hidden") {
            hidden = eqCi(val, "true");
        } else if (key == "Name" && entry.name.empty()) {
            entry.name = std::string(val);
        } else if (key == "Exec" && entry.execCommand.empty()) {
            entry.execCommand = std::string(val);
        } else if (key == "Icon" && entry.iconName.empty()) {
            entry.iconName = std::string(val);
        } else if (key == "Path" && entry.workingDir.empty()) {
            entry.workingDir = std::string(val);
        } else if (key == "Categories") {
            size_t cpos = 0;
            while (cpos <= val.size()) {
                const size_t semi = val.find(';', cpos);
                const std::string_view cat = (semi == std::string_view::npos)
                                                 ? val.substr(cpos)
                                                 : val.substr(cpos, semi - cpos);
                if (cat == "Game") {
                    isGame = true;
                    break;
                }
                if (semi == std::string_view::npos) break;
                cpos = semi + 1U;
            }
        }
    }
    if (!isApplication || !isGame || noDisplay || hidden || entry.name.empty() ||
        entry.execCommand.empty()) {
        return std::nullopt;
    }
    return entry;
}

} // namespace satellite::screen

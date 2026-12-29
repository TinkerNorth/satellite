// SPDX-License-Identifier: LGPL-3.0-or-later

#include "core/github_release.h"

#include "core/json.h"
#include "core/time_util.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <ctime>
#include <sstream>

using satellite::Json;
using satellite::jsonBool;
using satellite::jsonParse;
using satellite::jsonStr;

namespace {

GitHubAsset readAsset(const Json& a) {
    GitHubAsset out;
    out.name = jsonStr(a, "name");
    out.browserUrl = jsonStr(a, "browser_download_url");
    if (auto it = a.find("size"); it != a.end() && it->is_number()) {
        out.size = it->get<uint64_t>();
    }
    out.contentType = jsonStr(a, "content_type");
    return out;
}

GitHubRelease readRelease(const Json& r) {
    GitHubRelease out;
    out.tagName = jsonStr(r, "tag_name");
    out.name = jsonStr(r, "name");
    out.prerelease = jsonBool(r, "prerelease");
    out.draft = jsonBool(r, "draft");
    out.publishedAt = jsonStr(r, "published_at");
    out.body = jsonStr(r, "body");
    out.htmlUrl = jsonStr(r, "html_url");
    if (auto it = r.find("assets"); it != r.end() && it->is_array()) {
        for (const auto& a : *it) {
            if (a.is_object()) out.assets.push_back(readAsset(a));
        }
    }
    return out;
}

} // namespace

bool parseGitHubRelease(const std::string& json, GitHubRelease& out) {
    Json j;
    if (!jsonParse(json, j) || !j.is_object()) return false;
    out = readRelease(j);
    return true;
}

bool parseGitHubReleaseList(const std::string& json, std::vector<GitHubRelease>& out) {
    Json j;
    if (!jsonParse(json, j) || !j.is_array()) return false;
    for (const auto& e : j) {
        if (e.is_object()) out.push_back(readRelease(e));
    }
    return true;
}

std::string stripTagPrefix(const std::string& tag) {
    if (!tag.empty() && (tag[0] == 'v' || tag[0] == 'V')) return tag.substr(1);
    return tag;
}

// GitHub's timestamps are "YYYY-MM-DDTHH:MM:SSZ": validated via C++20 chrono
// so invalid civil dates (e.g. 2026-02-31) are rejected without platform _mkgmtime/timegm.
int64_t isoToEpoch(const std::string& iso) {
    return satellite::parseIso8601UtcEpoch(iso, /*requireTime=*/true).value_or(0);
}

std::string lookupSha256(const std::string& body, const std::string& filename) {
    std::stringstream ss(body);
    std::string line;
    while (std::getline(ss, line)) {
        // Format: "<64-hex>  <filename>" or "<64-hex> *<filename>" (binary mode).
        if (line.size() < 66) continue;
        size_t i = 0;
        while (i < line.size() && (std::isxdigit(static_cast<unsigned char>(line[i])) != 0)) ++i;
        if (i != 64) continue;
        std::string digest = line.substr(0, 64);
        while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
        if (i < line.size() && line[i] == '*') ++i; // binary-mode marker
        std::string name = line.substr(i);
        while (!name.empty() &&
               (name.back() == '\r' || name.back() == '\n' || name.back() == ' ')) {
            name.pop_back();
        }
        if (name == filename) {
            std::transform(digest.begin(), digest.end(), digest.begin(),
                           [](char c) { return static_cast<char>(std::tolower(c)); });
            return digest;
        }
    }
    return "";
}

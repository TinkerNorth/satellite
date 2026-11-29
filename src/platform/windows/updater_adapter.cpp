// SPDX-License-Identifier: LGPL-3.0-or-later
#include "updater_adapter.h"
#include "core/checked_io.h"

#include "config.h"
#include "core/github_release.h"
#include "core/hex.h"
#include "core/version.h"
#include "globals.h"
#include "installer_launch_error.h"

#include <winhttp.h>
#include <bcrypt.h>
#include <shellapi.h>
#include <shlobj.h>
#include <wintrust.h>
#include <softpub.h>

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

// Auto-link for MSVC (no-op under MinGW g++). Also in CMakeLists.txt, the
// authoritative source for both toolchains.
#ifdef _MSC_VER
#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "bcrypt.lib")
#endif

namespace {

std::wstring toWide(const std::string& s) {
    if (s.empty()) return std::wstring{};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::string fromWide(const std::wstring& w) {
    if (w.empty()) return std::string{};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0,
                                nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr,
                        nullptr);
    return s;
}

struct WinHttpHandle {
    HINTERNET h = nullptr;
    WinHttpHandle() = default;
    explicit WinHttpHandle(HINTERNET p) : h(p) {}
    ~WinHttpHandle() {
        if (h != nullptr) WinHttpCloseHandle(h);
    }
    WinHttpHandle(const WinHttpHandle&) = delete;
    WinHttpHandle& operator=(const WinHttpHandle&) = delete;
    WinHttpHandle(WinHttpHandle&& o) noexcept : h(o.h) { o.h = nullptr; }
    WinHttpHandle& operator=(WinHttpHandle&& o) noexcept {
        if (this != &o) {
            if (h != nullptr) WinHttpCloseHandle(h);
            h = o.h;
            o.h = nullptr;
        }
        return *this;
    }
    operator HINTERNET() const { return h; }
};

struct ParsedUrl {
    std::wstring host;
    INTERNET_PORT port = 443;
    std::wstring path;
    bool https = true;
};

bool parseUrl(const std::wstring& url, ParsedUrl& out) {
    URL_COMPONENTSW u{};
    u.dwStructSize = sizeof(u);
    wchar_t hostBuf[256] = {};
    wchar_t pathBuf[2048] = {};
    u.lpszHostName = hostBuf;
    u.dwHostNameLength = static_cast<DWORD>(std::size(hostBuf));
    u.lpszUrlPath = pathBuf;
    u.dwUrlPathLength = static_cast<DWORD>(std::size(pathBuf));
    if (WinHttpCrackUrl(url.c_str(), static_cast<DWORD>(url.size()), 0, &u) == 0) return false;
    out.host.assign(u.lpszHostName, u.dwHostNameLength);
    out.path.assign(u.lpszUrlPath, u.dwUrlPathLength);
    out.port = u.nPort;
    out.https = (u.nScheme == INTERNET_SCHEME_HTTPS);
    if (out.path.empty()) out.path = L"/";
    return true;
}

// The three WinHTTP handles behind one GET, declared in acquisition order so
// they close in reverse: request, then connection, then session.
struct GetRequest {
    WinHttpHandle session;
    WinHttpHandle conn;
    WinHttpHandle req;
};

struct HttpTimeouts {
    DWORD resolveMs;
    DWORD connectMs;
    DWORD sendMs;
    DWORD receiveMs;
};

// Opens `url` as a GET, up to but not including the send. GitHub's per-UA
// rate-limit bucket keys off the user agent; the controller database's GET
// sends none (`updaterAgent` false), the contract's "nothing identifying".
bool openGetRequest(const std::wstring& url, const HttpTimeouts& timeouts, GetRequest& out,
                    std::string& err, bool updaterAgent = true) {
    ParsedUrl u;
    if (!parseUrl(url, u)) {
        err = "Invalid URL";
        return false;
    }
    const std::wstring ua = L"Satellite/" + toWide(SATELLITE_VERSION_STRING) + L" (+updater)";
    const wchar_t* agent = updaterAgent ? ua.c_str() : nullptr;
    out.session = WinHttpHandle(WinHttpOpen(agent, WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                            WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
    if (out.session == nullptr) {
        err = "WinHttpOpen failed";
        return false;
    }
    WinHttpSetTimeouts(out.session, timeouts.resolveMs, timeouts.connectMs, timeouts.sendMs,
                       timeouts.receiveMs);
    out.conn = WinHttpHandle(WinHttpConnect(out.session, u.host.c_str(), u.port, 0));
    if (out.conn == nullptr) {
        err = "WinHttpConnect failed";
        return false;
    }
    const DWORD flags = u.https ? WINHTTP_FLAG_SECURE : 0;
    out.req =
        WinHttpHandle(WinHttpOpenRequest(out.conn, L"GET", u.path.c_str(), nullptr,
                                         WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags));
    if (out.req == nullptr) {
        err = "WinHttpOpenRequest failed";
        return false;
    }
    return true;
}

// Sends the request with `headers` (or none) and reads the status line. Only a
// 2xx is a success; the rest name the status in `err`.
bool sendAndCheck(HINTERNET req, const std::wstring& headers, std::string& err) {
    const wchar_t* hdr = headers.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : headers.c_str();
    const auto hdrLen = static_cast<DWORD>(headers.size());
    if (WinHttpSendRequest(req, hdr, hdrLen, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) == 0) {
        err = "WinHttpSendRequest failed";
        return false;
    }
    if (WinHttpReceiveResponse(req, nullptr) == 0) {
        err = "WinHttpReceiveResponse failed";
        return false;
    }
    DWORD status = 0;
    DWORD statusSize = sizeof(status);
    if (WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status, &statusSize,
                            WINHTTP_NO_HEADER_INDEX) == 0) {
        err = "WinHttpQueryHeaders failed";
        return false;
    }
    if (status < 200 || status >= 300) {
        err = "HTTP " + std::to_string(status);
        return false;
    }
    return true;
}

bool readBodyToString(HINTERNET req, std::string& out, std::string& err) {
    out.clear();
    DWORD avail = 0;
    while ((WinHttpQueryDataAvailable(req, &avail) != 0) && avail > 0) {
        const size_t before = out.size();
        out.resize(before + avail);
        DWORD read = 0;
        if (WinHttpReadData(req, out.data() + before, avail, &read) == 0) {
            err = "WinHttpReadData failed";
            return false;
        }
        out.resize(before + read);
        if (read == 0) break;
    }
    return true;
}

bool httpGetToString(const std::wstring& url, std::string& out, std::string& err) {
    GetRequest get;
    const HttpTimeouts timeouts{15000, 15000, 15000, 15000};
    if (!openGetRequest(url, timeouts, get, err)) return false;
    const std::wstring headers = L"Accept: application/vnd.github+json\r\n"
                                 L"X-GitHub-Api-Version: 2022-11-28\r\n";
    if (!sendAndCheck(get.req, headers, err)) return false;
    return readBodyToString(get.req, out, err);
}

DWORD responseStatus(HINTERNET req) {
    DWORD status = 0;
    DWORD statusSize = sizeof(status);
    if (WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status, &statusSize,
                            WINHTTP_NO_HEADER_INDEX) == 0) {
        return 0;
    }
    return status;
}

std::string responseETag(HINTERNET req) {
    wchar_t buf[256] = {};
    DWORD size = sizeof(buf);
    if (WinHttpQueryHeaders(req, WINHTTP_QUERY_ETAG, WINHTTP_HEADER_NAME_BY_INDEX, buf, &size,
                            WINHTTP_NO_HEADER_INDEX) == 0) {
        return "";
    }
    return fromWide(std::wstring(buf, size / sizeof(wchar_t)));
}

} // namespace

DbFetchResponse controllerDbHttpGet(const std::string& url, const std::string& ifNoneMatch) {
    DbFetchResponse r;
    GetRequest get;
    std::string err;
    const HttpTimeouts timeouts{15000, 15000, 15000, 30000};
    if (!openGetRequest(toWide(url), timeouts, get, err, /*updaterAgent=*/false)) return r;
    const std::wstring headers =
        ifNoneMatch.empty() ? std::wstring() : L"If-None-Match: " + toWide(ifNoneMatch) + L"\r\n";
    const wchar_t* hdr = headers.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : headers.c_str();
    const auto hdrLen = static_cast<DWORD>(headers.size());
    if (WinHttpSendRequest(get.req, hdr, hdrLen, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) == 0) return r;
    if (WinHttpReceiveResponse(get.req, nullptr) == 0) return r;
    const DWORD status = responseStatus(get.req);
    if (status == 304) {
        r.outcome = DbFetch::NotModified;
        return r;
    }
    if (status != 200 || !readBodyToString(get.req, r.body, err)) {
        r.body.clear();
        return r;
    }
    r.etag = responseETag(get.req);
    r.outcome = DbFetch::Ok;
    return r;
}

namespace {

bool httpGetToFile(const std::wstring& url, const std::wstring& dstPath,
                   const std::function<void(uint64_t, uint64_t)>& onProgress,
                   const std::atomic<bool>* cancel, std::string& err) {
    // Longer send/receive budgets than the API call: an installer download
    // runs for minutes on a slow link.
    GetRequest get;
    const HttpTimeouts timeouts{15000, 15000, 30000, 60000};
    if (!openGetRequest(url, timeouts, get, err)) return false;
    if (!sendAndCheck(get.req, L"", err)) return false;
    const HINTERNET req = get.req;

    uint64_t total = 0; // Content-Length for the progress total when present

    {
        wchar_t lenBuf[64] = {};
        DWORD lenSize = sizeof(lenBuf);
        if (WinHttpQueryHeaders(req, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX,
                                lenBuf, &lenSize, WINHTTP_NO_HEADER_INDEX) != 0) {
            total = static_cast<uint64_t>(_wtoi64(lenBuf));
        }
    }

    // MinGW UCRT's libstdc++ lacks std::wstring ofstream overloads; go through
    // fromWide(). Our %LOCALAPPDATA%\satellite\updates\ paths are ASCII, so the
    // narrow conversion is lossless.
    std::ofstream out(fromWide(dstPath), std::ios::binary | std::ios::trunc);
    if (!out.is_open()) {
        err = "Cannot open output file";
        return false;
    }

    uint64_t soFar = 0;
    std::vector<char> buf(size_t{64} * 1024);
    while (true) {
        if ((cancel != nullptr) && cancel->load()) {
            err = "cancelled";
            return false;
        }
        DWORD avail = 0;
        if (WinHttpQueryDataAvailable(req, &avail) == 0) {
            err = "WinHttpQueryDataAvailable failed";
            return false;
        }
        if (avail == 0) break;
        if (avail > buf.size()) buf.resize(avail);
        DWORD read = 0;
        if (WinHttpReadData(req, buf.data(), avail, &read) == 0) {
            err = "WinHttpReadData failed";
            return false;
        }
        if (read == 0) break;
        out.write(buf.data(), read);
        if (!out) {
            err = "Disk write failed";
            return false;
        }
        soFar += read;
        if (onProgress) onProgress(soFar, total);
    }
    out.close();
    if (onProgress) onProgress(soFar, total == 0 ? soFar : total);
    return true;
}

void closeAlgorithm(void* alg) {
    if (alg != nullptr) BCryptCloseAlgorithmProvider(alg, 0);
}

void destroyHash(void* hash) {
    if (hash != nullptr) BCryptDestroyHash(hash);
}

// Feeds the whole file through `hash`, 64 KiB at a time.
bool hashFile(BCRYPT_HASH_HANDLE hash, const std::wstring& path, std::string& err) {
    std::ifstream f(fromWide(path), std::ios::binary);
    if (!f.is_open()) {
        err = "Cannot open downloaded file for hashing";
        return false;
    }
    std::vector<char> buf(size_t{64} * 1024);
    while (f.read(buf.data(), buf.size()) || f.gcount() > 0) {
        const std::streamsize n = f.gcount();
        if (n <= 0) break;
        if (BCryptHashData(hash, reinterpret_cast<PUCHAR>(buf.data()), static_cast<ULONG>(n), 0) <
            0) {
            err = "BCryptHashData failed";
            return false;
        }
    }
    return true;
}

bool sha256OfFile(const std::wstring& path, std::string& hexOut, std::string& err) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) {
        err = "BCryptOpenAlgorithmProvider failed";
        return false;
    }
    const std::unique_ptr<void, void (*)(void*)> closeAlg(alg, closeAlgorithm);

    DWORD hashLen = 0, cb = 0;
    BCryptGetProperty(alg, BCRYPT_HASH_LENGTH, reinterpret_cast<PUCHAR>(&hashLen), sizeof(hashLen),
                      &cb, 0);
    if (hashLen == 0) {
        err = "SHA-256 length probe failed";
        return false;
    }

    BCRYPT_HASH_HANDLE hash = nullptr;
    if (BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) < 0) {
        err = "BCryptCreateHash failed";
        return false;
    }
    const std::unique_ptr<void, void (*)(void*)> destroy(hash, destroyHash);

    if (!hashFile(hash, path, err)) return false;

    std::vector<unsigned char> digest(hashLen);
    if (BCryptFinishHash(hash, digest.data(), hashLen, 0) < 0) {
        err = "BCryptFinishHash failed";
        return false;
    }
    hexOut = hexEncode(digest.data(), digest.size());
    return true;
}

// Match SatelliteSetup-*.exe (tolerates the "-unsigned" suffix from CI runs).
bool pickWindowsAsset(const GitHubRelease& rel, GitHubAsset& out) {
    for (const auto& a : rel.assets) {
        if (a.name.size() < std::string("SatelliteSetup-").size() + 4) continue;
        if (a.name.rfind("SatelliteSetup-", 0) != 0) continue;
        if (a.name.size() < 4 || a.name.compare(a.name.size() - 4, 4, ".exe") != 0) continue;
        out = a;
        return true;
    }
    return false;
}

// Empty return is non-fatal; the caller decides whether to refuse.
std::string fetchAssetDigest(const GitHubRelease& rel, const std::string& assetName) {
    for (const auto& a : rel.assets) {
        if (a.name == "SHA256SUMS") {
            std::string body, e;
            if (!httpGetToString(toWide(a.browserUrl), body, e)) return "";
            return lookupSha256(body, assetName);
        }
    }
    return "";
}

} // namespace

WindowsUpdaterAdapter::WindowsUpdaterAdapter(std::string owner, std::string repo)
    : owner_(std::move(owner)), repo_(std::move(repo)) {}

bool WindowsUpdaterAdapter::fetchLatestRelease(const std::string& channel,
                                               const std::string& currentVersion, UpdateInfo& out,
                                               std::string& outError) {
    out = {};
    const bool wantPrerelease = (channel == "prerelease");

    // Prerelease scans /releases (newest may be stable); stable uses /releases/latest.
    std::wstring url;
    if (wantPrerelease) {
        url = L"https://api.github.com/repos/" + toWide(owner_) + L"/" + toWide(repo_) +
              L"/releases?per_page=30";
    } else {
        url = L"https://api.github.com/repos/" + toWide(owner_) + L"/" + toWide(repo_) +
              L"/releases/latest";
    }

    std::string body;
    if (!httpGetToString(url, body, outError)) return false;

    GitHubRelease pick;
    if (wantPrerelease) {
        std::vector<GitHubRelease> list;
        if (!parseGitHubReleaseList(body, list) || list.empty()) {
            outError = "Failed to parse releases list";
            return false;
        }
        // API returns newest-first; take the first non-draft.
        bool found = false;
        for (const auto& r : list) {
            if (r.draft) continue;
            pick = r;
            found = true;
            break;
        }
        if (!found) {
            outError = "No suitable release found";
            return false;
        }
    } else {
        if (!parseGitHubRelease(body, pick)) {
            outError = "Failed to parse release JSON";
            return false;
        }
    }

    if (pick.tagName.empty()) {
        outError = "Release missing tag_name";
        return false;
    }

    GitHubAsset asset;
    if (!pickWindowsAsset(pick, asset)) {
        outError = "No SatelliteSetup-*.exe asset in release " + pick.tagName;
        return false;
    }

    out.version = stripTagPrefix(pick.tagName);
    out.channel = pick.prerelease ? "prerelease" : "stable";
    out.assetName = asset.name;
    out.assetUrl = asset.browserUrl;
    out.assetSize = asset.size;
    out.assetSha256 = fetchAssetDigest(pick, asset.name);
    // Truncate to keep the SSE payload modest; full notes are at htmlUrl.
    out.releaseNotes = pick.body.size() > 8192 ? pick.body.substr(0, 8192) + "..." : pick.body;
    out.htmlUrl = pick.htmlUrl;
    out.publishedAtEpoch = isoToEpoch(pick.publishedAt);
    out.installMethod = InstallMethod::SelfInstall;
    out.available = (out.version != currentVersion); // refined by UpdateService
    return true;
}

bool WindowsUpdaterAdapter::downloadArtifact(
    const UpdateInfo& info, const std::function<void(uint64_t, uint64_t)>& onProgress,
    const std::atomic<bool>* cancel, std::string& outLocalPath, std::string& outError) {
    // Stage under %LOCALAPPDATA% so a Program Files install downloads without elevation.
    wchar_t localAppData[MAX_PATH] = {};
    if (FAILED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, localAppData))) {
        outError = "Cannot resolve %LOCALAPPDATA%";
        return false;
    }
    std::wstring stagingDir = std::wstring(localAppData) + L"\\satellite\\updates";
    SHCreateDirectoryExW(nullptr, stagingDir.c_str(), nullptr);
    std::wstring dst = stagingDir + L"\\" + toWide(info.assetName);

    if (!httpGetToFile(toWide(info.assetUrl), dst, onProgress, cancel, outError)) { return false; }
    outLocalPath = fromWide(dst);
    return true;
}

// Authenticode in addition to the SHA256SUMS hash: SHA-256 binds bytes to the
// editable release page, Authenticode binds to the signing identity. Requiring
// both forces an attacker to compromise the signing identity and the release
// page at once.
static bool authenticodeVerify(const std::wstring& path, std::string& err) {
    WINTRUST_FILE_INFO fileInfo{};
    fileInfo.cbStruct = sizeof(fileInfo);
    fileInfo.pcwszFilePath = path.c_str();

    GUID action = WINTRUST_ACTION_GENERIC_VERIFY_V2;
    WINTRUST_DATA data{};
    data.cbStruct = sizeof(data);
    data.dwUIChoice = WTD_UI_NONE;
    data.fdwRevocationChecks = WTD_REVOKE_WHOLECHAIN;
    data.dwUnionChoice = WTD_CHOICE_FILE;
    data.pFile = &fileInfo;
    data.dwStateAction = WTD_STATEACTION_VERIFY;
    data.dwProvFlags = WTD_REVOCATION_CHECK_CHAIN | WTD_CACHE_ONLY_URL_RETRIEVAL;

    LONG status = WinVerifyTrust(nullptr, &action, &data);

    data.dwStateAction = WTD_STATEACTION_CLOSE;
    WinVerifyTrust(nullptr, &action, &data);

    if (status == ERROR_SUCCESS) return true;

    char buf[80];
    const int written =
        std::snprintf(buf, sizeof(buf), "Authenticode verification failed (status=0x%08lx)",
                      static_cast<unsigned long>(status));
    err = satellite::io::formatted(written, buf) ? std::string(buf)
                                                 : std::string("Authenticode verification failed");
    return false;
}

bool WindowsUpdaterAdapter::verifyArtifact(const std::string& localPath, const UpdateInfo& info,
                                           std::string& outError) {
    std::wstring wpath = toWide(localPath);

    // Authenticode first so an altered .exe fails before we hash 12MB. Fail
    // closed on an actively-invalid signature, but a -unsigned asset
    // (TRUST_E_NOSIGNATURE) falls through to SHA-256 so fork builds can update.
    std::string sigErr;
    if (!authenticodeVerify(wpath, sigErr)) {
        bool unsignedRelease = info.assetName.find("-unsigned") != std::string::npos;
        if (!unsignedRelease) {
            outError = sigErr;
            return false;
        }
        // Unsigned release: SHA-256 is now a hard requirement (nothing else
        // binds the bytes).
    }

    if (info.assetSha256.empty()) {
        // No SHA256SUMS: a valid signature alone suffices; otherwise refuse.
        if (sigErr.empty()) return true;
        outError = "No signature and no SHA-256 -- refusing to install: " + sigErr;
        return false;
    }

    std::string actual;
    if (!sha256OfFile(wpath, actual, outError)) return false;

    std::string expected = info.assetSha256;
    std::transform(expected.begin(), expected.end(), expected.begin(),
                   [](char c) { return static_cast<char>(std::tolower(c)); });
    if (actual != expected) {
        outError = "SHA-256 mismatch: expected " + expected + ", got " + actual;
        return false;
    }
    return true;
}

bool WindowsUpdaterAdapter::applyUpdate(const std::string& localPath, const UpdateInfo& /*info*/,
                                        std::string& outError) {
    // /OTA (installer.iss WantsOTARelaunch) relaunches satellite.exe after a
    // silent install; /CLOSEAPPLICATIONS lets Inno's Restart Manager close us
    // so the .exe isn't locked during the write. /SUPPRESSMSGBOXES keeps a
    // silent update silent: without it Inno can block on a modal dialog with
    // no operator in front of it.
    SHELLEXECUTEINFOA sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOASYNC;
    sei.lpVerb = "open";
    sei.lpFile = localPath.c_str();
    sei.lpParameters = "/VERYSILENT /SUPPRESSMSGBOXES /NORESTART /OTA /CLOSEAPPLICATIONS "
                       "/RESTARTAPPLICATIONS";
    sei.nShow = SW_SHOWNORMAL;

    if (ShellExecuteExA(&sei) == 0) {
        const DWORD lastError = GetLastError();
        outError = satellite::updater::installerLaunchError(lastError);
        return false;
    }
    // Exit now so Inno's Restart Manager replaces the .exe immediately rather
    // than waiting on its close-detection timeout. The webserver keeps serving
    // the "Installing" SSE briefly until the listener goes down; intentional.
    PostMessage(g_hwnd, WM_CLOSE, 0, 0);
    return true;
}

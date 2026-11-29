// SPDX-License-Identifier: LGPL-3.0-or-later
#include "config.h"

#include "config_posix.h"

#include <fcntl.h>
#include <pwd.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <chrono>
#include <ctime>
#include <string>

std::string homeDir() {
    const char* h = getenv("HOME");
    if (h != nullptr && *h != 0) return h;
    struct passwd* pw = getpwuid(getuid());
    return (pw != nullptr && pw->pw_dir != nullptr) ? pw->pw_dir : "/tmp";
}

bool configDirOverride(std::string& dir) {
    const char* value = getenv("SATELLITE_CONFIG_DIR");
    if (value == nullptr || *value == 0) return false;
    dir = value;
    mkdir(dir.c_str(), 0700);
    return true;
}

bool makeOwnerDirs(const std::string& dir) {
    for (size_t slash = dir.find('/', 1); slash != std::string::npos;
         slash = dir.find('/', slash + 1)) {
        mkdir(dir.substr(0, slash).c_str(), 0700);
    }
    mkdir(dir.c_str(), 0700);
    struct stat st{};
    return stat(dir.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

static constexpr const char* PRIVATE_FILES[] = {"config.json", "config.json.tmp", "server-key.pem",
                                                "keyfile"};
static constexpr mode_t OTHERS_BITS = S_IRWXG | S_IRWXO;

static PrivateFileReport narrowPrivateFile(const std::string& path) {
    PrivateFileReport report;
    report.path = path;
    const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        const int err = errno;
        const bool absent = err == ENOENT;
        const bool link = err == ELOOP;
        report.state = absent ? PrivateFileState::Absent
                       : link ? PrivateFileState::NotAFile
                              : PrivateFileState::StillOpen;
        report.error = err;
        return report;
    }
    struct stat st{};
    const bool statted = ::fstat(fd, &st) == 0;
    report.error = statted ? 0 : errno;
    report.modeBefore = statted ? static_cast<unsigned>(st.st_mode & 0777U) : 0U;
    const bool regular = statted && S_ISREG(st.st_mode);
    const bool shared = (st.st_mode & OTHERS_BITS) != 0U;
    if (!statted) {
        report.state = PrivateFileState::StillOpen;
    } else if (!regular) {
        report.state = PrivateFileState::NotAFile;
    } else if (!shared) {
        report.state = PrivateFileState::Private;
    } else if (::fchmod(fd, st.st_mode & S_IRWXU) == 0) {
        report.state = PrivateFileState::Narrowed;
    } else {
        report.state = PrivateFileState::StillOpen;
        report.error = errno;
    }
    ::close(fd);
    return report;
}

std::string configDir() {
    const std::string path = configPath();
    const size_t slash = path.find_last_of('/');
    return slash != std::string::npos ? path.substr(0, slash) : std::string(".");
}

std::vector<PrivateFileReport> narrowPrivateFiles(const std::string& configDir) {
    std::vector<PrivateFileReport> reports;
    for (const char* name : PRIVATE_FILES) {
        reports.push_back(narrowPrivateFile(configDir + "/" + name));
    }
    return reports;
}

static std::string octalMode(unsigned mode) {
    char buf[8] = {};
    const int n = std::snprintf(buf, sizeof(buf), "%04o", mode);
    return n > 0 ? std::string(buf, static_cast<size_t>(n)) : std::string();
}

std::string privateFileLogLine(const PrivateFileReport& report) {
    switch (report.state) {
    case PrivateFileState::Absent:
    case PrivateFileState::Private:
        return {};
    case PrivateFileState::Narrowed:
        return report.path + " was readable by other accounts (mode " +
               octalMode(report.modeBefore) + "); it is owner-only now";
    case PrivateFileState::NotAFile:
        return report.path +
               " is a symbolic link or not a regular file; it was not followed or changed";
    case PrivateFileState::StillOpen:
        return report.path + " could not be made owner-only (" + std::strerror(report.error) +
               "); other accounts on this computer may still read it";
    }
    return {};
}

bool atomicWriteFile(const std::string& path, const std::string& bytes) {
    std::string tmp = path + ".tmp";
    // Owner-only before the first byte, a leftover .tmp included: config.json
    // carries every paired device's key, and the rename gives `path` this
    // file's mode.
    int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return false;
    if (::fchmod(fd, 0600) != 0) {
        ::close(fd);
        ::unlink(tmp.c_str());
        return false;
    }

    bool ok = true;
    size_t off = 0;
    while (off < bytes.size()) {
        ssize_t n = ::write(fd, bytes.data() + off, bytes.size() - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            ok = false;
            break;
        }
        off += static_cast<size_t>(n);
    }
    if (ok) ok = ::fsync(fd) == 0;
    if (::close(fd) != 0) ok = false;

    if (!ok || ::rename(tmp.c_str(), path.c_str()) != 0) {
        ::unlink(tmp.c_str());
        return false;
    }
    return true;
}

std::string getCurrentDate() {
    auto now = std::chrono::system_clock::now();
    auto t = std::chrono::system_clock::to_time_t(now);
    char buf[32];
    struct tm tm{};
    localtime_r(&t, &tm);
    // strftime reports a date that does not fit as 0, leaving buf undefined.
    const size_t n = strftime(buf, sizeof(buf), "%Y-%m-%d", &tm);
    return {buf, n};
}

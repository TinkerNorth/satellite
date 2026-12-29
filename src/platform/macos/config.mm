// SPDX-License-Identifier: LGPL-3.0-or-later
#if !__has_feature(objc_arc)
#error "compile the Objective-C++ sources with -fobjc-arc"
#endif

#include "config.h"

#include "config_posix.h"
#include "net/atomic_file.h"
#ifndef SATELLITE_BUILD_TESTS
#include "login_item.h"
#endif

#import <Foundation/Foundation.h>

#include <fcntl.h>
#include <mach-o/dyld.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <climits>
#include <cstring>
#include <filesystem>
#include <string_view>

extern char** environ;

static std::string appSupportDir() {
    std::string dir = homeDir() + "/Library/Application Support/satellite";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return dir;
}

std::string configPath() {
    std::string dir;
    if (configDirOverride(dir)) return dir + "/config.json";
    return appSupportDir() + "/config.json";
}

static std::string launchAgentPath() {
    std::string dir = homeDir() + "/Library/LaunchAgents";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return dir + "/com.tinkernorth.satellite.plist";
}

static std::string buildLaunchAgentPlistXml(const std::string& exe) {
    @autoreleasepool {
        NSString* nsExe = [[NSString alloc] initWithBytes:exe.data()
                                                   length:exe.size()
                                                 encoding:NSUTF8StringEncoding];
        if (nsExe == nil) return {};
        NSDictionary* plist = @{
            @"Label" : @"com.tinkernorth.satellite",
            @"ProgramArguments" : @[ nsExe ],
            @"RunAtLoad" : @YES,
            @"KeepAlive" : @NO,
        };
        NSError* error = nil;
        NSData* data =
            [NSPropertyListSerialization dataWithPropertyList:plist
                                                       format:NSPropertyListXMLFormat_v1_0
                                                      options:0
                                                        error:&error];
        if (data == nil || error != nil) return {};
        return std::string(static_cast<const char*>(data.bytes), data.length);
    }
}

// Registers/unregisters the LaunchAgent with the user's launchd. Elided from
// test builds: the platform suite redirects HOME into a tmpdir to exercise the
// plist contract hermetically, and `launchctl load -w` would still mutate the
// REAL launchd override database (keyed by label, not by path).
#ifdef SATELLITE_BUILD_TESTS
static void launchctlSetLoaded(bool /*load*/, const std::string& /*plist*/) {}
static bool (*g_testSetLoginItem)(bool) = nullptr;
static bool (*g_testGetLoginItem)(bool&) = nullptr;
void setMainAppLoginItemHooksForTest(bool (*setFn)(bool), bool (*getFn)(bool&)) {
    g_testSetLoginItem = setFn;
    g_testGetLoginItem = getFn;
}
static bool trySetMainAppLoginItem(bool enable) {
    return g_testSetLoginItem != nullptr && g_testSetLoginItem(enable);
}
static bool tryGetMainAppLoginItem(bool& outEnabled) {
    return g_testGetLoginItem != nullptr && g_testGetLoginItem(outEnabled);
}
#else
static bool trySetMainAppLoginItem(bool enable) {
    return satellite::macos::setMainAppLoginItem(enable);
}
static bool tryGetMainAppLoginItem(bool& outEnabled) {
    return satellite::macos::getMainAppLoginItem(outEnabled);
}
static void launchctlSetLoaded(bool load, const std::string& plist) {
    // posix_spawn rather than system(): no shell, so the plist path is an
    // argument and never something to quote, and the exit status is ours to
    // read. launchctl's own chatter still goes to /dev/null.
    const char* verb = load ? "load" : "unload";
    const char* argv[] = {"/bin/launchctl", verb, "-w", plist.c_str(), nullptr};
    const std::string what = std::string("launchctl ") + verb + " -w " + plist;

    posix_spawn_file_actions_t actions{};
    int rc = posix_spawn_file_actions_init(&actions);
    if (rc != 0) {
        logMsg(LogLevel::WARN, "config", what + " could not start: " + std::strerror(rc));
        return;
    }
    pid_t pid = 0;
    rc = posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    if (rc == 0) {
        rc = posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    }
    if (rc == 0) {
        rc = posix_spawn(&pid, argv[0], &actions, nullptr, const_cast<char* const*>(argv), environ);
    }
    posix_spawn_file_actions_destroy(&actions);
    if (rc != 0) {
        logMsg(LogLevel::WARN, "config", what + " could not start: " + std::strerror(rc));
        return;
    }

    int status = 0;
    pid_t waited = 0;
    do { waited = waitpid(pid, &status, 0); } while (waited < 0 && errno == EINTR);
    if (waited < 0) {
        const int err = errno;
        logMsg(LogLevel::WARN, "config", what + ": waitpid failed: " + std::strerror(err));
    } else if (!WIFEXITED(status)) {
        logMsg(LogLevel::WARN, "config", what + " was terminated by a signal");
    } else if (WEXITSTATUS(status) != 0) {
        logMsg(LogLevel::WARN, "config",
               what + " failed with exit status " + std::to_string(WEXITSTATUS(status)));
    }
}
#endif

void setAutoStart(bool enable) {
    std::string plist = launchAgentPath();
    if (trySetMainAppLoginItem(enable)) {
        // Remove any legacy LaunchAgent plist so upgrading from an older
        // release never double-launches Satellite on login.
        struct stat st{};
        if (stat(plist.c_str(), &st) == 0) {
            launchctlSetLoaded(false, plist);
            unlink(plist.c_str());
        }
        return;
    }
    if (enable) {
        const std::string xml = buildLaunchAgentPlistXml(getExeDir() + "/satellite");
        if (xml.empty() || !satellite::atomicWriteFilePath(plist, xml, /*ownerOnly=*/false)) return;
        launchctlSetLoaded(true, plist);
    } else {
        launchctlSetLoaded(false, plist);
        unlink(plist.c_str());
    }
}

bool getAutoStart() {
    bool managed = false;
    if (tryGetMainAppLoginItem(managed) && managed) return true;
    struct stat st{};
    return stat(launchAgentPath().c_str(), &st) == 0;
}

std::string getExeDir() {
    char buf[PATH_MAX];
    uint32_t size = sizeof(buf);
    if (_NSGetExecutablePath(buf, &size) != 0) return ".";
    char resolved[PATH_MAX];
    const char* p = realpath(buf, resolved) != nullptr ? resolved : buf;
    std::string path(p);
    auto pos = path.find_last_of('/');
    return (pos != std::string::npos) ? path.substr(0, pos) : ".";
}

// SPDX-License-Identifier: LGPL-3.0-or-later
#if !__has_feature(objc_arc)
#error "compile the Objective-C++ sources with -fobjc-arc"
#endif

#include "config.h"

#include "config_posix.h"
#include "login_item.h"
#include "net/atomic_file.h"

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

namespace fs = std::filesystem;
using satellite::EntryOwner;
using satellite::EntryStep;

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

static std::string ownProgram() { return getExeDir() + "/satellite"; }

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
        return {static_cast<const char*>(data.bytes), data.length};
    }
}

// Registers/unregisters the LaunchAgent with the user's launchd.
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

static EntryOwner ownerOfLaunchAgent(const std::string& plist) {
    std::error_code error;
    if (fs::symlink_status(plist, error).type() == fs::file_type::not_found) {
        return EntryOwner::Nobody;
    }
    std::string program;
    @autoreleasepool {
        NSURL* url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:plist.c_str()]];
        NSArray* arguments = [NSDictionary dictionaryWithContentsOfURL:url
                                                                 error:nil][@"ProgramArguments"];
        if (![arguments isKindOfClass:[NSArray class]] || arguments.count != 1 ||
            ![arguments.firstObject isKindOfClass:[NSString class]]) {
            return EntryOwner::Another;
        }
        const char* text = [static_cast<NSString*>(arguments.firstObject) UTF8String];
        if (text == nullptr) return EntryOwner::Another;
        program = text;
    }
    if (program == ownProgram()) return EntryOwner::Ours;
    const bool isGone = program.starts_with('/') && !fs::exists(program, error) && !error;
    return isGone ? EntryOwner::Gone : EntryOwner::Another;
}

static bool writeLaunchAgent(const std::string& plist) {
    const std::string xml = buildLaunchAgentPlistXml(ownProgram());
    return !xml.empty() && satellite::atomicWriteFilePath(plist, xml, /*ownerOnly=*/false);
}

EntryOwner autoStartOwner() {
    bool managed = false;
    if (satellite::macos::getMainAppLoginItem(managed) && managed) return EntryOwner::Ours;
    return ownerOfLaunchAgent(launchAgentPath());
}

void setAutoStart(bool enable) {
    const std::string plist = launchAgentPath();
    // Beside the system's login item, an agent of ours from an older release would start Satellite
    // twice.
    const bool isAgentWanted = !satellite::macos::setMainAppLoginItem(enable) && enable;
    switch (satellite::entryStepOnSwitch(isAgentWanted, ownerOfLaunchAgent(plist))) {
    case EntryStep::Leave:
        return;
    case EntryStep::Write:
        if (writeLaunchAgent(plist)) launchctlSetLoaded(true, plist);
        return;
    case EntryStep::Remove:
        launchctlSetLoaded(false, plist);
        unlink(plist.c_str());
        return;
    }
}

// launchd reads it at the next login. Loaded now, it would start another Satellite beside this one.
void repairAutoStart(bool isWanted) {
    const EntryStep step = satellite::entryStepAtStart(isWanted, autoStartOwner());
    if (step == EntryStep::Write) writeLaunchAgent(launchAgentPath());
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

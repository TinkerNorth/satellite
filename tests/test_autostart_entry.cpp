// SPDX-License-Identifier: LGPL-3.0-or-later
// platform/linux/autostart_entry.cpp and autostart_exec.h: the two files that start Satellite at
// login, whose they are, and a program of any name in them.
#include "hermetic.h"
#include "platform/linux/autostart_exec.h"
#include "platform/linux/config.h"
#include "test_util.h"
#include "unreadable_file.h"

#include <sys/stat.h>
#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <string>

namespace {

namespace fs = std::filesystem;
using satellite::EntryOwner;
using satellite::test::StartedPrograms;
using satellite::test::Unreadable;
using namespace satellite::linuxos;

// A home of its own with the two files, for a Satellite at `program`.
struct Home {
    explicit Home(const std::string& program = {}) {
        static int count = 0;
        folder = satellite::test::ownFolder() / std::to_string(++count);
        fs::create_directories(folder / "autostart");
        fs::create_directories(folder / "systemd" / "user");
        desktop = folder / "autostart" / "satellite.desktop";
        unit = folder / "systemd" / "user" / "satellite.service";
        setenv("XDG_CONFIG_HOME", folder.c_str(), 1);
        setenv("APPIMAGE", program.c_str(), 1); // empty is none
    }

    fs::path folder;
    fs::path desktop;
    fs::path unit;
};

std::string textOf(const fs::path& path) {
    std::ifstream in(path);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

// Whoever writes one may have other lines around it.
void leave(const Home& home, const std::string& exec, const std::string& execStart) {
    std::ofstream(home.desktop) << "[Desktop Entry]\nName=Theirs\nExec=" << exec << "\nIcon=x\n";
    std::ofstream(home.unit) << "[Service]\nExecStart=" << execStart << "\n";
}

fs::path programCalled(const char* name) {
    const fs::path program = satellite::test::ownFolder() / "programs" / name;
    fs::create_directories(program.parent_path());
    std::ofstream(program) << "#!/bin/sh\n";
    return program;
}

// What systemctl is to be told, a line each. Nothing on a PC that has none.
std::string toSystemctl(std::initializer_list<const char*> orders) {
    const std::string program =
        access("/usr/bin/systemctl", X_OK) == 0 ? "/usr/bin/systemctl" : "/bin/systemctl";
    std::string lines;
    if (access(program.c_str(), X_OK) != 0) return lines;
    for (const char* const order : orders) lines += program + " --user " + order + "\n";
    return lines;
}

std::string linesOf(const StartedPrograms& started) {
    std::string lines;
    for (const std::string& line : started.lines) lines += line + "\n";
    return lines;
}

bool has(const fs::path& path, const std::string& part) {
    return textOf(path).find(part) != std::string::npos;
}

void testTheSwitch() {
    const Home home;
    const std::string self = getExeDir() + "/satellite";

    TEST("where there is no entry, switching it off does nothing, and asks nobody for anything");
    {
        const StartedPrograms started;
        EXPECT(autoStartOwner() == EntryOwner::Nobody);
        setAutoStart(false);
        EXPECT(!fs::exists(home.desktop) && !fs::exists(home.unit));
        EXPECT_EQ(linesOf(started), std::string());
    }

    TEST("switched on: a desktop entry for this program, and a unit that systemd is told of");
    for (int times = 1; times <= 2; ++times) {
        const StartedPrograms started;
        setAutoStart(true);
        EXPECT(autoStartOwner() == EntryOwner::Ours);
        EXPECT(textOf(home.desktop).starts_with("[Desktop Entry]\nType=Application\n"));
        EXPECT(has(home.desktop, std::string("\nName=") + APP_TITLE + "\n"));
        EXPECT(has(home.desktop, "\nExec=\"" + self + "\"\n"));
        EXPECT(has(home.desktop, "\nX-GNOME-Autostart-enabled=true\n"));
        EXPECT(has(home.unit, "\nExecStart=\"" + self + "\"\n"));
        EXPECT(has(home.unit, "\nWantedBy=default.target\n"));
        EXPECT_EQ(linesOf(started), toSystemctl({"daemon-reload", "enable satellite.service"}));
    }

    TEST("either of the two starts Satellite");
    fs::remove(home.desktop);
    EXPECT(autoStartOwner() == EntryOwner::Ours);

    TEST("switched off: both are gone, and systemd is told");
    {
        const StartedPrograms started;
        setAutoStart(true);
    }
    const StartedPrograms started;
    setAutoStart(false);
    EXPECT(!fs::exists(home.desktop) && !fs::exists(home.unit));
    EXPECT_EQ(linesOf(started), toSystemctl({"disable satellite.service", "daemon-reload"}));
    EXPECT(autoStartOwner() == EntryOwner::Nobody);
}

void testAnothersEntry() {
    const std::string other = programCalled("another satellite").string();
    const std::string theirs = "\"" + other + "\"";
    const std::string self = getExeDir() + "/satellite";
    const struct {
        const char* what;
        std::string exec;
    } entries[] = {
        {"starts another program that is there", theirs},
        {"has something after the program", "\"/nowhere/satellite\" --minimised"},
        {"has a quoted argument after the program", R"("/usr/bin/other" --config "/nowhere/cfg")"},
        {"wraps this program in another", "/usr/bin/gamemoderun \"" + self + "\""},
        {"sets an environment variable before it", "/usr/bin/env FOO=1 \"" + self + "\""},
        {"runs another shell command before a path", R"(/bin/sh -c "other" "/nowhere/satellite")"},
        {"passes another quoted argument after env",
         R"(/usr/bin/env "/nowhere/satellite" "--minimised")"},
        {"starts what no path names", "flatpak run a.satellite"},
        {"starts nothing", ""},
    };
    for (const auto& entry : entries) {
        TEST(std::string("an entry that ") + entry.what + " is left alone until the person asks");
        const Home home;
        leave(home, entry.exec, entry.exec);
        const std::string desktop = textOf(home.desktop);
        const std::string unit = textOf(home.unit);
        {
            const StartedPrograms started;
            EXPECT(autoStartOwner() == EntryOwner::Another);
            repairAutoStart(true);
            repairAutoStart(false);
            setAutoStart(false);
            EXPECT_EQ(textOf(home.desktop), desktop);
            EXPECT_EQ(textOf(home.unit), unit);
            EXPECT_EQ(linesOf(started), std::string());
        }
        const StartedPrograms started;
        setAutoStart(true);
        EXPECT(autoStartOwner() == EntryOwner::Ours);
    }

    TEST("nobody can say whose one is that cannot be read");
    const Home home;
    const StartedPrograms started;
    leave(home, "\"/nowhere/satellite\"", "\"/nowhere/satellite\"");
    const std::string desktop = textOf(home.desktop);
    {
        const Unreadable held(home.desktop);
        const Unreadable unitHeld(home.unit);
        EXPECT(autoStartOwner() == EntryOwner::Another);
        repairAutoStart(true);
        setAutoStart(false);
    }
    EXPECT_EQ(textOf(home.desktop), desktop);

    TEST("a symbolic link in an entry's place is not followed or replaced");
    {
        const Home linked;
        const fs::path target = linked.folder / "elsewhere.desktop";
        std::ofstream(target) << "[Desktop Entry]\nExec=\"/nowhere/satellite\"\n";
        fs::create_symlink(target, linked.desktop);
        const StartedPrograms linkStarted;
        EXPECT(autoStartOwner() == EntryOwner::Another);
        repairAutoStart(true);
        repairAutoStart(false);
        setAutoStart(false);
        EXPECT(fs::is_symlink(linked.desktop));
        EXPECT_EQ(textOf(target), std::string("[Desktop Entry]\nExec=\"/nowhere/satellite\"\n"));
        EXPECT_EQ(linesOf(linkStarted), std::string());
    }

    TEST("a pipe in an entry's place is not waited for");
    {
        const Home piped;
        EXPECT_EQ(mkfifo(piped.desktop.c_str(), 0600), 0);
        const StartedPrograms pipeStarted;
        EXPECT(autoStartOwner() == EntryOwner::Another);
        repairAutoStart(true);
        setAutoStart(false);
        EXPECT(fs::is_fifo(piped.desktop));
        EXPECT_EQ(linesOf(pipeStarted), std::string());
    }
}

void testOneThatMoved() {
    TEST("the entry of a program that is gone is taken over at a start, if the setting is on");
    const Home home(programCalled("Satellite 2.6.AppImage").string());
    const std::string gone = "\"/nowhere/Satellite 2.5.AppImage\"";
    const StartedPrograms started;
    leave(home, gone, gone);
    EXPECT(autoStartOwner() == EntryOwner::Gone);
    repairAutoStart(false);
    EXPECT(has(home.desktop, "Satellite 2.5") && has(home.unit, "Satellite 2.5"));
    EXPECT_EQ(linesOf(started), std::string());
    repairAutoStart(true);
    EXPECT(autoStartOwner() == EntryOwner::Ours);
    EXPECT(has(home.desktop, "/Satellite 2.6.AppImage\"\n"));
    EXPECT(has(home.unit, "/Satellite 2.6.AppImage\"\n"));
    EXPECT_EQ(linesOf(started), toSystemctl({"daemon-reload"}));

    TEST("each of the two files has an owner of its own");
    const std::string other = "\"" + programCalled("other").string() + "\"";
    leave(home, other, gone);
    repairAutoStart(true);
    EXPECT(has(home.desktop, other));
    EXPECT(has(home.unit, "/Satellite 2.6.AppImage\"\n"));
}

void testOldForm() {
    TEST("what an older version wrote for this program starts it, and is written anew at a start");
    const Home home("/opt/50% of $5/satellite");
    const StartedPrograms started;
    const std::string old = R"("/opt/50%% of \$5/satellite")";
    leave(home, old, old);
    EXPECT(autoStartOwner() == EntryOwner::OursOldForm);
    repairAutoStart(false);
    EXPECT(autoStartOwner() == EntryOwner::Ours);
    EXPECT(has(home.desktop, "\nExec=" + desktopExec("/opt/50% of $5/satellite") + "\n"));
    EXPECT(has(home.unit, "\nExecStart=" + systemdExec("/opt/50% of $5/satellite") + "\n"));
}

struct Name {
    const char* program;
    const char* inDesktopEntry;
    const char* inUnit;
};

// What is on the right was proven by GLib 2.80 (gio launch) and by systemd 255 (systemd-analyze
// verify, and a start): each starts the program on its left.
const Name NAMES[] = {
    {"/usr/bin/satellite", R"("/usr/bin/satellite")", R"("/usr/bin/satellite")"},
    {"/a b/s", R"("/a b/s")", R"("/a b/s")"},
    {"/a;#=b/s", R"("/a;#=b/s")", R"("/a;#=b/s")"},
    {"/50%h/s", R"(/usr/bin/env "/50%%h/s")", R"("/50%%h/s")"},
    {"/a$HOME/s", R"(/usr/bin/env "/a\\$HOME/s")", R"("/a$HOME/s")"},
    {"/a$$b/s", R"(/usr/bin/env "/a\\$\\$b/s")", R"("/a$$b/s")"},
    {"/a`b/s", R"(/usr/bin/env "/a\\`b/s")", R"("/a`b/s")"},
    {"/Tom's/s", R"(/usr/bin/env "/Tom's/s")", R"(/usr/bin/env "/Tom's/s")"},
    {R"(/a"b/s)", R"(/usr/bin/env "/a\\"b/s")", R"(/usr/bin/env "/a\"b/s")"},
    {R"(/a\b/s)", R"(/usr/bin/env "/a\\\\b/s")", R"(/usr/bin/env "/a\\b/s")"},
    {R"(/a\$1%u/s)", R"(/usr/bin/env "/a\\\\\\$1%%u/s")", R"(/usr/bin/env "/a\\$$1%%u/s")"},
    {"/a='$b'/s", R"(/bin/sh -c "exec \\"\\$0\\"" "/a='\\$b'/s")",
     R"(/bin/sh -c "exec \"$$0\"" "/a='$$b'/s")"},
    {"/Spiele für zwei/s", R"("/Spiele für zwei/s")", R"("/Spiele für zwei/s")"},
};

void testNames() {
    for (const Name& name : NAMES) {
        TEST(std::string("the program ") + name.program + " in both files, and out of them again");
        EXPECT_EQ(desktopExec(name.program), std::string(name.inDesktopEntry));
        EXPECT_EQ(systemdExec(name.program), std::string(name.inUnit));
        EXPECT_EQ(programOfDesktopExec(name.inDesktopEntry), std::string(name.program));
        EXPECT_EQ(programOfSystemdExec(name.inUnit), std::string(name.program));
    }

    TEST("an AppImage is started by its own name, for that of its program is gone by then");
    EXPECT_EQ(autostartProgram("/home/me/Satellite.AppImage", "/tmp/.mount_x/satellite"),
              std::string("/home/me/Satellite.AppImage"));
    EXPECT_EQ(autostartProgram("", "/opt/satellite"), std::string("/opt/satellite"));
    EXPECT_EQ(autostartProgram(nullptr, "/opt/satellite"), std::string("/opt/satellite"));

    TEST("a foreign wrapper or extra quoted argument is never mistaken for our command");
    for (const char* foreign : {
             R"("/usr/bin/other" --config "/missing/cfg")",
             R"(/usr/bin/gamemoderun "/opt/satellite")",
             R"(/usr/bin/env FOO=1 "/opt/satellite")",
             R"(/bin/sh -c "other" "/opt/satellite")",
             R"(/usr/bin/env "/opt/satellite" "--flag")",
         }) {
        EXPECT_EQ(programOfDesktopExec(foreign), std::string());
        EXPECT_EQ(programOfSystemdExec(foreign), std::string());
    }
}

} // namespace

int main() {
    return satellite::test::runMain("test_autostart_entry", [] {
        satellite::test::beNobodySpecial();
        testTheSwitch();
        testAnothersEntry();
        testOneThatMoved();
        testOldForm();
        testNames();
    });
}

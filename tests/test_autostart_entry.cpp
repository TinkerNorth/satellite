// SPDX-License-Identifier: LGPL-3.0-or-later
// platform/linux/autostart_exec.h: the line that starts Satellite at login, for a program of any
// name.
#include "platform/linux/autostart_exec.h"
#include "test_util.h"

#include <string>

namespace {

using namespace satellite::linuxos;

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
        TEST(std::string("the program ") + name.program + " in both files");
        EXPECT_EQ(desktopExec(name.program), std::string(name.inDesktopEntry));
        EXPECT_EQ(systemdExec(name.program), std::string(name.inUnit));
    }

    TEST("an AppImage is started by its own name, for that of its program is gone by then");
    EXPECT_EQ(autostartProgram("/home/me/Satellite.AppImage", "/tmp/.mount_x/satellite"),
              std::string("/home/me/Satellite.AppImage"));
    EXPECT_EQ(autostartProgram("", "/opt/satellite"), std::string("/opt/satellite"));
    EXPECT_EQ(autostartProgram(nullptr, "/opt/satellite"), std::string("/opt/satellite"));
}

} // namespace

int main() {
    return satellite::test::runMain("test_autostart_entry", [] { testNames(); });
}

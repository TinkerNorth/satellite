// SPDX-License-Identifier: LGPL-3.0-or-later
#include "../src/core/tray_status.h"

#include <iostream>
#include <string>

#include "test_util.h"

using satellite::tray::formatTrayStatusLine;
using satellite::tray::formatTrayTooltip;
using satellite::tray::trayNeedsAttention;
using satellite::tray::TrayStatusInput;

static void testStatusLine() {
    TEST("tray status line: stopped when receiver is not listening");
    TrayStatusInput stopped;
    stopped.listening = false;
    EXPECT_EQ(formatTrayStatusLine(stopped), std::string("Stopped"));

    TEST("tray status line: idle when listening with zero active controllers");
    TrayStatusInput idle;
    idle.listening = true;
    idle.activeControllers = 0;
    EXPECT_EQ(formatTrayStatusLine(idle), std::string("Listening \xC2\xB7 idle"));

    TEST("tray status line: singular controller label for 1 / 16");
    TrayStatusInput one;
    one.listening = true;
    one.activeControllers = 1;
    one.maxControllers = 16;
    EXPECT_EQ(formatTrayStatusLine(one), std::string("Listening \xC2\xB7 1 / 16 controller"));

    TEST("tray status line: plural controllers label for 2 / 16");
    TrayStatusInput two;
    two.listening = true;
    two.activeControllers = 2;
    two.maxControllers = 16;
    EXPECT_EQ(formatTrayStatusLine(two), std::string("Listening \xC2\xB7 2 / 16 controllers"));

    TEST("tray status line: clamps out-of-range active counts and invalid maxControllers");
    TrayStatusInput clamped;
    clamped.listening = true;
    clamped.activeControllers = 99;
    clamped.maxControllers = 0;
    EXPECT_EQ(formatTrayStatusLine(clamped), std::string("Listening \xC2\xB7 16 / 16 controllers"));
    clamped.activeControllers = -3;
    EXPECT_EQ(formatTrayStatusLine(clamped), std::string("Listening \xC2\xB7 idle"));

    TEST("tray status line: appends singular and plural pending pairing counts");
    TrayStatusInput onePair = idle;
    onePair.pendingPairRequests = 1;
    EXPECT_EQ(formatTrayStatusLine(onePair),
              std::string("Listening \xC2\xB7 idle \xC2\xB7 1 pairing request"));
    TrayStatusInput multiPair = two;
    multiPair.pendingPairRequests = 3;
    EXPECT_EQ(formatTrayStatusLine(multiPair),
              std::string("Listening \xC2\xB7 2 / 16 controllers \xC2\xB7 3 pairing requests"));
}

static void testTooltip() {
    TEST("tray tooltip: live active slots and ports");
    TrayStatusInput active;
    active.listening = true;
    active.activeControllers = 2;
    active.maxControllers = 16;
    active.udpPort = 9876;
    active.clientPort = 9443;
    active.webPort = 9877;
    active.screenPort = 9880;
    EXPECT_EQ(formatTrayTooltip(active),
              std::string("Satellite \xC2\xB7 2 / 16 \xC2\xB7 UDP :9876, "
                          "Screen :9880, API :9443, Web :9877"));

    TEST("tray tooltip: idle listening with custom ports");
    TrayStatusInput idle;
    idle.listening = true;
    idle.activeControllers = 0;
    idle.udpPort = 12345;
    idle.clientPort = 9555;
    idle.webPort = 8080;
    idle.screenPort = 12346;
    EXPECT_EQ(formatTrayTooltip(idle), std::string("Satellite \xC2\xB7 idle \xC2\xB7 UDP :12345, "
                                                   "Screen :12346, API :9555, Web :8080"));

    TEST("tray tooltip: stopped state");
    TrayStatusInput stopped;
    stopped.listening = false;
    stopped.udpPort = 9876;
    stopped.webPort = 9877;
    EXPECT_EQ(formatTrayTooltip(stopped),
              std::string("Satellite \xC2\xB7 Stopped \xC2\xB7 UDP :9876, "
                          "Screen :9880, API :9443, Web :9877"));

    TEST("tray tooltip: includes pending pairing count and stays within Win32 szTip limit");
    TrayStatusInput pairing = active;
    pairing.pendingPairRequests = 2;
    const std::string tip = formatTrayTooltip(pairing);
    EXPECT_EQ(tip, std::string("Satellite \xC2\xB7 2 / 16 \xC2\xB7 2 pairing \xC2\xB7 UDP :9876, "
                               "Screen :9880, API :9443, Web :9877"));
    EXPECT(tip.size() < 127);

    TEST("tray tooltip: what a device shows or plays comes first");
    TrayStatusInput shown = pairing;
    shown.screenRows = {"Screen on TV", "Sound on Phone"};
    EXPECT_EQ(
        formatTrayTooltip(shown),
        std::string("Satellite \xC2\xB7 Screen on TV \xC2\xB7 Sound on Phone \xC2\xB7 2 / 16 "
                    "\xC2\xB7 2 pairing \xC2\xB7 UDP :9876, Screen :9880, API :9443, Web :9877"));

    TEST("tray tooltip: a part that has no room is left out whole, and a shorter one still stands");
    shown.screenRows = {std::string(100, 'n')};
    EXPECT_EQ(formatTrayTooltip(shown),
              "Satellite \xC2\xB7 " + std::string(100, 'n') + " \xC2\xB7 2 / 16");
    shown.screenRows = {std::string(200, 'n')};
    EXPECT_EQ(formatTrayTooltip(shown), formatTrayTooltip(pairing));

    TEST("tray tooltip: the room is szTip's, in UTF-16 units");
    const std::string twoUnits = "\xF0\x9F\x93\xBA";
    std::string row(113, 'n'); // 9 for the name, 3 for the dot, 2 for the character: 127
    shown.screenRows = {row + twoUnits};
    EXPECT_EQ(formatTrayTooltip(shown), "Satellite \xC2\xB7 " + row + twoUnits);
    shown.screenRows = {row + "n" + twoUnits};
    EXPECT_EQ(formatTrayTooltip(shown), formatTrayTooltip(pairing));
}

static void testAttentionIndicator() {
    TEST("tray attention: quiet by default");
    TrayStatusInput in;
    in.listening = true;
    EXPECT(!trayNeedsAttention(in));

    TEST("tray attention: set when a Path B pairing request is pending");
    TrayStatusInput pair = in;
    pair.pendingPairRequests = 1;
    EXPECT(trayNeedsAttention(pair));

    TEST("tray attention: set when an update is downloaded and ready");
    TrayStatusInput upd = in;
    upd.updateReady = true;
    EXPECT(trayNeedsAttention(upd));
}

int main() {
    return satellite::test::runMain("test_tray_status", [] {
        std::cout << "Running tray status tests...\n\n";
        testStatusLine();
        testTooltip();
        testAttentionIndicator();
    });
}

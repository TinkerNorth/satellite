// SPDX-License-Identifier: LGPL-3.0-or-later
// Why a PC's screen, its sound or an app cannot be had: one code for each row the design
// has for it (dish-design, docs/platforms/satellite.md, "What this PC can do"), in the
// table's order. The dashboard finds its words by the names held here.
#include "adapters/screen/desktop_only.h"
#include "core/screen/apps_port.h"
#include "core/screen/media_reasons.h"
#include "core/screen/picture_port.h"
#include "core/screen/sound_port.h"
#include "test_util.h"

#include <string>

using namespace satellite::screen;

namespace {

template <typename Reason> struct Row {
    Reason reason;
    const char* name;
    MediaFault fault;
};

// Counted from the first code to the last, so a code with no row here fails too.
template <typename Reason, size_t N>
void expectTheTable(const Row<Reason> (&rows)[N], Reason last) {
    EXPECT_EQ(static_cast<size_t>(last), N - 1);
    for (size_t i = 0; i < N; i++) {
        EXPECT_EQ(static_cast<size_t>(rows[i].reason), i);
        EXPECT_EQ(std::string(reasonName(rows[i].reason)), std::string(rows[i].name));
        EXPECT_TELLING(faultOf(rows[i].reason) == rows[i].fault, rows[i].name);
    }
}

void testTheScreensReasons() {
    TEST("the screen: a code for each row, in the table's order, not supported before not "
         "available");
    constexpr Row<PictureReason> ROWS[] = {
        {PictureReason::None, "", MediaFault::None},
        {PictureReason::NotOnThisSystem, "notOnThisSystem", MediaFault::NotSupported},
        {PictureReason::NoEncoder, "noEncoder", MediaFault::NotSupported},
        {PictureReason::NoDisplay, "noDisplay", MediaFault::BackendUnavailable},
        {PictureReason::NotPermitted, "notPermitted", MediaFault::BackendUnavailable},
        {PictureReason::GraphicsFailed, "graphicsFailed", MediaFault::BackendUnavailable},
    };
    expectTheTable(ROWS, PictureReason::GraphicsFailed);
}

void testTheSoundsReasons() {
    TEST("the sound: the same");
    constexpr Row<SoundReason> ROWS[] = {
        {SoundReason::None, "", MediaFault::None},
        {SoundReason::NotOnThisSystem, "notOnThisSystem", MediaFault::NotSupported},
        {SoundReason::NoOutput, "noOutput", MediaFault::BackendUnavailable},
        {SoundReason::NotPermitted, "notPermitted", MediaFault::BackendUnavailable},
        {SoundReason::CaptureFailed, "captureFailed", MediaFault::BackendUnavailable},
    };
    expectTheTable(ROWS, SoundReason::CaptureFailed);
}

template <typename Reason>
void expectLine(Reason adapters, const LaneTrouble& trouble, const char* wanted) {
    const std::string said = lineReason(adapters, trouble);
    EXPECT_TELLING(said == wanted, "said '" << said << "', wanted '" << wanted << "'");
}

void testTheOneReasonOfALine() {
    constexpr LaneTrouble PORT_TAKEN{true, false};
    constexpr LaneTrouble NO_ANSWER{false, true};
    constexpr LaneTrouble BOTH{true, true};
    TEST("a line gives one reason, the first that holds in the table's order");
    expectLine(PictureReason::None, {}, "");
    expectLine(PictureReason::NoDisplay, {}, "noDisplay");
    expectLine(SoundReason::NoOutput, {}, "noOutput");
    TEST("the port and a PC that stopped responding stand on both lines, the port first");
    expectLine(PictureReason::None, PORT_TAKEN, "portInUse");
    expectLine(SoundReason::None, PORT_TAKEN, "portInUse");
    expectLine(PictureReason::None, NO_ANSWER, "notResponding");
    expectLine(SoundReason::None, NO_ANSWER, "notResponding");
    expectLine(PictureReason::None, BOTH, "portInUse");
    TEST("before what can be put right, and after what cannot");
    expectLine(PictureReason::NoDisplay, NO_ANSWER, "notResponding");
    expectLine(PictureReason::NotPermitted, PORT_TAKEN, "portInUse");
    expectLine(SoundReason::CaptureFailed, BOTH, "portInUse");
    expectLine(PictureReason::NotOnThisSystem, BOTH, "notOnThisSystem");
    expectLine(PictureReason::NoEncoder, BOTH, "noEncoder");
    expectLine(SoundReason::NotOnThisSystem, BOTH, "notOnThisSystem");
}

void testWhatIsSaidByDefault() {
    TEST("a port that says nothing cannot do it, and a start that fails says what failed");
    EXPECT(faultOf(PictureSupport{}.reason) == MediaFault::NotSupported);
    EXPECT(faultOf(SoundSupport{}.reason) == MediaFault::NotSupported);
    EXPECT(PictureStartResult{}.reason == PictureReason::GraphicsFailed);
    EXPECT(SoundStartResult{}.reason == SoundReason::CaptureFailed);

    TEST("a system with no ports of its own yet says so, of the screen and of the sound");
    EXPECT(NoPicture().support().reason == PictureReason::NotOnThisSystem);
    EXPECT(NoSound().support().reason == SoundReason::NotOnThisSystem);
}

void testTheAppsLookedFor() {
    TEST("the apps Satellite looks for, by the kinds the contract names, in the order shown");
    EXPECT_EQ(LOOKED_FOR_APPS.size(), size_t{2});
    EXPECT_EQ(std::string(LOOKED_FOR_APPS[0].kind), std::string("steamBigPicture"));
    EXPECT_EQ(std::string(LOOKED_FOR_APPS[0].name), std::string("Steam Big Picture"));
    EXPECT_EQ(std::string(LOOKED_FOR_APPS[1].kind), std::string("playnite"));
    EXPECT_EQ(std::string(LOOKED_FOR_APPS[1].name), std::string("Playnite"));
}

} // namespace

int main() {
    return satellite::test::runMain("test_media_reasons", [] {
        testTheScreensReasons();
        testTheSoundsReasons();
        testTheOneReasonOfALine();
        testWhatIsSaidByDefault();
        testTheAppsLookedFor();
    });
}

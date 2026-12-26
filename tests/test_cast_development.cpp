// SPDX-License-Identifier: LGPL-3.0-or-later
// The door for the stand-in device a developer runs, and that a release has none.
#include "cast_test_chain.h"

#include "net/cast_development.h"
#include "net/cast_device_auth.h"
#include "test_util.h"

#include <map>
#include <string>
#include <string_view>
#include <vector>

using satellite::cast::AuthFault;
using satellite::cast::castAnchors;
using satellite::cast::CastDevelopment;
using satellite::cast::castDevelopment;
using satellite::cast::test::Keys;
using satellite::cast::test::pemOf;
using satellite::cast::test::Proof;

namespace {

// A PC where every variable is set, that notes what was looked at.
struct Pc {
    std::map<std::string, std::string> variables = {{"SATELLITE_CAST_DEV_ROOT", "/some/root.pem"},
                                                    {"SATELLITE_CAST_SEARCH", "loopback"}};
    std::map<std::string, std::string> files = {{"/some/root.pem", "a certificate"}};
    std::vector<std::string> looked;

    CastDevelopment asked(std::string_view version) {
        return castDevelopment(
            version,
            [this](const char* name) {
                looked.emplace_back(name);
                return variables[name];
            },
            [this](const std::string& path) {
                looked.push_back(path);
                return files[path];
            });
    }
};

void aReleaseHasNoDoor() {
    TEST("a release searches no loopback and takes no other root, whatever is set, and looks "
         "at none of it");
    for (const std::string_view version : {"2.5.0", "2.5.0-rc.1", "2.5.0-dev.1", "2.5.0-DEV", ""}) {
        Pc pc;
        const CastDevelopment got = pc.asked(version);
        EXPECT_TELLING(!got.onThisPc && !got.nowhereElse && got.extraRoot.empty(), version);
        EXPECT(pc.looked.empty());
    }
}

void aDevelopmentBuildHasOne() {
    TEST("a development build looks on this PC too, and takes the root it is given");
    Pc pc;
    const CastDevelopment all = pc.asked("2.5.0-dev");
    EXPECT(all.onThisPc);
    EXPECT(all.nowhereElse);
    EXPECT_EQ(all.extraRoot, std::string("a certificate"));

    TEST("with nothing set it searches the network as a release does, and trusts nobody more");
    pc.variables.clear();
    const CastDevelopment none = pc.asked("2.5.0-dev");
    EXPECT(none.onThisPc && !none.nowhereElse && none.extraRoot.empty());

    TEST("a word it does not know is no word");
    pc.variables["SATELLITE_CAST_SEARCH"] = "everywhere";
    EXPECT(!pc.asked("2.5.0-dev").nowhereElse);
}

// The whole way: the stand-in's own authority counts in a development build and nowhere else.
void theDoorLeadsToTheVerdict() {
    const Keys keys;
    const Proof proof(keys);
    Pc pc;
    pc.files["/some/root.pem"] = pemOf(proof.rootDer());

    TEST("a device with a developer's certificates passes in a development build");
    EXPECT(proof.judgeBy(castAnchors(pc.asked("2.5.0-dev").extraRoot)) == AuthFault::None);

    TEST("and fails in a release with the same environment and the same file");
    EXPECT(proof.judgeBy(castAnchors(pc.asked("2.5.0").extraRoot)) == AuthFault::UnknownRoot);
}

} // namespace

int main() {
    return satellite::test::runMain("test_cast_development", [] {
        aReleaseHasNoDoor();
        aDevelopmentBuildHasOne();
        theDoorLeadsToTheVerdict();
    });
}

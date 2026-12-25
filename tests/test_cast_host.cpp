// SPDX-License-Identifier: LGPL-3.0-or-later
// Which versions of this program send a picture to a Cast device, and that the port of one
// that does is there without anything running.
#include "app/app_state.h"
#include "app/cast_host.h"
#include "core/config_store.h"
#include "net/local_iface.h"
#include "net/machine_id.h"
#include "test_util.h"

#include <memory>
#include <string>
#include <vector>

std::unique_ptr<ConfigStore> g_configStore;

namespace {
int interfaceReads = 0;
}

std::string ensureMachineId() { return "00112233445566778899aabbccddeeff"; }
std::vector<LocalInterface> enumerateInterfaces(bool /*withCategory*/) {
    interfaceReads++;
    return {};
}

int main() {
    using namespace satellite::cast;
    return satellite::test::runMain("test_cast_host", [] {
        TEST("a release sends to no Cast device while nothing sends the picture");
        for (const char* version : {"2.5.0", "2.5.0-rc.1", "2.5.0-dev.1", ""}) {
            EXPECT_TELLING(castPort(version) == nullptr, version);
        }

        TEST("a development build does, and looks at no network before it is asked");
        const auto port = castPort("2.5.0-dev");
        EXPECT(port != nullptr && port->supported());
        EXPECT(port != nullptr && port->found() == satellite::screen::CastSearch{});
        EXPECT_EQ(interfaceReads, 0);
    });
}

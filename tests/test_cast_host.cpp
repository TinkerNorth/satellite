// SPDX-License-Identifier: LGPL-3.0-or-later
// Which versions of this program send a picture to a Cast device, and that the port of one
// that does is there without anything running.
#include "app/app_state.h"
#include "app/cast_host.h"
#include "app/cast_media_bridge.h"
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
        TEST("without a media sender, no version opens a Cast port");
        for (const char* version : {"2.5.0", "2.5.0-dev", ""}) {
            EXPECT_TELLING(castPort(version, nullptr) == nullptr, version);
        }

        TEST("with a media sender, both release and dev builds open a quiet Cast port");
        for (const char* version : {"2.5.0", "2.5.0-dev"}) {
            const auto media = std::make_shared<CastMediaBridge>();
            const auto port = castPort(version, media);
            EXPECT_TELLING(port != nullptr && port->supported(), version);
            EXPECT(port != nullptr && port->found() == satellite::screen::CastSearch{});
        }
        EXPECT_EQ(interfaceReads, 0);
    });
}

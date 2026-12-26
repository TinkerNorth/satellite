// SPDX-License-Identifier: LGPL-3.0-or-later
#include "core/screen/win_vpl_lookup.h"
#include "test_util.h"

#include <string>
#include <vector>

using namespace satellite::screen;

namespace {

void testParseIntelDeviceInstanceId() {
    TEST("extracts vendor and device IDs from Intel PnP display device instance strings");
    const auto arc = parseIntelDeviceInstanceId(
        R"(PCI\VEN_8086&DEV_56A0&SUBSYS_10298086&REV_08\6&1A2B3C4D&0&00080008)");
    EXPECT(arc.has_value());
    if (arc) {
        EXPECT_EQ(arc->vendorId, 0x8086U);
        EXPECT_EQ(arc->deviceId, 0x56A0U);
    }

    const auto lower = parseIntelDeviceInstanceId(R"(pci\ven_8086&dev_46a6&subsys_00000000)");
    EXPECT(lower.has_value());
    if (lower) {
        EXPECT_EQ(lower->vendorId, 0x8086U);
        EXPECT_EQ(lower->deviceId, 0x46A6U);
    }

    TEST("rejects non-Intel GPUs and malformed instance IDs");
    const std::string nvId = R"(PCI\VEN_10DE&DEV_2684&SUBSYS_00000000)";
    const std::string amdId = R"(PCI\VEN_1002&DEV_744C)";
    const std::string badId = R"(PCI\VEN_8086&DEV_ZZZZ)";
    EXPECT(!parseIntelDeviceInstanceId(nvId).has_value());
    EXPECT(!parseIntelDeviceInstanceId(amdId).has_value());
    EXPECT(!parseIntelDeviceInstanceId(badId).has_value());
    EXPECT(!parseIntelDeviceInstanceId("").has_value());
}

void testTrustedIntelDriverDir() {
    const std::string win = R"(C:\Windows)";

    TEST("accepts DriverStore FileRepository and System32 paths case-insensitively");
    const std::string goodRepo =
        R"(C:\Windows\System32\DriverStore\FileRepository\iigd_dch.inf_amd64_a1b2c3d4)";
    const std::string goodRepoSlash =
        "c:/windows/system32/driverstore/filerepository/iigd_dch.inf_amd64_9999/";
    const std::string sys32 = R"(C:\Windows\System32)";
    const std::string sys32Trail = R"(C:\Windows\System32\)";
    EXPECT(isTrustedIntelDriverDir(goodRepo, win));
    EXPECT(isTrustedIntelDriverDir(goodRepoSlash, win));
    EXPECT(isTrustedIntelDriverDir(sys32, win));
    EXPECT(isTrustedIntelDriverDir(sys32Trail, win));

    TEST("rejects CWD, relative paths, UNC paths, traversal segments, and untrusted folders");
    const std::string relRepo = R"(DriverStore\FileRepository\iigd)";
    const std::string uncShare = R"(\\attacker\share\driver)";
    const std::string uncDevice = R"(\\?\UNC\attacker\share)";
    const std::string traversalRepo =
        R"(C:\Windows\System32\DriverStore\FileRepository\..\..\Temp\evil)";
    const std::string usersPublic = R"(C:\Users\Public\Downloads)";
    const std::string sys32Evil = R"(C:\Windows\System32Evil\foo)";
    const std::string repoEvil = R"(C:\Windows\System32\DriverStore\FileRepositoryEvil\x)";
    const std::string repoRoot = R"(C:\Windows\System32\DriverStore\FileRepository)";
    EXPECT(!isTrustedIntelDriverDir("", win));
    EXPECT(!isTrustedIntelDriverDir(".", win));
    EXPECT(!isTrustedIntelDriverDir(relRepo, win));
    EXPECT(!isTrustedIntelDriverDir(uncShare, win));
    EXPECT(!isTrustedIntelDriverDir(uncDevice, win));
    EXPECT(!isTrustedIntelDriverDir(traversalRepo, win));
    EXPECT(!isTrustedIntelDriverDir(usersPublic, win));
    EXPECT(!isTrustedIntelDriverDir(sys32Evil, win));
    EXPECT(!isTrustedIntelDriverDir(repoEvil, win));
    EXPECT(!isTrustedIntelDriverDir(repoRoot, win));
}

void testSelectIntelRuntimeDll() {
    TEST("prefers libmfx64-gen.dll over libvpl*.dll and legacy libmfxhw64.dll");
    const std::vector<std::string> all = {"libmfxhw64.dll", "libvpl_gpu.dll", "libmfx64-gen.dll",
                                          "igfx.dll"};
    const auto chosen = selectIntelRuntimeDll(all);
    EXPECT(chosen.has_value());
    if (chosen) EXPECT_EQ(*chosen, std::string("libmfx64-gen.dll"));

    TEST("never picks dispatcher DLLs or the software reference runtime");
    const std::vector<std::string> badOnly = {"libvpl.dll", "libvpld.dll", "libmfx.dll",
                                              "libvplswref64.dll", "other.dll"};
    EXPECT(!selectIntelRuntimeDll(badOnly).has_value());

    TEST("falls back to legacy libmfxhw64.dll when no 2.x runtime exists");
    const std::vector<std::string> legacy = {"libvpl.dll", "LIBMFXHW64.DLL"};
    const auto legacyChoice = selectIntelRuntimeDll(legacy);
    EXPECT(legacyChoice.has_value());
    if (legacyChoice) EXPECT_EQ(*legacyChoice, std::string("LIBMFXHW64.DLL"));

    TEST("rejects any candidate containing path separators");
    const std::vector<std::string> traversal = {R"(..\libmfx64-gen.dll)", "sub/libmfx64-gen.dll"};
    EXPECT(!selectIntelRuntimeDll(traversal).has_value());

    TEST("joinWindowsPath produces a single separator");
    const std::string sys32Trail = R"(C:\Windows\System32\)";
    const std::string sys32 = R"(C:\Windows\System32)";
    const std::string joinedExpected = R"(C:\Windows\System32\libmfx64-gen.dll)";
    EXPECT_EQ(joinWindowsPath(sys32Trail, "libmfx64-gen.dll"), joinedExpected);
    EXPECT_EQ(joinWindowsPath(sys32, "libmfx64-gen.dll"), joinedExpected);
}

} // namespace

int main() {
    return satellite::test::runMain("test_win_vpl_lookup", [] {
        testParseIntelDeviceInstanceId();
        testTrustedIntelDriverDir();
        testSelectIntelRuntimeDll();
    });
}

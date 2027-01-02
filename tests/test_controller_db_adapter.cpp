// SPDX-License-Identifier: LGPL-3.0-or-later

// adapters/controller_db_adapter: the real SHA-256, the copy the binary ships
// held to its own manifest, and the flat-file cache written and read back.
#include "../src/adapters/controller_db_adapter.h"
#include "../src/core/controller_db.h"
#include "../src/core/file_util.h"
#include "../src/net/atomic_file.h"
#include "unreadable_file.h"

#include <sodium.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <string>
#include <system_error>

#include "test_util.h"

using namespace satellite;

namespace {

bool writeBesideAndRename(const std::filesystem::path& path, const std::string& bytes) {
    return atomicWriteFilePath(path, bytes); // as the product does
}

struct TempDir {
    std::filesystem::path path;
    TempDir() {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = std::filesystem::temp_directory_path() / satellite::test::foreignName();
        path += std::to_string(stamp);
        std::error_code ec;
        std::filesystem::create_directories(path, ec);
        EXPECT(!ec);
    }
    ~TempDir() { satellite::test::removeTestDir(path); }
};

std::string bundledDir() { return std::string(WEB_DIR) + "/controllers/v1"; }

} // namespace

static void test_sha256() {
    TEST("sha256Hex is SHA-256 in lowercase hex (FIPS 180-2 'abc')");
    ControllerDbAdapter a(bundledDir(), "", nullptr, nullptr);
    EXPECT_EQ(a.sha256Hex("abc"),
              std::string("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
}

static void test_bundled_copy_matches_its_manifest() {
    TEST("the shipped copy's bytes match the SHA-256 and sizes its manifest pins");
    ControllerDbAdapter a(bundledDir(), "", nullptr, nullptr);
    ControllerDbFiles files;
    EXPECT(a.readBundled(files));
    EXPECT_EQ(files.files.size(), size_t{7});
    ControllerDbSnapshot snap;
    const Sha256Fn sha = [&a](const std::string& b) { return a.sha256Hex(b); };
    EXPECT(buildControllerDbSnapshot(files, DbSource::Bundled, sha, snap) == SnapshotBuild::Ok);
    EXPECT_EQ(snap.db.records.size(), size_t{272});
}

static void test_cache_round_trip() {
    TEST("cache names are flat: the manifest path with '/' as '-'");
    EXPECT_EQ(controllerDbCacheName("strings/pt-BR.json"),
              std::string("controllerdb-strings-pt-BR.json"));
    EXPECT_EQ(controllerDbCacheName("manifest.json"), std::string("controllerdb-manifest.json"));

    TEST("a listed file's cache name carries its SHA-256");
    EXPECT_EQ(controllerDbCacheFileName("strings/de.json", "ab12"),
              std::string("controllerdb-ab12-strings-de.json"));

    TEST("no cache reads as absent");
    TempDir dir;
    ControllerDbAdapter a(bundledDir(), dir.path, nullptr, writeBesideAndRename);
    ControllerDbFiles none;
    EXPECT(!a.readCache(none));

    TEST("a written cache reads back byte for byte");
    ControllerDbFiles shipped;
    a.readBundled(shipped);
    EXPECT(a.writeCache(shipped));
    ControllerDbFiles back;
    EXPECT(a.readCache(back));
    EXPECT(back.manifest == shipped.manifest);
    EXPECT(back.files == shipped.files);
    const std::string deName =
        controllerDbCacheFileName("strings/de.json", a.sha256Hex(shipped.files["strings/de.json"]));
    EXPECT(std::filesystem::exists(dir.path / deName));

    TEST("a cache missing a file its manifest lists reads as absent");
    std::filesystem::remove(dir.path / deName);
    EXPECT(!a.readCache(back));
}

// A writer that fails its `failAt`-th call (1-based) and writes the rest.
struct FailingWriter {
    int failAt = 0;
    int calls = 0;
    bool operator()(const std::filesystem::path& path, const std::string& bytes) {
        calls++;
        if (calls == failAt) return false;
        return writeBesideAndRename(path, bytes);
    }
};

// The shipped copy with strings/de.json changed and the manifest saying so.
ControllerDbFiles nextCopy(ControllerDbAdapter& a, const ControllerDbFiles& shipped) {
    ControllerDbFiles next = shipped;
    const std::string oldSha = a.sha256Hex(next.files["strings/de.json"]);
    next.files["strings/de.json"] += ' ';
    const std::string newSha = a.sha256Hex(next.files["strings/de.json"]);
    const size_t at = next.manifest.find(oldSha);
    if (at != std::string::npos) next.manifest.replace(at, oldSha.size(), newSha);
    return next;
}

static void test_cache_swap_is_atomic() {
    TempDir dir;
    ControllerDbAdapter good(bundledDir(), dir.path, nullptr, writeBesideAndRename);
    ControllerDbFiles shipped;
    good.readBundled(shipped);
    EXPECT(good.writeCache(shipped));
    const ControllerDbFiles next = nextCopy(good, shipped);

    for (size_t failAt = 1; failAt <= next.files.size(); failAt++) {
        TEST("a cache write that fails at any step leaves the previous cache whole");
        FailingWriter writer;
        writer.failAt = static_cast<int>(failAt);
        ControllerDbAdapter failing(bundledDir(), dir.path, nullptr, std::ref(writer));
        EXPECT(!failing.writeCache(next));
        ControllerDbFiles back;
        EXPECT(good.readCache(back));
        EXPECT(back.manifest == shipped.manifest);
        EXPECT(back.files == shipped.files);
    }

    TEST("a cache whose manifest cannot be read is left whole, and nothing is written beside it");
    const std::filesystem::path manifest = dir.path / controllerDbCacheName("manifest.json");
    {
        const satellite::test::Unreadable held(manifest);
        FailingWriter writer;
        ControllerDbAdapter other(bundledDir(), dir.path, nullptr, std::ref(writer));
        ControllerDbFiles none;
        EXPECT(!other.readCache(none));
        EXPECT(!other.writeCache(next));
        EXPECT_EQ(writer.calls, 0);
    }
    ControllerDbFiles kept;
    EXPECT(good.readCache(kept) && kept.manifest == shipped.manifest &&
           kept.files == shipped.files);

    TEST("a cache write that succeeds swaps the whole set in");
    EXPECT(good.writeCache(next));
    ControllerDbFiles back;
    EXPECT(good.readCache(back));
    EXPECT(back.manifest == next.manifest);
    EXPECT(back.files == next.files);

    TEST("after the swap the previous set's file no longer named is gone");
    const std::string oldDe = controllerDbCacheFileName(
        "strings/de.json", good.sha256Hex(shipped.files.at("strings/de.json")));
    EXPECT(!std::filesystem::exists(dir.path / oldDe));
    const std::string keptEn = controllerDbCacheFileName(
        "strings/en.json", good.sha256Hex(shipped.files.at("strings/en.json")));
    EXPECT(std::filesystem::exists(dir.path / keptEn));
}

static void test_damaged_manifest() {
    TEST("a manifest that is damaged is kept aside, and the next copy takes its place");
    TempDir dir;
    ControllerDbAdapter a(bundledDir(), dir.path, nullptr, writeBesideAndRename);
    ControllerDbFiles shipped;
    a.readBundled(shipped);
    EXPECT(a.writeCache(shipped));
    const std::filesystem::path manifest = dir.path / controllerDbCacheName("manifest.json");
    std::filesystem::resize_file(manifest, 20);
    ControllerDbFiles back;
    EXPECT(!a.readCache(back));
    std::filesystem::path aside = manifest;
    aside += ".damaged-1";
    EXPECT_EQ(std::filesystem::file_size(aside), std::uintmax_t{20});
    EXPECT(a.writeCache(shipped));
    EXPECT(a.readCache(back) && back.manifest == shipped.manifest);
}

static void test_fetch_without_transport() {
    TEST("with no HTTP GET wired, a fetch fails rather than pretending");
    ControllerDbAdapter a(bundledDir(), "", nullptr, nullptr);
    EXPECT(a.fetch("https://dish.tinkernorth.com/controllers/v1/manifest.json", "").outcome ==
           DbFetch::Failed);
}

static void test_non_ascii_bundled_and_cache_paths() {
    TEST("SAT-13: ControllerDbAdapter reads bundled and cache files under non-ASCII UTF-8 folders");
    TempDir dir;
    const std::filesystem::path bundled =
        dir.path / pathFromUtf8("bundled-\xD0\x98\xD0\xB3\xD1\x80\xD1\x8B");
    const std::filesystem::path cache = dir.path / pathFromUtf8("cache-\xE6\x97\xA5\xE6\x9C\xAC");
    std::filesystem::create_directories(bundled / "strings");
    std::filesystem::create_directories(cache);

    ControllerDbAdapter src(bundledDir(), "", nullptr, nullptr);
    ControllerDbFiles shipped;
    EXPECT(src.readBundled(shipped));
    EXPECT(writeBesideAndRename(bundled / satellite::CONTROLLER_DB_MANIFEST, shipped.manifest));
    for (const auto& [rel, bytes] : shipped.files) {
        const std::filesystem::path target = bundled / pathFromUtf8(rel);
        std::filesystem::create_directories(target.parent_path());
        EXPECT(writeBesideAndRename(target, bytes));
    }

    ControllerDbAdapter dst(bundled, cache, nullptr, writeBesideAndRename);
    ControllerDbFiles loaded;
    EXPECT(dst.readBundled(loaded));
    EXPECT(loaded.manifest == shipped.manifest);
    EXPECT(loaded.files == shipped.files);
    EXPECT(dst.writeCache(loaded));
    ControllerDbFiles cached;
    EXPECT(dst.readCache(cached));
    EXPECT(cached.manifest == shipped.manifest);
    EXPECT(cached.files == shipped.files);
}

int main() {
    return satellite::test::runMain("controller_db_adapter", []() -> int {
        if (sodium_init() < 0) return 1;
        satellite::test::beNobodySpecial();
        test_sha256();
        test_bundled_copy_matches_its_manifest();
        test_cache_round_trip();
        test_cache_swap_is_atomic();
        test_damaged_manifest();
        test_fetch_without_transport();
        test_non_ascii_bundled_and_cache_paths();
        return 0;
    });
}

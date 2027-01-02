// SPDX-License-Identifier: LGPL-3.0-or-later
// narrowPrivateFiles (platform/posix/config_posix.cpp), run by the Linux and
// macOS platform suites against a directory of their own.
#pragma once

#include "config_posix.h"
#include "test_util.h"

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <fstream>
#include <string>
#include <vector>

namespace private_files_cases {

inline unsigned modeAt(const std::string& p) {
    struct stat st{};
    return lstat(p.c_str(), &st) == 0 ? static_cast<unsigned>(st.st_mode & 0777U) : 0U;
}

inline bool writeWithMode(const std::string& p, mode_t mode) {
    {
        std::ofstream f(p);
        f << "secret";
    }
    return chmod(p.c_str(), mode) == 0;
}

inline PrivateFileReport reportFor(const std::vector<PrivateFileReport>& reports,
                                   const std::string& path) {
    const auto it = std::find_if(reports.begin(), reports.end(),
                                 [&path](const PrivateFileReport& r) { return r.path == path; });
    return it != reports.end() ? *it : PrivateFileReport{};
}

// `base` is an empty directory the caller removes afterwards.
inline void run(const std::string& base) {
    const std::string dir = base + "/private";
    EXPECT(mkdir(dir.c_str(), 0700) == 0);
    const std::string config = dir + "/config.json";
    const std::string configBak = dir + "/config.json.bak";
    const std::string key = dir + "/server-key.pem";
    const std::string keyBak = dir + "/server-key.pem.bak";
    const std::string paired = dir + "/gamestream_paired.json";
    EXPECT(writeWithMode(config, 0644));
    EXPECT(writeWithMode(configBak, 0644));
    EXPECT(writeWithMode(key, 0644));
    EXPECT(writeWithMode(keyBak, 0640));
    EXPECT(writeWithMode(paired, 0640));

    TEST("narrowPrivateFiles: config.json, the TLS key and GameStream's pairings left wider become "
         "0600");
    const std::vector<PrivateFileReport> first = narrowPrivateFiles(dir);
    EXPECT_EQ(modeAt(config), 0600U);
    EXPECT_EQ(modeAt(configBak), 0600U);
    EXPECT_EQ(modeAt(key), 0600U);
    EXPECT_EQ(modeAt(keyBak), 0600U);
    EXPECT_EQ(modeAt(paired), 0600U);

    TEST("narrowPrivateFiles: each narrowed file is reported with the mode it had");
    const PrivateFileReport narrowed = reportFor(first, config);
    EXPECT(narrowed.state == PrivateFileState::Narrowed);
    EXPECT_EQ(narrowed.modeBefore, 0644U);
    EXPECT(privateFileLogLine(narrowed).find("0644") != std::string::npos);
    EXPECT(reportFor(first, paired).state == PrivateFileState::Narrowed);

    TEST("narrowPrivateFiles: a file that is not there is left absent and not reported");
    const PrivateFileReport absent = reportFor(first, dir + "/config.json.tmp");
    EXPECT(absent.state == PrivateFileState::Absent);
    EXPECT(privateFileLogLine(absent).empty());
    EXPECT_EQ(modeAt(dir + "/config.json.tmp"), 0U);

    TEST("narrowPrivateFiles: a file already 0600 is left as it is and not reported");
    const std::vector<PrivateFileReport> second = narrowPrivateFiles(dir);
    EXPECT(reportFor(second, config).state == PrivateFileState::Private);
    EXPECT(privateFileLogLine(reportFor(second, config)).empty());
    EXPECT_EQ(modeAt(config), 0600U);

    TEST("narrowPrivateFiles: a symlink in a file's place is not followed, and is reported");
    const std::string target = base + "/elsewhere";
    EXPECT(writeWithMode(target, 0644));
    EXPECT(unlink(paired.c_str()) == 0);
    EXPECT(symlink(target.c_str(), paired.c_str()) == 0);
    const PrivateFileReport link = reportFor(narrowPrivateFiles(dir), paired);
    EXPECT(link.state == PrivateFileState::NotAFile);
    EXPECT(!privateFileLogLine(link).empty());
    EXPECT_EQ(modeAt(target), 0644U);
}

} // namespace private_files_cases

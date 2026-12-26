#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Unit tests for scripts/tidy-cache.py."""
import importlib.util
import os
import tempfile
import unittest

_SPEC = importlib.util.spec_from_file_location(
    "tidy_cache", os.path.join(os.path.dirname(__file__), "tidy-cache.py")
)
tidy_cache = importlib.util.module_from_spec(_SPEC)
_SPEC.loader.exec_module(tidy_cache)


class TidyCacheTests(unittest.TestCase):
    def test_parse_make_deps_posix(self):
        out = "foo.o: src/a.cpp \\\n  src/a.h /usr/include/stdio.h \\\n  path\\ with\\ space.h\n"
        self.assertEqual(
            tidy_cache.parse_make_deps(out),
            ["src/a.cpp", "src/a.h", "/usr/include/stdio.h", "path with space.h"],
        )

    def test_parse_make_deps_windows_drive_letters(self):
        out = (
            "CMakeFiles/x.dir/a.cpp.obj: D:/a/satellite/src/a.cpp \\\n"
            "  C:/msys64/mingw64/include/c++/14/vector \\\n"
            "  C:\\Program\\ Files\\SDK\\foo.h\n"
        )
        self.assertEqual(
            tidy_cache.parse_make_deps(out),
            [
                "D:/a/satellite/src/a.cpp",
                "C:/msys64/mingw64/include/c++/14/vector",
                "C:\\Program Files\\SDK\\foo.h",
            ],
        )

    def test_split_command_windows_preserves_backslashes_and_escaped_quotes(self):
        cmd = (
            r'C:\msys64\mingw64\bin\g++.exe @CMakeFiles\app.dir\includes_CXX.rsp '
            r'-DSATELLITE_VERSION_RESOLVED=\"2.5.0-dev\" -DSATELLITE_SENTRY_DSN=\"\" '
            r'-I"C:\Program Files\x" -c a.cpp'
        )
        self.assertEqual(
            tidy_cache.split_command_preserving_backslashes(cmd, posix=False),
            [
                r"C:\msys64\mingw64\bin\g++.exe",
                r"@CMakeFiles\app.dir\includes_CXX.rsp",
                '-DSATELLITE_VERSION_RESOLVED="2.5.0-dev"',
                '-DSATELLITE_SENTRY_DSN=""',
                r"-IC:\Program Files\x",
                "-c",
                "a.cpp",
            ],
        )

    def test_split_command_posix_handles_escaped_quotes(self):
        cmd = r'/usr/bin/c++ -DSATELLITE_VERSION_RESOLVED=\"2.5.0-dev\" -DSATELLITE_SENTRY_DSN=\"\" -c a.cpp'
        self.assertEqual(
            tidy_cache.split_command_preserving_backslashes(cmd, posix=True),
            [
                "/usr/bin/c++",
                '-DSATELLITE_VERSION_RESOLVED="2.5.0-dev"',
                '-DSATELLITE_SENTRY_DSN=""',
                "-c",
                "a.cpp",
            ],
        )

    def test_build_dep_command_strips_launcher_and_output_flags(self):
        entry = {
            "arguments": [
                "/usr/bin/ccache",
                "/usr/bin/g++",
                "-DFOO=1",
                "-flto=4",
                "-c",
                "-o",
                "foo.o",
                "src/foo.cpp",
            ]
        }
        self.assertEqual(
            tidy_cache.build_dep_command(entry),
            ["/usr/bin/g++", "-DFOO=1", "src/foo.cpp", "-M", "-MF", "-"],
        )

    def test_select_shard_partitions_completely_and_disjointly(self):
        files = [f"src/f{i}.cpp" for i in range(11)]
        s1 = tidy_cache.select_shard(files, "1/3")
        s2 = tidy_cache.select_shard(files, "2/3")
        s3 = tidy_cache.select_shard(files, "3/3")
        self.assertEqual(sorted(s1 + s2 + s3), sorted(files))
        self.assertEqual(len(s1) + len(s2) + len(s3), len(files))
        self.assertTrue(set(s1).isdisjoint(s2))
        self.assertTrue(set(s2).isdisjoint(s3))

    def test_stamp_round_trip(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "passed.txt")
            d1 = "a" * 64
            d2 = "b" * 64
            tidy_cache.save_stamp_set(path, {d1, d2})
            self.assertEqual(tidy_cache.load_stamp_set(path), {d1, d2})


if __name__ == "__main__":
    unittest.main()

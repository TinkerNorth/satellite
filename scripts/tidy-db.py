#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-3.0-or-later
#
# scripts/check-tidy.sh's compile database, made clang's: reads the build's
# compile_commands.json (argv[1]), writes the first-party entries to argv[2]
# with what only gcc understands rewritten (see check-tidy.sh), and prints the
# first-party translation units, one per line.
import json, os, re, shlex, sys


def canonical_flag_signature(compiler, rest, is_list):
    """Return a signature of flags affecting clang-tidy (excluding -o/-M*/-flto)."""
    if is_list:
        tokens = [compiler] + list(rest)
    else:
        try:
            tokens = shlex.split(compiler + " " + rest, posix=(os.name != "nt"))
        except ValueError:
            return compiler + " " + rest
    sig = []
    i = 0
    while i < len(tokens):
        t = tokens[i]
        if t in ("-o", "-MF", "-MT", "-MQ"):
            i += 2
            continue
        if t in ("-MD", "-MMD", "-MP") or t.startswith("-flto"):
            i += 1
            continue
        sig.append(t)
        i += 1
    return tuple(sig)


root = os.getcwd()
seen_files = set()
seen_variants = set()
kept = []
for entry in json.load(open(sys.argv[1])):
    path = os.path.normpath(os.path.join(entry["directory"], entry["file"]))
    rel = os.path.relpath(path, root)
    if rel.split(os.sep)[0] not in ("src", "tests", "tools"):
        continue
    if "arguments" in entry:
        args = ["-flto" if re.fullmatch(r"-flto=.*", a) else a for a in entry["arguments"]]
        if len(args) >= 2 and os.path.basename(args[0].replace("\\", "/")).lower() in (
            "ccache",
            "ccache.exe",
            "sccache",
            "sccache.exe",
        ):
            args = args[1:]
        compiler, rest = args[0], args[1:]
    else:
        # The command line stays text: MinGW Makefiles' response-file paths
        # carry backslashes a shell-style split would eat.
        command = re.sub(r"(?<=\s)-flto=\S+", "-flto", entry["command"])
        first = re.match(r'\s*("[^"]*"|\S+)', command)
        compiler, rest = first.group(1), command[first.end() :]
        if os.path.basename(compiler.strip('"').replace("\\", "/")).lower() in (
            "ccache",
            "ccache.exe",
            "sccache",
            "sccache.exe",
        ):
            nxt = re.match(r'\s*("[^"]*"|\S+)', rest)
            if nxt:
                compiler, rest = nxt.group(1), rest[nxt.end() :]
    unquoted = compiler.strip('"').replace("\\", "/")
    extra_args = []
    if "mingw" in unquoted.lower():
        sysroot = os.path.normpath(os.path.join(os.path.dirname(unquoted), ".."))
        extra_args = ["--target=x86_64-w64-mingw32", "--sysroot=" + sysroot.replace("\\", "/")]
    out = {"directory": entry["directory"], "file": entry["file"]}
    if isinstance(rest, list):
        out["arguments"] = [compiler] + extra_args + rest
    else:
        out["command"] = " ".join([compiler] + extra_args) + rest

    variant_key = (rel, canonical_flag_signature(compiler, rest, isinstance(rest, list)))
    if variant_key not in seen_variants:
        seen_variants.add(variant_key)
        kept.append(out)
    if rel not in seen_files:
        seen_files.add(rel)
        print(rel.replace(os.sep, "/"))
json.dump(kept, open(sys.argv[2], "w"), indent=1)

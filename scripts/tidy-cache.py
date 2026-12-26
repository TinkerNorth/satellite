#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-3.0-or-later
#
# Content-addressed cache and deterministic sharding for scripts/check-tidy.sh.
#
# A translation unit's clang-tidy pass is keyed by SHA-256 over:
#   - clang-tidy version and .clang-tidy configuration bytes
#   - every rewritten compile command/arguments variant for that TU in the
#     clang-tidy compile database, plus extra clang-tidy flags
#   - the raw bytes of the source file and EVERY header file the compiler's
#     dependency scanner (-M -MF -) reports across all variants of that TU
#     (project and system headers alike)
#
# Raw bytes are hashed rather than comment-stripped preprocessed output so
# comment edits (including // NOLINT) invalidate the entry. If dependency
# scanning fails or any dependency path cannot be read, the TU is treated as
# a cache miss and checked unconditionally. Only exit-0 clang-tidy runs are
# recorded.
import concurrent.futures
import hashlib
import json
import os
import re
import shlex
import subprocess
import sys


def parse_make_deps(text):
    """Parse Make-format dependency output (`target: dep1 dep2 ...`) on POSIX and Windows."""
    joined = re.sub(r"\\\r?\n", " ", text)
    colon = -1
    i = 0
    n = len(joined)
    while i < n:
        ch = joined[i]
        if ch == "\\" and i + 1 < n:
            i += 2
            continue
        if ch == ":" and (i + 1 == n or joined[i + 1] in (" ", "\t", "\r", "\n")):
            colon = i
            break
        i += 1
    if colon < 0:
        return None

    body = joined[colon + 1 :]
    deps = []
    buf = []
    i = 0
    m = len(body)
    while i < m:
        ch = body[i]
        if ch in (" ", "\t", "\r", "\n"):
            if buf:
                deps.append("".join(buf))
                buf = []
            i += 1
        elif ch == "\\" and i + 1 < m and body[i + 1] in (" ", "#", "$"):
            buf.append(body[i + 1])
            i += 2
        else:
            buf.append(ch)
            i += 1
    if buf:
        deps.append("".join(buf))
    return deps


def split_command_preserving_backslashes(cmd, posix=None):
    """Split a compile_commands.json command string cleanly on POSIX and Windows.

    Handles CMake's shell-escaped string defines like -DFOO=\"bar\" (outside
    quotes) while preserving Windows path backslashes like C:\\msys64\\...
    """
    if posix is None:
        posix = os.name != "nt"
    if posix:
        return shlex.split(cmd, posix=True)

    tokens = []
    buf = []
    in_quote = None
    i = 0
    n = len(cmd)
    while i < n:
        ch = cmd[i]
        if in_quote:
            if ch == in_quote:
                in_quote = None
                i += 1
            elif ch == "\\" and in_quote == '"' and i + 1 < n and cmd[i + 1] == '"':
                buf.append('"')
                i += 2
            else:
                buf.append(ch)
                i += 1
        else:
            if ch == "\\" and i + 1 < n and cmd[i + 1] == '"':
                # Escaped literal quote inside e.g. -DFOO=\"bar\"
                buf.append('"')
                i += 2
            elif ch in ('"', "'"):
                in_quote = ch
                i += 1
            elif ch in (" ", "\t", "\r", "\n"):
                if buf:
                    tokens.append("".join(buf))
                    buf = []
                i += 1
            else:
                buf.append(ch)
                i += 1
    if buf:
        tokens.append("".join(buf))
    return tokens


def strip_launcher(args):
    if len(args) >= 2 and os.path.basename(args[0].replace("\\", "/")).lower() in (
        "ccache",
        "ccache.exe",
        "sccache",
        "sccache.exe",
    ):
        return args[1:]
    return args


def build_dep_command(entry, posix=None):
    if "arguments" in entry:
        args = list(entry["arguments"])
    else:
        args = split_command_preserving_backslashes(entry["command"], posix=posix)
    args = strip_launcher(args)
    if not args:
        return None
    out = [args[0]]
    i = 1
    while i < len(args):
        a = args[i]
        if a in ("-o", "-MF", "-MT", "-MQ"):
            i += 2
            continue
        if a in ("-c", "-MD", "-MMD", "-MP", "-M", "-MM"):
            i += 1
            continue
        if a.startswith("-flto") or a.startswith("-Wa,") or a.startswith("-Wl,"):
            i += 1
            continue
        out.append(a)
        i += 1
    out.extend(["-M", "-MF", "-"])
    return out


def normalize_path_for_key(path, root):
    norm = os.path.normpath(path).replace("\\", "/")
    norm_root = os.path.normpath(root).replace("\\", "/").rstrip("/")
    if norm == norm_root:
        return "<ROOT>"
    if norm.startswith(norm_root + "/"):
        return "<ROOT>/" + norm[len(norm_root) + 1 :]
    return norm


def normalize_text_for_key(text, root):
    norm_root = os.path.normpath(root)
    text = text.replace(norm_root, "<ROOT>")
    text = text.replace(norm_root.replace("\\", "/"), "<ROOT>")
    return text


def select_shard(files, shard_spec):
    if not shard_spec:
        return list(files)
    m = re.fullmatch(r"([0-9]+)/([0-9]+)", shard_spec.strip())
    if not m:
        raise ValueError(f"invalid TIDY_SHARD '{shard_spec}'; expected I/N (1-indexed)")
    idx, total = int(m.group(1)), int(m.group(2))
    if total < 1 or idx < 1 or idx > total:
        raise ValueError(f"TIDY_SHARD '{shard_spec}' out of range")
    return [f for pos, f in enumerate(files) if (pos % total) == (idx - 1)]


def scan_entry_deps(orig_entry):
    cmd = build_dep_command(orig_entry)
    if not cmd:
        return None
    env = os.environ.copy()
    compiler_dir = os.path.dirname(cmd[0].replace("\\", "/"))
    if compiler_dir and os.path.isdir(compiler_dir):
        env["PATH"] = compiler_dir + os.pathsep + env.get("PATH", "")
    try:
        res = subprocess.run(
            cmd,
            cwd=orig_entry["directory"],
            env=env,
            capture_output=True,
            text=True,
            timeout=120,
        )
    except (OSError, subprocess.SubprocessError):
        return None
    if res.returncode != 0:
        return None
    deps = parse_make_deps(res.stdout)
    if not deps:
        return None
    resolved = []
    for d in deps:
        full = d if os.path.isabs(d) else os.path.normpath(os.path.join(orig_entry["directory"], d))
        resolved.append(full)
    return resolved


def scan_tu_all_deps(rel, orig_entries):
    all_deps = set()
    for entry in orig_entries:
        deps = scan_entry_deps(entry)
        if not deps:
            return rel, None
        all_deps.update(deps)
    return rel, sorted(all_deps)


def file_sha256(path, cache):
    norm = os.path.normpath(path)
    if norm in cache:
        return cache[norm]
    try:
        h = hashlib.sha256()
        with open(norm, "rb") as fh:
            while True:
                chunk = fh.read(65536)
                if not chunk:
                    break
                h.update(chunk)
        digest = h.hexdigest()
    except OSError:
        digest = None
    cache[norm] = digest
    return digest


def load_stamp_set(stamp_file):
    if not os.path.isfile(stamp_file):
        return set()
    stamps = set()
    with open(stamp_file, encoding="utf-8") as fh:
        for line in fh:
            line = line.strip()
            if len(line) == 64:
                stamps.add(line)
    return stamps


def save_stamp_set(stamp_file, stamps):
    os.makedirs(os.path.dirname(stamp_file), exist_ok=True)
    tmp = stamp_file + ".tmp"
    with open(tmp, "w", encoding="utf-8") as fh:
        for digest in sorted(stamps):
            fh.write(digest + "\n")
    os.replace(tmp, stamp_file)


def compute_tu_keys(files, orig_by_rel, tidy_by_rel, global_prefix, root, jobs):
    """Return {rel: sha256_hex_or_None} for each translation unit across all its DB variants."""
    dep_results = {}
    with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
        futs = {
            pool.submit(scan_tu_all_deps, rel, orig_by_rel[rel]): rel
            for rel in files
            if orig_by_rel.get(rel) and tidy_by_rel.get(rel)
        }
        for fut in concurrent.futures.as_completed(futs):
            rel, deps = fut.result()
            dep_results[rel] = deps

    file_hash_cache = {}
    keys = {}
    for rel in files:
        deps = dep_results.get(rel)
        tidy_entries = tidy_by_rel.get(rel)
        if not deps or not tidy_entries:
            keys[rel] = None
            continue
        h = hashlib.sha256()
        h.update(global_prefix.encode("utf-8"))
        h.update(b"\0tu\0")
        h.update(rel.encode("utf-8"))
        h.update(b"\0cmds\0")
        cmd_reprs = []
        for tidy_entry in tidy_entries:
            if "arguments" in tidy_entry:
                cmd_reprs.append(
                    "\0".join(normalize_text_for_key(a, root) for a in tidy_entry["arguments"])
                )
            else:
                cmd_reprs.append(normalize_text_for_key(tidy_entry["command"], root))
        for cmd_repr in sorted(cmd_reprs):
            h.update(cmd_repr.encode("utf-8"))
            h.update(b"\0")
        h.update(b"\0deps\0")
        dep_entries = []
        missing = False
        for dep in sorted(set(deps)):
            fh = file_sha256(dep, file_hash_cache)
            if fh is None:
                missing = True
                break
            dep_entries.append((normalize_path_for_key(dep, root), fh))
        if missing:
            keys[rel] = None
            continue
        for norm_dep, fh in sorted(dep_entries):
            h.update(norm_dep.encode("utf-8"))
            h.update(b"=")
            h.update(fh.encode("ascii"))
            h.update(b"\n")
        keys[rel] = h.hexdigest()
    return keys


def index_db_by_rel(db_path, root):
    by_rel = {}
    with open(db_path, encoding="utf-8") as fh:
        for entry in json.load(fh):
            path = os.path.normpath(os.path.join(entry["directory"], entry["file"]))
            rel = os.path.relpath(path, root).replace(os.sep, "/")
            by_rel.setdefault(rel, []).append(entry)
    return by_rel


def main(argv):
    if len(argv) < 2:
        print("usage: tidy-cache.py <shard|plan|record> ...", file=sys.stderr)
        return 2

    cmd = argv[1]
    if cmd == "shard":
        shard_spec = argv[2] if len(argv) > 2 else ""
        files = [line.strip() for line in sys.stdin if line.strip()]
        for rel in select_shard(files, shard_spec):
            print(rel)
        return 0

    if cmd == "plan":
        orig_db, tidy_db, cache_dir, tidy_version, extra_args, jobs_s, plan_json = argv[2:9]
        root = os.getcwd()
        files = [line.strip() for line in sys.stdin if line.strip()]
        jobs = max(1, int(jobs_s))

        tidy_cfg_hash = hashlib.sha256(open(".clang-tidy", "rb").read()).hexdigest()
        global_prefix = f"v2|{tidy_version}|{tidy_cfg_hash}|{extra_args}"

        orig_by_rel = index_db_by_rel(orig_db, root)
        tidy_by_rel = index_db_by_rel(tidy_db, root)
        keys = compute_tu_keys(files, orig_by_rel, tidy_by_rel, global_prefix, root, jobs)

        stamp_file = os.path.join(cache_dir, "passed.txt")
        passed = load_stamp_set(stamp_file)

        to_check = []
        cached = []
        for rel in files:
            k = keys.get(rel)
            if k is not None and k in passed:
                cached.append(rel)
            else:
                to_check.append(rel)

        with open(plan_json, "w", encoding="utf-8") as fh:
            json.dump({"keys": keys, "cached": cached, "to_check": to_check}, fh)

        for rel in to_check:
            print(rel)
        return 0

    if cmd == "record":
        cache_dir, plan_json = argv[2:4]
        with open(plan_json, encoding="utf-8") as fh:
            plan = json.load(fh)
        stamp_file = os.path.join(cache_dir, "passed.txt")
        stamps = load_stamp_set(stamp_file)
        for digest in plan["keys"].values():
            if digest is not None:
                stamps.add(digest)
        if len(stamps) > 4000:
            stamps = {d for d in plan["keys"].values() if d is not None}
        save_stamp_set(stamp_file, stamps)
        return 0

    print(f"unknown subcommand: {cmd}", file=sys.stderr)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv))

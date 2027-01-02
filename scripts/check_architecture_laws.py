#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-3.0-or-later
"""
Satellite Architecture Laws Gate (Laws A1-A12).

Single zero-dependency Python 3 (stdlib-only, `python3 -I` safe) CI guardrail
enforcing the Round-4 layer boundaries, OS-abstraction discipline, hot-path
lock bans, single Windows capture/encode ownership, file-size shrink-only
ratchets, web ES-module / CSP hygiene, one home for what is easy to get wrong, a
test guard that covers what src/ can do to the PC, no source that nothing builds,
no code of the product that a test's build leaves out, every suite on the list
that says what is tested, and PRIVACY.md parity with persisted files and keys.

Usage:
  python3 -I scripts/check_architecture_laws.py
  python3 -I scripts/check_architecture_laws.py --self-test
"""

from __future__ import annotations

import argparse
from pathlib import Path
import posixpath
import re
import sys
import tempfile
from typing import NamedTuple

REPO_ROOT = Path(__file__).resolve().parent.parent

CPP_EXTS = {".h", ".hpp", ".cpp", ".mm"}

# ── Law A1 constants ─────────────────────────────────────────────────────────
STD_HEADERS = frozenset(
    {
        "algorithm",
        "any",
        "array",
        "atomic",
        "bit",
        "bitset",
        "cctype",
        "cerrno",
        "cfloat",
        "charconv",
        "chrono",
        "cinttypes",
        "climits",
        "cmath",
        "compare",
        "complex",
        "concepts",
        "condition_variable",
        "csignal",
        "cstdarg",
        "cstddef",
        "cstdint",
        "cstdio",
        "cstdlib",
        "cstring",
        "ctime",
        "cwchar",
        "deque",
        "exception",
        "filesystem",
        "format",
        "forward_list",
        "fstream",
        "functional",
        "future",
        "initializer_list",
        "iomanip",
        "ios",
        "iosfwd",
        "iostream",
        "istream",
        "iterator",
        "limits",
        "list",
        "locale",
        "map",
        "memory",
        "mutex",
        "new",
        "numbers",
        "numeric",
        "optional",
        "ostream",
        "queue",
        "random",
        "ranges",
        "ratio",
        "regex",
        "semaphore",
        "set",
        "shared_mutex",
        "span",
        "sstream",
        "stack",
        "stdexcept",
        "streambuf",
        "string",
        "string_view",
        "system_error",
        "thread",
        "tuple",
        "type_traits",
        "typeindex",
        "typeinfo",
        "unordered_map",
        "unordered_set",
        "utility",
        "variant",
        "vector",
        "version",
        "assert.h",
        "ctype.h",
        "errno.h",
        "float.h",
        "inttypes.h",
        "limits.h",
        "locale.h",
        "math.h",
        "signal.h",
        "stdarg.h",
        "stddef.h",
        "stdint.h",
        "stdio.h",
        "stdlib.h",
        "string.h",
        "time.h",
        "wchar.h",
    }
)

# Composition roots in src/app/ allowed to wire adapters/, net/, gamestream/, and
# mirrored platform headers (never platform/<os>/ paths or httplib.h).
APP_COMPOSITION_ROOTS = frozenset(
    {
        "src/app/runtime_host.cpp",
        "src/app/screen_host.cpp",
        "src/app/cast_host.cpp",
    }
)

# Narrow non-core/non-app headers allowed in non-composition src/app/ files.
APP_ALLOWED_EXTERNAL_QUOTED = frozenset(
    {
        "adapters/screen/audio_capture_hub.h",
        "adapters/screen/encode_pipeline_pool.h",
        "adapters/screen/pc_sound_encoder.h",
        "net/cast_lane.h",
        "net/screen_lane.h",
        "net/screen_lanes.h",
    }
)

# Composition-root platform files allowed to reference app/app_state.h or net/webserver.h.
PLATFORM_COMPOSITION_ROOTS = frozenset(
    {
        "src/platform/windows/globals.h",
        "src/platform/windows/main.cpp",
        "src/platform/linux/globals.h",
        "src/platform/linux/main.cpp",
        "src/platform/macos/globals.h",
        "src/platform/macos/main.mm",
    }
)

# ── Law A2 constants ─────────────────────────────────────────────────────────
# Narrow permanent allowlist for OS-specific alignment, atomic wake, or pure path/env hooks in core.
CORE_OS_IFDEF_ALLOWLIST = frozenset(
    {
        "src/core/log_writer.cpp",
        "src/core/log_writer.h",
        "src/core/mpsc_queue.h",
        "src/core/platform_info.h",
        "src/core/screen/library_index.cpp",
        "src/core/screen/pass_count.h",
        "src/core/screen/picture_link.h",
        "src/core/sys/timed_wake.h",
        "src/core/worker_wake.h",
    }
)

OS_IFDEF_RE = re.compile(
    r"^\s*#\s*(?:ifdef|ifndef|if|elif)\b[^\n]*\b(?:_WIN32|WIN32|__APPLE__|__linux__|__MACH__)\b",
    re.MULTILINE,
)

# ── Law A3 constants ─────────────────────────────────────────────────────────
ZOMBIE_FILES = (
    "src/core/screen/screen_director.h",
    "src/core/screen/screen_director.cpp",
    "src/core/screen/stream_registry.h",
    "src/core/screen/stream_registry.cpp",
    "src/platform/windows/screen/windows_picture_port.h",
    "src/platform/windows/screen/windows_picture_port.cpp",
)

ZOMBIE_BASENAMES = (
    "screen_director.h",
    "screen_director.cpp",
    "stream_registry.h",
    "stream_registry.cpp",
    "windows_picture_port.h",
    "windows_picture_port.cpp",
)

# ── Law A4 constants ─────────────────────────────────────────────────────────
HOT_PATH_FILES = (
    "src/core/hot_table.h",
    "src/core/pointer_worker.h",
    "src/core/pointer_worker.cpp",
    "src/core/mic_worker.h",
    "src/core/mic_worker.cpp",
    "src/core/session/hot_input_dispatcher.h",
    "src/core/session/hot_input_dispatcher.cpp",
    "src/core/session/outbound_audio_router.h",
    "src/core/session/outbound_audio_router.cpp",
    "src/net/receiver.cpp",
    "src/net/screen_sender.cpp",
    "src/net/cast_rtp_sender.h",
    "src/net/cast_rtp_sender.cpp",
    "src/net/screen_receiver.cpp",
    "src/adapters/screen/encode_pipeline_pool.h",
    "src/adapters/screen/encode_pipeline_pool.cpp",
    "src/platform/windows/screen/win_display_capture_hub.h",
    "src/platform/windows/screen/win_display_capture_hub.cpp",
    "src/platform/windows/screen/win_encode_pipeline.h",
    "src/platform/windows/screen/win_encode_pipeline.cpp",
)

HOT_LOCK_TOKEN_RE = re.compile(
    r"\b(?:std::(?:mutex|shared_mutex|recursive_mutex|timed_mutex|"
    r"condition_variable|condition_variable_any)|TrackedMutex)\b"
)

# ── Law A5 constants ─────────────────────────────────────────────────────────
CODE_LOC_CAP = 650
RATCHET_STALE_MARGIN = 20

# Shrink-only per-file code-LOC ceilings for existing files > CODE_LOC_CAP in
# src/{core,app,adapters,net}/ and web/js/{client,state,views}/.
# Any growth above the ceiling fails; any shrink > 20 LOC below the ceiling fails
# until the ceiling is tightened (self-cleaning ratchet).
FILE_LOC_RATCHET: dict[str, int] = {
    "src/core/cast/sctp_codec.cpp": 1176,
    "src/core/cast/webrtc_sdp.cpp": 657,
    "src/core/screen/bitstream_vui.cpp": 965,
    "src/core/screen/library_index.cpp": 1138,
    "src/core/screen/screen_domain.cpp": 844,
    "src/core/session/backend_feedback_router.cpp": 754,
    "src/core/session/hot_input_dispatcher.cpp": 732,
    "src/core/session_service.cpp": 696,
    "src/core/types.h": 1063,
    "src/app/picture_pipeline_supervisor.cpp": 872,
    "src/app/screen_service.cpp": 900,
    "src/app/screen_service_host.cpp": 1002,
    "src/net/screen_sender.cpp": 763,
}

# ── Law A7 constants ─────────────────────────────────────────────────────────
class OneHome(NamedTuple):
    """Something that was written by hand in several places, and wrong in some of them."""

    pattern: re.Pattern[str]
    instead: str
    # Each file that has it all the same, or "file: the line of code" where one line may, and what for.
    homes: dict[str, str]
    in_strings: bool = False  # whether it is looked for in the code's texts as well


# Whoever reads or replaces a file by hand, and why that is none of Satellite's own: what it has to
# find again at the next start, and must neither take for empty nor replace while it cannot be read.
OTHER_FILES = {
    "is where they are": (
        "src/core/file_util.h",
        "src/net/atomic_file.h",
        "src/net/atomic_file.cpp",
        "src/net/own_files.cpp",
    ),
    "reads what Satellite was installed with": (
        "src/adapters/controller_db_adapter.cpp: "
        "return satellite::readFileBytes(bundledDir_ / satellite::CONTROLLER_DB_MANIFEST,",
        "src/app/tray_screen.cpp",
        "src/net/routes_common.cpp",
    ),
    "has a file by its hash: whatever lies there is the same, or is fetched again": (
        "src/adapters/controller_db_adapter.cpp: "
        "if (!satellite::readFileBytes(pathOf(entry.first, entry.second), bytes)) return false;",
        "src/adapters/controller_db_adapter.cpp: "
        "std::filesystem::remove(cacheDir_ / satellite::pathFromUtf8(name), stays);",
        "src/app/runtime_host.cpp: return satellite::atomicWriteFilePath(path, bytes);",
        "src/net/sha256_util.h",
        "src/platform/linux/updater_adapter.cpp",
        "src/platform/windows/updater_adapter.cpp",
    ),
    "has the entry that starts Satellite at login, which it reads before it writes": (
        "src/platform/linux/autostart_entry.cpp",
        "src/platform/macos/config.mm",
    ),
    "has the logs and the dumps, which are written only": (
        "src/core/log_rotation.h",
        "src/platform/posix/file_log.cpp",
        "src/platform/windows/file_log.cpp",
        "src/platform/windows/app_lifecycle.cpp",
    ),
    "changes who may read a file, and nothing in it": ("src/platform/posix/config_posix.cpp",),
    "has a file for a game, or for a helper's answer, while the two run": (
        "src/platform/linux/gamepad_adapter.cpp",
        "src/platform/windows/hidmaestro_helper_client.cpp",
    ),
    "reads what the system or another program has written": (
        "src/core/screen/library_index.cpp",
        "src/net/cast_development.cpp",
        "src/net/local_iface.cpp",
        "src/platform/linux/screen/linux_apps.cpp",
        "src/platform/linux/screen/linux_display_topology.cpp: "
        'std::ifstream statusFile(entry.path() / "");',
        "src/platform/linux/screen/linux_display_topology.cpp: "
        'std::ifstream modesFile(entry.path() / "");',
        'src/platform/linux/screen/linux_display_topology.cpp: std::ifstream file("");',
        'src/platform/linux/screen/linux_display_topology.cpp: const int devNull = ::open("", O_RDWR);',
        "src/platform/linux/screen/portal_pipewire_capture.cpp",
        "src/platform/linux/screen/vaapi_encoder.cpp",
        "src/platform/windows/screen/win_apps_port.cpp",
    ),
    "opens a device": (
        "src/platform/linux/screen/linux_gamescope_host.cpp",
        "src/platform/linux/screen/wayland_image_copy_capture.cpp",
        "src/platform/windows/screen/satdisplay_control_device.cpp",
        "src/platform/windows/vigem.cpp",
    ),
}

ONE_HOME = (
    OneHome(
        re.compile(r"\bReg(?:Get|Query)Value\w*"),
        "registryString and registryDword read the registry",
        {"src/platform/windows/win_registry.h": "is where they are"},
    ),
    OneHome(
        # A call: with :: in front, or behind what no declaration has there.
        re.compile(
            r"(?:(?<!\w)::|(?:[=(;{},!?)]|(?<!:):|&&|\|\|)\s*|\b(?:return|else|do)\s+)write\s*\("
        ),
        "writeAll (net/write_all.h) writes a file to its end",
        {
            "src/net/write_all.h": "is where it is",
            "src/gamestream/gs_control_server.cpp: "
            "const ssize_t ignored = ::write(wfd, &byte, 1U);": "wakes a thread through a pipe",
            "src/net/datagram_receiver.cpp: do { n = ::write(wakePipeWrite_, &b, 1); } "
            "while (n < 0 && errno == EINTR);": "wakes a thread through a pipe",
            "src/platform/linux/linux_session_watcher.cpp: "
            "const ssize_t ignored = ::write(wakePipe_[1], &byte, 1);": "wakes a thread through a pipe",
            "src/platform/linux/main.cpp: do { n = ::write(g_netlinkWakePipe[1], &b, 1); } "
            "while (n < 0 && errno == EINTR);": "wakes a thread through a pipe",
            "src/platform/linux/screen/x11_capture.cpp: do { n = ::write(wakePipe[1], &b, 1); } "
            "while (n < 0 && errno == EINTR);": "wakes a thread through a pipe",
            "src/platform/linux/gamepad_adapter.cpp: do { n = ::write(wakeWrite, &b, 1); } "
            "while (n < 0 && errno == EINTR);": "wakes a thread through a pipe",
            "src/platform/linux/gamepad_adapter.cpp: return ::write(fd, events, bytes) "
            "== static_cast<ssize_t>(bytes);": "hands events to a device, which takes all or none",
            "src/platform/linux/linux_clipboard_bridge.cpp: const ssize_t n = "
            "::write(pipefd[1], utf8.data() + written, utf8.size() - written);": "gives up on a "
            "full pipe in time",
        },
    ),
    OneHome(
        re.compile(
            r"\b(?:readFile(?:Bytes|String)|atomicWriteFilePath|std::[io]?fstream|\w+WithContentsOf\w+"
            r"|(?:Create|Delete|Replace)File[AW]|MoveFileEx[AW]"
            r"|(?:filesystem|fs)::(?:rename|remove|remove_all|copy|copy_file|resize_file))\b"
            r"|(?<![\w.>:])(?:::|std::)?(?:openat|rename|unlink|unlinkat)\s*\(|(?<!\w)::open\s*\("
        ),
        "OwnFiles (net/own_files.h) reads and replaces a file of Satellite's own, and knows one that "
        "cannot be read from an empty one; any other is on OTHER_FILES",
        {home: what for what, homes in OTHER_FILES.items() for home in homes},
    ),
    OneHome(
        re.compile(r"\bconfigPath\s*\("),
        "net/config_io.h has the settings and their folder; "
        "of the text itself Windows makes another path",
        {
            "src/net/config_io.h": "declares it",
            "src/net/config_io.cpp": "is where a path is made of it",
            "src/platform/windows/config.cpp": "knows where Windows wants the settings",
            "src/platform/linux/config.cpp": "knows where Linux wants the settings",
            "src/platform/macos/config.mm": "knows where macOS wants the settings",
        },
    ),
    OneHome(
        re.compile(r"\bGetModuleFileName\w*"),
        "ownExePath (net/own_exe_path.h) is this program's path, however long",
        {"src/net/own_exe_path.h": "is where it is"},
    ),
    OneHome(
        re.compile(r"\bSHGet(?:Special)?Folder(?:Path|Location)\w*"),
        "SHGetKnownFolderPath names a folder of the person's, and a test answers it with one of its own",
        {},
    ),
    OneHome(
        re.compile(r"CurrentVersion\\\\Run\b"),
        "autoStartOwner, setAutoStart and repairAutoStart have the entry that starts Satellite",
        {"src/platform/windows/run_entry.cpp": "is where they are"},
        in_strings=True,
    ),
    OneHome(
        re.compile(
            r"\b(?:class|struct)\s+(?:RbspReader|RbspWriter|BitReader|BitWriter|FixedBitWriter)\b"
        ),
        "BitReader, FixedBitWriter and BitWriter (core/screen/bitstream_vui_internal.h) "
        "own H.264/HEVC RBSP bitstream parsing and writing",
        {"src/core/screen/bitstream_vui_internal.h": "is where they are"},
    ),
    OneHome(
        re.compile(
            r"\b(?:buildFilter\s*\(|(?:class|struct)\s+PolyphaseResampler\b|0\.35875\b|0\.42[fF]?\s*-)"
        ),
        "PolyphaseResampler (core/audio/polyphase_resampler.h) owns polyphase windowed-sinc audio resampling",
        {
            "src/core/audio/polyphase_resampler.h": "declares it",
            "src/core/audio/polyphase_resampler.cpp": "implements it",
        },
    ),
    OneHome(
        re.compile(r"\b(?:ShellExecute(?:Ex)?A|CreateProcess(?:AsUser)?A)\b"),
        "use the wide (*W) Win32 launch API with utf8ToWide so non-ASCII UTF-8 paths never depend "
        "on the ANSI code page",
        {},
    ),
    OneHome(
        re.compile(r"\.string\s*\(\s*\)"),
        "utf8FromPath (core/file_util.h) converts std::filesystem::path to UTF-8 without depending "
        "on the Windows ANSI code page",
        {
            "src/net/atomic_file.cpp: const std::string baseName = path.filename().string();":
            "POSIX-only branch where native path encoding is UTF-8",
            "src/platform/linux/main.cpp": "Linux native paths are UTF-8",
            "src/platform/linux/screen/linux_apps.cpp": "Linux native paths are UTF-8",
            "src/platform/linux/screen/linux_display_topology.cpp": "Linux native paths are UTF-8",
            "src/platform/linux/screen/portal_pipewire_capture.cpp": "Linux native paths are UTF-8",
            "src/platform/macos/main.mm": "macOS native paths are UTF-8",
            "src/platform/posix/file_log.cpp": "POSIX native paths are UTF-8",
        },
    ),
    OneHome(
        re.compile(
            r"\bvoid\s+wipeString\s*\("
            r"|\bstd::string\s+(?:activePin_|activeOtpPin_|activeOtpPassphrase_|qrSecret_|"
            r"sharedKeyHex|keyPem|currentPin|previousPin|qrSecret|expectedConfirmClientHex)\b"
            r"|\bstd::array\s*<\s*uint8_t\s*,\s*(?:16|32)\s*>\s+"
            r"(?:aesKey|serverSecret|serverChallenge|clientExpectedHash)\b"
        ),
        "SecretText / SecretBytes / SecretArray<N> (core/secret.h) hold PINs, OTPs, PEM private "
        "keys, and pairing keys so every exit path wipes them automatically",
        {},
    ),
    OneHome(
        re.compile(r"\.mutateLocked\s*\("),
        "ScreenService::change() is the sole door that may mutate ScreenDomain",
        {
            "src/app/screen_service.cpp: const DomainEffects effects = domain_.mutateLocked(make);":
            "sole ScreenDomain mutator door inside ScreenService::change()",
        },
    ),
    OneHome(
        re.compile(r"\bcapabilitiesMut\s*\("),
        "ScreenDomain typed mutators replace raw capabilitiesMut()",
        {},
    ),
    OneHome(
        re.compile(
            r"\b(?:supportChanged_|configChanged_|appsChanged_|castChanged_|"
            r"clientSessionModeRequested_)\.exchange\s*\("
        ),
        "ScreenService::takeRoundInputs() (app/screen_service_worker.cpp) is the sole snapshot "
        "point for inbound worker atomic flags",
        {"src/app/screen_service_worker.cpp": "takeRoundInputs() snapshots all inbound worker flags"},
    ),
)

# ── Law A8 constants ─────────────────────────────────────────────────────────
# What acts on the PC beyond the program that calls it. tests/hermetic_*.cpp refuses each of these
# that src/ has to a test, or answers it without the PC, and test_hermetic_refusals tries it.
# Not here: what ends with the program (a power request, a timer's resolution), and what
# hermetic_account.cpp takes away whole (the registry, the folders, a Linux desktop's session).
PC_CALLS = tuple(
    """
    SetDisplayConfig ChangeDisplaySettingsA ChangeDisplaySettingsW ChangeDisplaySettingsExA
    ChangeDisplaySettingsExW CM_Enable_DevNode CM_Disable_DevNode CM_Request_Device_EjectW
    CM_Get_Device_Interface_List_SizeW SwDeviceCreate DiInstallDriverW UI_DEV_CREATE
    SendInput keybd_event mouse_event SetCursorPos ClipCursor BlockInput InjectTouchInput
    CreateSyntheticPointerDevice RegisterHotKey CreateMutexA CreateMutexW
    OpenClipboard MessageBoxA MessageBoxW TrackPopupMenu Shell_NotifyIconA Shell_NotifyIconW
    ShellExecuteA ShellExecuteW ShellExecuteExA ShellExecuteExW
    CreateProcessA CreateProcessW CreateProcessAsUserW WinExec TerminateProcess
    OpenSCManagerA OpenSCManagerW WinHttpOpen InternetOpenA InternetOpenW URLDownloadToFileW
    SetSuspendState SetSystemPowerState ExitWindowsEx InitiateSystemShutdownExW LockWorkStation
    SystemParametersInfoA SystemParametersInfoW SetSystemTime SetLocalTime
    PostMessageA PostMessageW SendMessageA SendMessageW SendMessageTimeoutA SendMessageTimeoutW
    SendNotifyMessageA SendNotifyMessageW SetForegroundWindow ShowWindow ShowWindowAsync
    CGEventPost CGWarpMouseCursorPosition CGDisplaySetDisplayMode CGConfigureDisplayWithDisplayMode
    AudioHardwareCreateProcessTap IOPMSleepSystem
    """.split()
)
# Words that mean other things as well, so these count as calls only, and not as a member's name.
PC_CALLS_OF_ONE_WORD = tuple(
    """
    posix_spawn posix_spawnp execv execvp execvpe execve execl execlp execle system popen
    kill killpg
    """.split()
)
PC_CALL_RE = re.compile(
    rf"\b(?:{'|'.join(PC_CALLS)})\b|(?<![\w.>])(?:{'|'.join(PC_CALLS_OF_ONE_WORD)})(?=\s*\()"
)
# A class or a service the system has, whose name may be a part of a longer one.
PC_CLASSES = tuple(
    """
    MMDeviceEnumerator PolicyConfigClient DestinationList ToastNotificationManager
    GraphicsCaptureItem
    CGVirtualDisplay NSPasteboard NSStatusBar NSWorkspace SMAppService UNUserNotificationCenter
    """.split()
)

# ── Law A9 constants ─────────────────────────────────────────────────────────
SOURCE_EXTS = {".cpp", ".cc", ".c", ".mm", ".m"}
SOURCE_ROOTS = ("src", "tests", "tools")
# Where the build has the compiler look, besides the folder of the file that includes.
INCLUDE_ROOTS = (".", "src", "tests") + tuple(
    f"src/platform/{own}" for own in ("windows", "linux", "macos", "posix")
)
# A source that no target builds, or a header that nothing includes but a test, and why it stays.
UNBUILT_FILES: dict[str, str] = {}

# ── Law A10 constants ────────────────────────────────────────────────────────
TEST_BUILD = "SATELLITE_BUILD_TESTS"
# Where a test's build has other code than the product all the same, and what for.
OTHER_CODE_IN_TESTS = {
    "src/core/session_service_topology.cpp": "draws the same tokens in every run",
    "src/platform/macos/mac_hid_gamepad_adapter.cpp": "has pads without a device, which macOS "
    "makes for a signed Satellite only",
    "src/platform/windows/hidmaestro_helper_client.cpp": "counts the reads of a pipe, and starts a "
    "helper of the test's own",
}

# ── Tokenizers (comment/string/raw-string/digit-separator aware) ─────────────


def _is_hex_or_digit(ch: str) -> bool:
    return ("0" <= ch <= "9") or ("a" <= ch <= "f") or ("A" <= ch <= "F")


def strip_cpp(text: str, *, strip_strings: bool) -> str:
    """Strip C/C++ comments (and optionally string/char/raw-string bodies).

    Preserves newlines 1:1 so line numbers remain accurate. Properly handles
    C++14 numeric digit separators (`20'000'000ULL`, `0xFF'FF`) and raw string
    literals (`R"delim(...)delim"`).
    """
    out: list[str] = []
    n = len(text)
    i = 0
    while i < n:
        ch = text[i]

        # Line comment //
        if ch == "/" and i + 1 < n and text[i + 1] == "/":
            i += 2
            while i < n and text[i] != "\n":
                i += 1
            continue

        # Block comment /* ... */
        if ch == "/" and i + 1 < n and text[i + 1] == "*":
            i += 2
            while i < n:
                if text[i] == "*" and i + 1 < n and text[i + 1] == "/":
                    i += 2
                    break
                if text[i] == "\n":
                    out.append("\n")
                i += 1
            continue

        # Raw string literal: optional prefix (u8|u|U|L) + R"delim(...)delim"
        if ch == "R" and i + 1 < n and text[i + 1] == '"':
            # Verify R is not part of an identifier (except valid string prefixes).
            prev_ok = True
            if i > 0:
                prev = text[i - 1]
                if prev.isalnum() or prev == "_":
                    prev_ok = (
                        (prev in ("u", "U", "L") and (i == 1 or not (text[i - 2].isalnum() or text[i - 2] == "_")))
                        or (
                            i >= 2
                            and text[i - 2 : i] == "u8"
                            and (i == 2 or not (text[i - 3].isalnum() or text[i - 3] == "_"))
                        )
                    )
            if prev_ok:
                paren = text.find("(", i + 2)
                if paren != -1 and paren - (i + 2) <= 16:
                    delim = text[i + 2 : paren]
                    if all(c not in " ()\\\t\r\n" for c in delim):
                        end_seq = ")" + delim + '"'
                        end_pos = text.find(end_seq, paren + 1)
                        if end_pos != -1:
                            if strip_strings:
                                out.append('""')
                                out.append("\n" * text[i : end_pos + len(end_seq)].count("\n"))
                            else:
                                out.append(text[i : end_pos + len(end_seq)])
                            i = end_pos + len(end_seq)
                            continue

        # Normal double-quoted string literal
        if ch == '"':
            start = i
            i += 1
            while i < n:
                if text[i] == "\\" and i + 1 < n:
                    if text[i + 1] == "\n" and strip_strings:
                        out.append("\n")
                    i += 2
                    continue
                if text[i] == '"':
                    i += 1
                    break
                if text[i] == "\n":
                    if strip_strings:
                        out.append("\n")
                    i += 1
                    break
                i += 1
            if strip_strings:
                out.append('""')
            else:
                out.append(text[start:i])
            continue

        # Single-quoted char literal vs C++14 digit separator (e.g. 20'000'000)
        if ch == "'":
            if i > 0 and i + 1 < n and _is_hex_or_digit(text[i - 1]) and _is_hex_or_digit(text[i + 1]):
                out.append(ch)
                i += 1
                continue
            start = i
            i += 1
            while i < n:
                if text[i] == "\\" and i + 1 < n:
                    i += 2
                    continue
                if text[i] == "'":
                    i += 1
                    break
                if text[i] == "\n":
                    break
                i += 1
            if strip_strings:
                out.append("''")
            else:
                out.append(text[start:i])
            continue

        out.append(ch)
        i += 1

    return "".join(out)


def count_cpp_code_loc(text: str) -> int:
    """Count non-blank, non-comment lines in C/C++ source."""
    no_comments = strip_cpp(text, strip_strings=False)
    return sum(1 for line in no_comments.splitlines() if line.strip())


def strip_js_comments(text: str) -> str:
    """Strip JS // and /* */ comments while preserving strings, template literals, and newlines."""
    out: list[str] = []
    n = len(text)
    i = 0
    while i < n:
        ch = text[i]
        if ch == "/" and i + 1 < n and text[i + 1] == "/":
            i += 2
            while i < n and text[i] != "\n":
                i += 1
            continue
        if ch == "/" and i + 1 < n and text[i + 1] == "*":
            i += 2
            while i < n:
                if text[i] == "*" and i + 1 < n and text[i + 1] == "/":
                    i += 2
                    break
                if text[i] == "\n":
                    out.append("\n")
                i += 1
            continue
        if ch in ('"', "'", "`"):
            quote = ch
            out.append(ch)
            i += 1
            while i < n:
                c = text[i]
                out.append(c)
                if c == "\\" and i + 1 < n:
                    i += 1
                    out.append(text[i])
                    i += 1
                    continue
                i += 1
                if c == quote:
                    break
            continue
        out.append(ch)
        i += 1
    return "".join(out)


def count_js_code_loc(text: str) -> int:
    no_comments = strip_js_comments(text)
    return sum(1 for line in no_comments.splitlines() if line.strip())


def rel_posix(path: Path, root: Path) -> str:
    return path.relative_to(root).as_posix()


def iter_cpp_files(base: Path) -> list[Path]:
    if not base.exists():
        return []
    return sorted(p for p in base.rglob("*") if p.is_file() and p.suffix in CPP_EXTS)


INCLUDE_RE = re.compile(r'^\s*#\s*(?:include|import)\s*([<"])([^">]+)[">]', re.MULTILINE)


def extract_includes(text: str) -> list[tuple[int, str, str]]:
    """Return [(1-based line, '<' or '"', header)] after stripping comments."""
    cleaned = strip_cpp(text, strip_strings=False)
    results: list[tuple[int, str, str]] = []
    for idx, line in enumerate(cleaned.splitlines(), start=1):
        m = INCLUDE_RE.match(line)
        if m:
            results.append((idx, m.group(1), m.group(2)))
    return results


# ── Law Checks ───────────────────────────────────────────────────────────────


def check_law_a1(root: Path, errors: list[str]) -> None:
    """Law A1: Strict Layer Include DAG."""
    # 1. src/core/**
    for f in iter_cpp_files(root / "src/core"):
        rel = rel_posix(f, root)
        for lineno, delim, hdr in extract_includes(f.read_text(encoding="utf-8", errors="replace")):
            low = hdr.lower()
            if delim == "<":
                if hdr == "nlohmann/json.hpp":
                    if rel != "src/core/json.h":
                        errors.append(
                            f"[A1] {rel}:{lineno}: raw <nlohmann/json.hpp> only allowed in src/core/json.h"
                        )
                    continue
                if hdr not in STD_HEADERS:
                    errors.append(
                        f"[A1] {rel}:{lineno}: non-std angle include <{hdr}> forbidden in src/core/"
                    )
            else:
                # Quoted include must resolve inside src/core/
                if any(
                    bad in low
                    for bad in ("httplib", "platform/", "app/", "net/", "adapters/", "gamestream/", "windows.h", "sodium.h")
                ):
                    errors.append(f'[A1] {rel}:{lineno}: forbidden layer include "{hdr}" in src/core/')
                    continue
                target = hdr[len("core/") :] if hdr.startswith("core/") else hdr
                resolved = (root / "src/core" / target).is_file() or (f.parent / hdr).is_file()
                if not resolved:
                    errors.append(
                        f'[A1] {rel}:{lineno}: quoted include "{hdr}" does not resolve inside src/core/'
                    )
                # Zero JSON in screen_domain* or hot headers
                if ("json" in low) and (
                    rel.startswith("src/core/screen/screen_domain")
                    or rel in ("src/core/hot_table.h", "src/core/pointer_worker.h", "src/core/mic_worker.h")
                    or rel.startswith("src/core/session/hot_")
                    or rel.startswith("src/core/session/outbound_audio")
                ):
                    errors.append(
                        f'[A1] {rel}:{lineno}: JSON include "{hdr}" forbidden in ScreenDomain / hot header'
                    )

    # 2. src/app/**
    for f in iter_cpp_files(root / "src/app"):
        rel = rel_posix(f, root)
        is_root = rel in APP_COMPOSITION_ROOTS
        for lineno, delim, hdr in extract_includes(f.read_text(encoding="utf-8", errors="replace")):
            low = hdr.lower()
            if any(
                bad in low
                for bad in (
                    "platform/",
                    "httplib.h",
                    "sodium.h",
                    "nlohmann/",
                    "core/json.h",
                    "windows.h",
                    "winsock",
                    "ws2tcpip",
                    "iokit/",
                    "corefoundation/",
                )
            ):
                errors.append(f"[A1] {rel}:{lineno}: forbidden include {delim}{hdr} in src/app/")
                continue
            if delim == '"':
                if hdr.startswith(("core/", "app/")):
                    continue
                if is_root:
                    continue
                if hdr in APP_ALLOWED_EXTERNAL_QUOTED:
                    continue
                errors.append(
                    f'[A1] {rel}:{lineno}: non-composition src/app file cannot include "{hdr}"'
                )

    # 3. src/adapters/**
    for f in iter_cpp_files(root / "src/adapters"):
        rel = rel_posix(f, root)
        for lineno, delim, hdr in extract_includes(f.read_text(encoding="utf-8", errors="replace")):
            low = hdr.lower()
            if any(bad in low for bad in ("app/", "platform/", "httplib.h")):
                errors.append(f"[A1] {rel}:{lineno}: forbidden include {delim}{hdr} in src/adapters/")

    # 4. src/net/**
    for f in iter_cpp_files(root / "src/net"):
        rel = rel_posix(f, root)
        for lineno, delim, hdr in extract_includes(f.read_text(encoding="utf-8", errors="replace")):
            low = hdr.lower()
            if any(bad in low for bad in ("adapters/", "platform/")):
                errors.append(f"[A1] {rel}:{lineno}: forbidden include {delim}{hdr} in src/net/")
            elif hdr.startswith("app/") and hdr != "app/app_state.h":
                errors.append(
                    f'[A1] {rel}:{lineno}: src/net/ may only include "app/app_state.h" from app/, not "{hdr}"'
                )

    # 5. src/gamestream/**
    for f in iter_cpp_files(root / "src/gamestream"):
        rel = rel_posix(f, root)
        for lineno, delim, hdr in extract_includes(f.read_text(encoding="utf-8", errors="replace")):
            low = hdr.lower()
            if any(bad in low for bad in ("app/", "adapters/", "platform/", "nlohmann/")):
                errors.append(f"[A1] {rel}:{lineno}: forbidden include {delim}{hdr} in src/gamestream/")

    # 6. src/platform/<os>/**
    for os_name in ("windows", "linux", "macos"):
        other_os = tuple(f"platform/{o}/" for o in ("windows", "linux", "macos") if o != os_name)
        for f in iter_cpp_files(root / "src/platform" / os_name):
            rel = rel_posix(f, root)
            for lineno, _delim, hdr in extract_includes(f.read_text(encoding="utf-8", errors="replace")):
                low = hdr.lower()
                for o in other_os:
                    if o in low:
                        errors.append(f'[A1] {rel}:{lineno}: cross-OS include "{hdr}"')
                if hdr in ("app/app_state.h", "net/webserver.h") and rel not in PLATFORM_COMPOSITION_ROOTS:
                    errors.append(
                        f'[A1] {rel}:{lineno}: non-composition platform file cannot include "{hdr}"'
                    )


def check_law_a2(root: Path, errors: list[str]) -> None:
    """Law A2: Zero OS #ifdef leakage in core/, app/, net/routes_*, net/screen_*."""
    targets: list[Path] = []
    targets.extend(iter_cpp_files(root / "src/core"))
    targets.extend(iter_cpp_files(root / "src/app"))
    for f in iter_cpp_files(root / "src/net"):
        if f.name.startswith(("routes_", "screen_")):
            targets.append(f)

    for f in targets:
        rel = rel_posix(f, root)
        if rel in CORE_OS_IFDEF_ALLOWLIST:
            continue
        cleaned = strip_cpp(f.read_text(encoding="utf-8", errors="replace"), strip_strings=False)
        for m in OS_IFDEF_RE.finditer(cleaned):
            lineno = cleaned.count("\n", 0, m.start()) + 1
            errors.append(
                f"[A2] {rel}:{lineno}: OS-specific preprocessor guard forbidden outside src/platform/: {m.group(0).strip()}"
            )


def check_law_a3(root: Path, errors: list[str]) -> None:
    """Law A3: Zero friend supervisors, zero zombie resurrection, single Win capture/encode owner."""
    # 1. Zero friend class in screen_service.h
    ss_h = root / "src/app/screen_service.h"
    if ss_h.is_file():
        cleaned = strip_cpp(ss_h.read_text(encoding="utf-8", errors="replace"), strip_strings=True)
        for m in re.finditer(r"\bfriend\s+class\b", cleaned):
            lineno = cleaned.count("\n", 0, m.start()) + 1
            errors.append(f"[A3] src/app/screen_service.h:{lineno}: friend class forbidden")

    # 2. Zero zombie files on disk or in CMakeLists.txt
    for z in ZOMBIE_FILES:
        if (root / z).exists():
            errors.append(f"[A3] zombie file resurrected on disk: {z}")
    cmake = root / "CMakeLists.txt"
    if cmake.is_file():
        cmake_text = cmake.read_text(encoding="utf-8", errors="replace")
        for zb in ZOMBIE_BASENAMES:
            if zb in cmake_text:
                errors.append(f"[A3] zombie filename '{zb}' referenced in CMakeLists.txt")

    # 3. Single Windows capture / encode ownership
    capture_owner_allowed = {
        "src/platform/windows/screen/win_display_capture_hub.h",
        "src/platform/windows/screen/win_display_capture_hub.cpp",
        "src/platform/windows/screen/dxgi_capture.h",
        "src/platform/windows/screen/dxgi_capture.cpp",
        "src/platform/windows/screen/wgc_capture.h",
        "src/platform/windows/screen/wgc_capture.cpp",
        "src/platform/windows/screen/satdisplay_ring_reader.h",
        "src/platform/windows/screen/satdisplay_ring_reader.cpp",
        "src/platform/windows/screen/win_virtual_display_pool.h",
        "src/platform/windows/screen/win_virtual_display_pool.cpp",
    }
    converter_owner_allowed = {
        "src/platform/windows/screen/win_encode_pipeline.h",
        "src/platform/windows/screen/win_encode_pipeline.cpp",
        "src/platform/windows/screen/win_display_probe.h",
        "src/platform/windows/screen/win_display_probe.cpp",
        "src/platform/windows/screen/d3d11_convert.h",
        "src/platform/windows/screen/d3d11_convert.cpp",
    }
    cap_re = re.compile(r"\b(?:DxgiCapture|WgcCapture|satdisplay::RingReader)\b")
    conv_re = re.compile(r"\bD3D11Converter\b")

    for f in iter_cpp_files(root / "src"):
        rel = rel_posix(f, root)
        cleaned = strip_cpp(f.read_text(encoding="utf-8", errors="replace"), strip_strings=True)
        if rel not in capture_owner_allowed:
            m = cap_re.search(cleaned)
            if m:
                lineno = cleaned.count("\n", 0, m.start()) + 1
                errors.append(
                    f"[A3] {rel}:{lineno}: '{m.group(0)}' may only be owned by WinDisplayCaptureHub"
                )
        if rel not in converter_owner_allowed:
            m = conv_re.search(cleaned)
            if m:
                lineno = cleaned.count("\n", 0, m.start()) + 1
                errors.append(
                    f"[A3] {rel}:{lineno}: 'D3D11Converter' may only be owned by WinEncodePipeline / WinDisplayProbe"
                )


def check_law_a4(root: Path, errors: list[str]) -> None:
    """Law A4: Static hot-path mutex / condition_variable ban (0 debt)."""
    for rel in HOT_PATH_FILES:
        f = root / rel
        if not f.is_file():
            errors.append(f"[A4] expected hot-path file missing: {rel}")
            continue
        cleaned = strip_cpp(f.read_text(encoding="utf-8", errors="replace"), strip_strings=True)
        for m in HOT_LOCK_TOKEN_RE.finditer(cleaned):
            lineno = cleaned.count("\n", 0, m.start()) + 1
            errors.append(
                f"[A4] {rel}:{lineno}: forbidden lock/CV primitive '{m.group(0)}' in hot-path file"
            )


def check_law_a5(root: Path, errors: list[str]) -> None:
    """Law A5: File size cap (<= 650 code LOC) with self-cleaning shrink-only ratchet."""
    seen_ratcheted: set[str] = set()

    # Check C++ files under src/{core,app,adapters,net}/
    for layer in ("core", "app", "adapters", "net"):
        for f in iter_cpp_files(root / "src" / layer):
            rel = rel_posix(f, root)
            loc = count_cpp_code_loc(f.read_text(encoding="utf-8", errors="replace"))
            if rel in FILE_LOC_RATCHET:
                seen_ratcheted.add(rel)
                ceil = FILE_LOC_RATCHET[rel]
                if loc > ceil:
                    errors.append(
                        f"[A5] {rel}: {loc} code LOC exceeds shrink-only ratchet ceiling {ceil}"
                    )
                elif loc <= CODE_LOC_CAP:
                    errors.append(
                        f"[A5] {rel}: {loc} code LOC is now <= {CODE_LOC_CAP}; remove from FILE_LOC_RATCHET"
                    )
                elif loc + RATCHET_STALE_MARGIN < ceil:
                    errors.append(
                        f"[A5] {rel}: {loc} code LOC shrunk > {RATCHET_STALE_MARGIN} below ceiling {ceil}; tighten FILE_LOC_RATCHET"
                    )
            elif loc > CODE_LOC_CAP:
                errors.append(
                    f"[A5] {rel}: {loc} code LOC exceeds {CODE_LOC_CAP} cap (split file instead of growing ratchet)"
                )

    # Check JS modules under web/js/{client,state,views}/
    for sub in ("client", "state", "views"):
        js_dir = root / "web/js" / sub
        if not js_dir.exists():
            continue
        for f in sorted(js_dir.glob("*.js")):
            rel = rel_posix(f, root)
            loc = count_js_code_loc(f.read_text(encoding="utf-8", errors="replace"))
            if rel in FILE_LOC_RATCHET:
                seen_ratcheted.add(rel)
                ceil = FILE_LOC_RATCHET[rel]
                if loc > ceil:
                    errors.append(f"[A5] {rel}: {loc} code LOC exceeds ratchet ceiling {ceil}")
            elif loc > CODE_LOC_CAP:
                errors.append(f"[A5] {rel}: {loc} code LOC exceeds {CODE_LOC_CAP} cap")

    # Fail if any ratcheted file no longer exists
    for rel in sorted(FILE_LOC_RATCHET):
        if rel not in seen_ratcheted:
            errors.append(f"[A5] stale FILE_LOC_RATCHET entry (file missing or outside scope): {rel}")


def check_law_a7(root: Path, errors: list[str], rules: tuple[OneHome, ...] = ONE_HOME) -> None:
    """Law A7: what is easy to get wrong has one home, where it is right and tested."""
    in_use: set[tuple[str, str]] = set()
    for f in iter_cpp_files(root / "src"):
        rel = rel_posix(f, root)
        text = f.read_text(encoding="utf-8", errors="replace")
        code = {kept: strip_cpp(text, strip_strings=not kept) for kept in (False, True)}
        for rule in rules:
            cleaned = code[rule.in_strings]
            for m in rule.pattern.finditer(cleaned):
                lineno = cleaned.count("\n", 0, m.end()) + 1
                line = f"{rel}: {cleaned.splitlines()[lineno - 1].strip()}"
                home = rel if rel in rule.homes else line
                if home in rule.homes:
                    in_use.add((rule.instead, home))
                    continue
                errors.append(f"[A7] {rel}:{lineno}: '{m.group(0)}' by hand: {rule.instead}")
    for rule in rules:
        for rel in sorted(rule.homes):
            if (rule.instead, rel) not in in_use:
                errors.append(f"[A7] {rel}: has none any more: {rule.instead}; take it off ONE_HOME")


def pc_acts_in(text: str) -> set[str]:
    """The PC_CALLS and PC_CLASSES that code has. Its strings count: some are looked up by name."""
    cleaned = strip_cpp(text, strip_strings=False)
    return set(PC_CALL_RE.findall(cleaned)) | {name for name in PC_CLASSES if name in cleaned}


def check_law_a8(root: Path, errors: list[str]) -> None:
    """Law A8: a test program is kept from every call of src/ that acts on the whole PC."""
    guards = sorted((root / "tests").glob("hermetic_*.cpp"))
    guarded = pc_acts_in("\n".join(g.read_text(encoding="utf-8", errors="replace") for g in guards))
    for f in iter_cpp_files(root / "src"):
        for name in sorted(pc_acts_in(f.read_text(encoding="utf-8", errors="replace")) - guarded):
            errors.append(
                f"[A8] {rel_posix(f, root)}: {name} acts on the whole PC, and tests/hermetic_desktop.cpp "
                f"does not keep a test from it"
            )


def check_law_a9(root: Path, errors: list[str]) -> None:
    """Law A9: every source belongs to a target, and every header is included, src/'s by the product."""
    cmake = (root / "CMakeLists.txt").read_text(encoding="utf-8", errors="replace")
    cmake = re.sub(r"#[^\n]*", "", cmake)  # a comment builds nothing
    files = [
        f for base in SOURCE_ROOTS for f in sorted((root / base).rglob("*")) if f.is_file()
    ]
    known = {rel_posix(f, root) for f in files}
    code = [f for f in files if f.suffix in SOURCE_EXTS or f.suffix in CPP_EXTS]
    included = set()
    for f in code + iter_cpp_files(root / "drivers"):
        by_a_test = rel_posix(f, root).startswith("tests/")
        for _, _, hdr in extract_includes(f.read_text(encoding="utf-8", errors="replace")):
            tried = {f"{base}/{hdr}" for base in (rel_posix(f.parent, root), *INCLUDE_ROOTS)}
            found = known & {posixpath.normpath(path) for path in tried}
            included |= {path for path in found if not (by_a_test and path.startswith("src/"))}
    unbuilt = set()
    for f in files:
        rel = rel_posix(f, root)
        if f.suffix in SOURCE_EXTS:
            # Some tests are named in a loop, and their path has a variable: tests/${lane_test}.cpp.
            in_loop = rel.startswith("tests/") and re.search(
                rf"(?<![\w./-]){re.escape(f.stem)}(?![\w./-])", cmake
            )
            if rel not in cmake and not in_loop:
                unbuilt.add(rel)
        elif f.suffix in {".h", ".hpp"} and rel not in included:
            unbuilt.add(rel)
    for rel in sorted(unbuilt - UNBUILT_FILES.keys()):
        what = "no target builds it" if Path(rel).suffix in SOURCE_EXTS else "nothing uses it"
        errors.append(f"[A9] {rel}: {what}. Put it to use, or delete it")
    for rel in sorted(UNBUILT_FILES.keys() - unbuilt):
        errors.append(f"[A9] {rel}: is built, or gone; take it off UNBUILT_FILES")


def left_out_of_tests(text: str) -> list[int]:
    """The lines where code begins that the product has and a test's build does not."""
    lines: list[int] = []
    of_tests: list[bool] = []  # for each condition that is open
    for lineno, line in enumerate(strip_cpp(text, strip_strings=True).splitlines(), 1):
        m = re.match(r"\s*#\s*(if|ifdef|ifndef|elif|else|endif)\b(.*)", line)
        if m is None:
            continue
        word, condition = m.groups()
        if word in ("if", "ifdef", "ifndef"):
            of_tests.append(TEST_BUILD in condition)
            is_not = word == "ifndef" or re.search(rf"!\s*defined\W+{TEST_BUILD}\b", condition)
            if of_tests[-1] and is_not:
                lines.append(lineno)
        elif word == "endif":
            of_tests.pop()
        elif of_tests[-1]:
            lines.append(lineno)
    return lines


def check_law_a10(root: Path, errors: list[str]) -> None:
    """Law A10: a test's build has the code of the product, and more; never other code."""
    others = set()
    for f in iter_cpp_files(root / "src"):
        rel = rel_posix(f, root)
        for lineno in left_out_of_tests(f.read_text(encoding="utf-8", errors="replace")):
            if rel in OTHER_CODE_IN_TESTS:
                others.add(rel)
                continue
            errors.append(
                f"[A10] {rel}:{lineno}: no test sees this code. Stand in for what it calls "
                f"(tests/hermetic.h), or take it as a parameter"
            )
    for rel in sorted(OTHER_CODE_IN_TESTS.keys() - others):
        errors.append(f"[A10] {rel}: has no such code any more; take it off OTHER_CODE_IN_TESTS")


def check_law_a11(root: Path, errors: list[str]) -> None:
    """Law A11: docs/ARCHITECTURE.md has every suite in its list by area."""
    doc = (root / "docs/ARCHITECTURE.md").read_text(encoding="utf-8", errors="replace")
    section = doc.partition("### Suites by area")[2].partition("\n#")[0]
    rows = [line for line in section.splitlines() if line.startswith("|")]
    listed = re.findall(r"`(\w+)`", "\n".join(rows))
    there = {
        f.stem.removeprefix("test_")
        for f in (root / "tests").glob("test_*")
        if f.suffix in SOURCE_EXTS
    }
    for name in sorted(there - set(listed)):
        errors.append(f"[A11] docs/ARCHITECTURE.md: '{name}' is not in \"Suites by area\"")
    for name in sorted(set(listed) - there):
        errors.append(f"[A11] docs/ARCHITECTURE.md: there is no suite '{name}' any more")
    for name in sorted({name for name in listed if listed.count(name) > 1}):
        errors.append(f"[A11] docs/ARCHITECTURE.md: '{name}' has two places in the list")


JS_IMPORT_RE = re.compile(
    r"""(?:^|[;\n])\s*(?:import|export)\s+(?:[^'"]*?\s+from\s+)?['"](\.[^'"]+)['"]""",
    re.MULTILINE,
)


def find_js_import_cycles(graph: dict[str, list[str]]) -> list[list[str]]:
    """Return sorted list of directed cycles in an ES module import graph."""
    state: dict[str, int] = {}  # 0=unvisited, 1=visiting, 2=done
    stack: list[str] = []
    cycles: list[list[str]] = []

    def dfs(node: str) -> None:
        state[node] = 1
        stack.append(node)
        for nxt in graph.get(node, ()):
            st = state.get(nxt, 0)
            if st == 1:
                idx = stack.index(nxt)
                cycles.append(stack[idx:] + [nxt])
            elif st == 0 and nxt in graph:
                dfs(nxt)
        stack.pop()
        state[node] = 2

    for node in sorted(graph):
        if state.get(node, 0) == 0:
            dfs(node)
    return cycles


def check_law_a6(root: Path, errors: list[str]) -> None:
    """Law A6: Web ES-module & CSP hygiene (zero debt)."""
    index_html = root / "web/index.html"
    if index_html.is_file():
        html = index_html.read_text(encoding="utf-8")
        if re.search(r"\bstyle\s*=", html):
            errors.append("[A6] web/index.html: inline style= attribute forbidden under strict CSP")
        if "data-i18n-html" in html:
            errors.append("[A6] web/index.html: data-i18n-html forbidden")

    js_files = sorted((root / "web").rglob("*.js")) if (root / "web").exists() else []
    import_graph: dict[str, list[str]] = {}
    window_assign_re = re.compile(r"\bwindow\.[A-Za-z_$][A-Za-z0-9_$]*\s*=")
    raw_fetch_re = re.compile(r"(?<![.\w])fetch\s*\(")

    for f in js_files:
        rel = rel_posix(f, root)
        raw = f.read_text(encoding="utf-8")
        no_comments = strip_js_comments(raw)

        # 1. No inline style=" in JS strings
        if re.search(r"""style\s*=\s*["']""", no_comments):
            errors.append(f"[A6] {rel}: inline style= attribute string forbidden under strict CSP")

        # 2. Zero innerHTML in donate_view.js
        if rel == "web/js/views/donate_view.js" and re.search(r"\binnerHTML\b", no_comments):
            errors.append(f"[A6] {rel}: innerHTML forbidden in donate_view.js")

        # 3. Zero window.<prop> = global pollution outside theme-init.js
        if rel != "web/theme-init.js":
            for m in window_assign_re.finditer(no_comments):
                lineno = no_comments.count("\n", 0, m.start()) + 1
                errors.append(f"[A6] {rel}:{lineno}: global window assignment forbidden: {m.group(0)}")

        # 4. Zero raw fetch() outside web/js/client/{http,i18n}.js (ERR-R4-W03)
        if rel not in ("web/js/client/http.js", "web/js/client/i18n.js"):
            for m in raw_fetch_re.finditer(no_comments):
                lineno = no_comments.count("\n", 0, m.start()) + 1
                errors.append(
                    f"[A6] {rel}:{lineno}: raw fetch() forbidden outside web/js/client/{{http,i18n}}.js"
                )

        # 5. Collect ES module static import edges
        edges: list[str] = []
        for m in JS_IMPORT_RE.finditer(no_comments):
            target = (f.parent / m.group(1)).resolve()
            if target.is_file():
                edges.append(rel_posix(target, root))
        import_graph[rel] = edges

    for cycle in find_js_import_cycles(import_graph):
        errors.append(f"[A6] circular JS ES-module import detected: {' -> '.join(cycle)}")


# ── Law A12 constants ────────────────────────────────────────────────────────
# Persisted files and storage artefacts that PRIVACY.md must document (X-18).
PRIVACY_PERSISTED_FILES = (
    "config.json",
    "config.json.bak",
    "server-cert.pem",
    "server-key.pem",
    "machine-id",
    "gamestream-server-cert.pem",
    "gamestream-server-key.pem",
    "gamestream_paired.json",
    "controllerdb-*.json",
    "display_topology_journal.json",
    "audio_state_journal.json",
)
CONFIG_JSON_ANCHOR_RE = re.compile(r"\bserializeConfigObj\s*\(")
CONFIG_JSON_KEY_RE = re.compile(r'\b[A-Za-z_][A-Za-z0-9_]*\["([A-Za-z0-9_]+)"\]\s*=')
GS_TRUST_ANCHOR_RE = re.compile(r"\btextOf\s*\(\s*const\s+std::vector\s*<\s*PairedClient\s*>")
GS_JSON_KEY_RE = re.compile(r'\{\s*"([A-Za-z0-9_]+)"\s*,')


def _extract_brace_body(src: str, anchor_re: re.Pattern[str]) -> str | None:
    """Return the brace-delimited body following the first match of anchor_re."""
    m = anchor_re.search(src)
    if not m:
        return None
    open_idx = src.find("{", m.end())
    if open_idx == -1:
        return None
    depth = 0
    in_str = False
    quote = ""
    i = open_idx
    n = len(src)
    while i < n:
        ch = src[i]
        if in_str:
            if ch == "\\" and i + 1 < n:
                i += 2
                continue
            if ch == quote:
                in_str = False
        else:
            if ch in ('"', "'"):
                in_str = True
                quote = ch
            elif ch == "{":
                depth += 1
            elif ch == "}":
                depth -= 1
                if depth == 0:
                    return src[open_idx : i + 1]
        i += 1
    return None


def check_law_a12(repo_root: Path, errors: list[str]) -> None:
    """Law A12: PRIVACY.md documents every serialized config/trust key and persisted file."""
    privacy_path = repo_root / "PRIVACY.md"
    config_json_path = repo_root / "src/core/config_json.h"
    gs_trust_path = repo_root / "src/gamestream/gs_trust_store.cpp"

    if not privacy_path.is_file():
        errors.append("[A12] PRIVACY.md is missing")
        return
    privacy = privacy_path.read_text(encoding="utf-8", errors="replace")

    if not config_json_path.is_file():
        errors.append("[A12] src/core/config_json.h is missing")
    else:
        config_src = strip_cpp(
            config_json_path.read_text(encoding="utf-8", errors="replace"), strip_strings=False
        )
        body = _extract_brace_body(config_src, CONFIG_JSON_ANCHOR_RE)
        keys = sorted(set(CONFIG_JSON_KEY_RE.findall(body))) if body is not None else []
        if not keys:
            errors.append(
                "[A12] src/core/config_json.h: could not extract serialized keys from "
                "serializeConfigObj()"
            )
        for key in keys:
            if f"`{key}`" not in privacy:
                errors.append(
                    f"[A12] PRIVACY.md: persisted config.json key `{key}` from "
                    f"src/core/config_json.h is not documented"
                )

    if not gs_trust_path.is_file():
        errors.append("[A12] src/gamestream/gs_trust_store.cpp is missing")
    else:
        gs_src = strip_cpp(
            gs_trust_path.read_text(encoding="utf-8", errors="replace"), strip_strings=False
        )
        gs_body = _extract_brace_body(gs_src, GS_TRUST_ANCHOR_RE)
        gs_keys = sorted(set(GS_JSON_KEY_RE.findall(gs_body))) if gs_body is not None else []
        if not gs_keys:
            errors.append(
                "[A12] src/gamestream/gs_trust_store.cpp: could not extract serialized keys "
                "from textOf()"
            )
        for key in gs_keys:
            if f"`{key}`" not in privacy:
                errors.append(
                    f"[A12] PRIVACY.md: persisted gamestream_paired.json key `{key}` from "
                    f"src/gamestream/gs_trust_store.cpp is not documented"
                )

    for fname in PRIVACY_PERSISTED_FILES:
        if f"`{fname}`" not in privacy:
            errors.append(f"[A12] PRIVACY.md: persisted file `{fname}` is not documented")


# ── Self-Test Suite ──────────────────────────────────────────────────────────


def run_self_test() -> int:
    # 1. C++14 digit separator must NOT be treated as an opening char literal!
    sample = "uint64_t x = 20'000'000ULL; // std::mutex in comment\nstd::mutex bad;\n"
    stripped = strip_cpp(sample, strip_strings=True)
    assert "std::mutex" in stripped, f"digit separator broke tokenizer: {stripped!r}"
    assert "in comment" not in stripped

    # 2. Raw string literal containing quotes and comments must be stripped cleanly.
    raw_sample = 'const char* s = R"xyz(std::mutex "/* fake */" \' )xyz";\nint ok = 1;\n'
    stripped_raw = strip_cpp(raw_sample, strip_strings=True)
    assert "std::mutex" not in stripped_raw, f"raw string not stripped: {stripped_raw!r}"
    assert "int ok = 1;" in stripped_raw

    # 3. Normal string & char literals stripped while keeping newlines.
    str_sample = 'const char* a = "std::mutex";\nchar c = \'"\';\nstd::mutex real_bad;\n'
    stripped_str = strip_cpp(str_sample, strip_strings=True)
    assert stripped_str.count("\n") == str_sample.count("\n")
    assert "real_bad" in stripped_str
    assert HOT_LOCK_TOKEN_RE.search(stripped_str) is not None

    # 4. Code LOC counter ignores blank & comment-only lines, counts code lines.
    loc_sample = "// header\n/* multi\nline */\n\nint a = 1; // trailing\nint b = 2;\n"
    assert count_cpp_code_loc(loc_sample) == 2

    # 5. JS comment stripper keeps URLs inside strings intact.
    js_sample = '// comment\nconst url = "https://example.com"; /* block */\n'
    assert "https://example.com" in strip_js_comments(js_sample)
    assert "comment" not in strip_js_comments(js_sample)

    # 6. JS cycle detector finds cycles and accepts DAGs.
    assert find_js_import_cycles({"a.js": ["b.js"], "b.js": ["c.js"], "c.js": []}) == []
    cycles = find_js_import_cycles({"a.js": ["b.js"], "b.js": ["a.js"]})
    assert len(cycles) == 1 and cycles[0] == ["a.js", "b.js", "a.js"]

    # 7. What acts on the PC is seen as a call, as an address and by its name in quotes; a comment,
    # a member of that name and a longer name are not it.
    acts = pc_acts_in(
        'notify = Shell_NotifyIconW; find(module, "SetSuspendState"); ::kill(pid, 9); // MessageBoxW(0)\n'
        'child.kill(); overkill(1); kill = "system"; CoCreateInstance(kPolicyConfigClientClsid, 0);\n'
    )
    assert acts == {"Shell_NotifyIconW", "SetSuspendState", "kill", "PolicyConfigClient"}, acts

    # 8. Law A10: what a test's build adds is no concern, what it leaves out is.
    assert left_out_of_tests(
        "#ifdef SATELLITE_BUILD_TESTS\nvoid probe();\n#endif\n#ifdef _WIN32\n#else\n#endif\n"
    ) == []
    assert left_out_of_tests(
        "#ifdef SATELLITE_BUILD_TESTS\n#ifdef _WIN32\n#else\n#endif\n#else\nsuspend();\n#endif\n"
        "#ifndef SATELLITE_BUILD_TESTS\n#endif\n#if !defined(SATELLITE_BUILD_TESTS)\n#endif\n"
    ) == [5, 8, 10]

    # 9. A repository in small: laws A7 to A9 and A11 name what is done by hand, what is unguarded,
    # what nothing builds and what nobody can find.
    with tempfile.TemporaryDirectory() as temporary:
        root = Path(temporary)

        def write(rel: str, text: str) -> None:
            (root / rel).parent.mkdir(parents=True, exist_ok=True)
            (root / rel).write_text(text, encoding="utf-8")

        def broken(law) -> list[str]:
            errors: list[str] = []
            law(root, errors)
            return errors

        write("CMakeLists.txt", "add(src/a.cpp) # src/old.cpp\nforeach(t IN ITEMS test_a)\n")
        write("src/a.cpp", '#include "a.h"\nvoid f() { PostMessageW(0, 0, 0, 0); }\n')
        write("src/a.h", "// no Hand made here\n\nvoid g() { HandMade(); }\n")
        by_hand = re.compile(r"\bHand\w+")
        for homes, wanted in (
            ({"src/a.h": ""}, []),
            ({}, ["[A7] src/a.h:3: 'HandMade' by hand: use the helper"]),
            (
                {"src/a.h": "", "src/a.cpp": ""},
                ["[A7] src/a.cpp: has none any more: use the helper; take it off ONE_HOME"],
            ),
            ({"src/a.h: void g() { HandMade(); }": ""}, []),
            (
                {"src/a.h: void h() { HandMade(); }": ""},
                [
                    "[A7] src/a.h:3: 'HandMade' by hand: use the helper",
                    "[A7] src/a.h: void h() { HandMade(); }: has none any more: use the helper; "
                    "take it off ONE_HOME",
                ],
            ),
        ):
            errors: list[str] = []
            check_law_a7(root, errors, (OneHome(by_hand, "use the helper", homes),))
            assert errors == wanted, errors
        # Calls of the system's write(), and what only has its name.
        calls = (
            "::write(fd, b, n);", "n = write(fd, b, n);", "if (write(fd, b, n) < 0)",
            "return write(1, b, n);", "{ write(fd, b, n); }", "ok && write(fd, b, n)",
            "bad || write(fd, b, n)", "(void)write(fd, b, n);", "if (ok) write(fd, b, n);",
            "else write(fd, b, n);", "ok ? write(a, b, n) : 0", "case 1: write(fd, b, n);",
        )
        others = (
            "bool write(View batch) override;", "Log::write(line);", "out.write(b, n);",
            "Write write(a, b);", "std::optional<int> write(int fd);", "overwrite(fd);",
        )
        assert [c for c in calls if not ONE_HOME[1].pattern.search(c)] == []
        assert [o for o in others if ONE_HOME[1].pattern.search(o)] == []
        # Files that are read or replaced by hand, and what is no file or has no hand in it.
        by_hand = (
            "readFileBytes(path, out)", "satellite::atomicWriteFilePath(p, b)", "std::ifstream in(p);",
            "std::filesystem::remove(p, e);", "fs::rename(a, b, e);", "::open(p, O_RDONLY)",
            "unlink(p)", "CreateFileW(p, 0)", "[NSData dataWithContentsOfFile:p]",
        )
        others = (
            "#include <fstream>", "files.save(contents)", "fs::exists(p, e)", "socket.open(port)",
            "ControlDevice::open()", "line.erase(std::remove(b, e, c), e)", "trayicon::remove()",
        )
        assert [c for c in by_hand if not ONE_HOME[2].pattern.search(c)] == []
        assert [o for o in others if ONE_HOME[2].pattern.search(o)] == []
        # Duplicate RBSP bitstream readers/writers outside bitstream_vui_internal.h are caught.
        assert ONE_HOME[-8].pattern.search("class RbspWriter {") is not None
        assert ONE_HOME[-8].pattern.search("struct BitReader {") is not None
        assert ONE_HOME[-8].pattern.search("FixedBitWriter w;") is None
        # Duplicate polyphase/Blackman resamplers outside polyphase_resampler.{h,cpp} are caught.
        assert ONE_HOME[-7].pattern.search("void buildFilter() {") is not None
        assert ONE_HOME[-7].pattern.search("0.42f - 0.5f * std::cos(x)") is not None
        assert ONE_HOME[-7].pattern.search("0.35875 - 0.48829 * std::cos(t)") is not None
        assert ONE_HOME[-7].pattern.search("PolyphaseResampler resampler_;") is None
        # Narrow ANSI Windows launch APIs and raw path .string() conversions are caught.
        assert ONE_HOME[-6].pattern.search("ShellExecuteExA(&sei)") is not None
        assert ONE_HOME[-6].pattern.search("CreateProcessA(a, b)") is not None
        assert ONE_HOME[-6].pattern.search("ShellExecuteExW(&sei)") is None
        assert ONE_HOME[-5].pattern.search("entry.path().filename().string()") is not None
        assert ONE_HOME[-5].pattern.search("utf8FromPath(entry.path().filename())") is None
        # Raw std::string / std::array secret declarations and hand-rolled wipeString are caught.
        assert ONE_HOME[-4].pattern.search("std::string activePin_;") is not None
        assert ONE_HOME[-4].pattern.search("std::string keyPem;") is not None
        assert ONE_HOME[-4].pattern.search("std::string sharedKeyHex;") is not None
        assert ONE_HOME[-4].pattern.search("std::array<uint8_t, 16> aesKey;") is not None
        assert ONE_HOME[-4].pattern.search("void wipeString(std::string& s)") is not None
        assert ONE_HOME[-4].pattern.search("SecretText activePin_;") is None
        assert ONE_HOME[-4].pattern.search("SecretArray<16> aesKey;") is None
        # ScreenDomain sole-mutator and single-snapshot worker invariants (SAT-11).
        assert ONE_HOME[-3].pattern.search("domain_.mutateLocked(fn)") is not None
        assert ONE_HOME[-3].pattern.search("domain_.read()") is None
        assert ONE_HOME[-2].pattern.search("domain_.capabilitiesMut().hostSoundAvailable = true;") is not None
        assert ONE_HOME[-2].pattern.search("dom.setHostSoundAvailable(true);") is None
        assert ONE_HOME[-1].pattern.search("supportChanged_.exchange(false)") is not None
        assert ONE_HOME[-1].pattern.search("castChanged_.exchange(false)") is not None
        assert ONE_HOME[-1].pattern.search("supportChanged_.store(true)") is None
        write("tests/test_a.cpp", "")
        write("tests/hermetic_desktop.cpp", "")
        assert [e for e in broken(check_law_a8) if "PostMessageW" in e], "A8 missed a call"
        write("tests/hermetic_desktop.cpp", 'take("PostMessageW");\n')
        assert broken(check_law_a8) == []
        assert broken(check_law_a9) == [
            "[A9] tests/hermetic_desktop.cpp: no target builds it. Put it to use, or delete it"
        ]
        write("CMakeLists.txt", "add(src/a.cpp tests/hermetic_desktop.cpp)\nforeach(test_a)\n")
        assert broken(check_law_a9) == []
        write("src/old.cpp", "")
        write("src/tested.h", "")
        write("tests/test_a.cpp", '#include "tested.h"\n')
        write("tools/unused.h", "")
        assert [e.split(":")[0] for e in broken(check_law_a9)] == [
            "[A9] src/old.cpp",
            "[A9] src/tested.h",
            "[A9] tools/unused.h",
        ]
        write("docs/ARCHITECTURE.md", "### Suites by area\n| Area | `gone`, `gone` |\n### Next\n| `a` |\n")
        assert [e.partition(": ")[2] for e in broken(check_law_a11)] == [
            "'a' is not in \"Suites by area\"",
            "there is no suite 'gone' any more",
            "'gone' has two places in the list",
        ]
        write("docs/ARCHITECTURE.md", "### Suites by area\n| Area | `a` |\n")
        assert broken(check_law_a11) == []
        # Law A12 fail-closed self-tests: missing files, missing anchors,
        # unbackticked file names, arbitrary object variable names, and
        # gamestream_paired.json keys.
        a12_missing = broken(check_law_a12)
        assert any("PRIVACY.md is missing" in e for e in a12_missing), (
            f"A12 failed open on missing PRIVACY.md: {a12_missing}"
        )
        write("PRIVACY.md", "prose_config.json_prose\n")
        a12_missing_src = broken(check_law_a12)
        assert any("config_json.h is missing" in e for e in a12_missing_src), (
            f"A12 failed open on missing config_json.h: {a12_missing_src}"
        )
        assert any("gs_trust_store.cpp is missing" in e for e in a12_missing_src), (
            f"A12 failed open on missing gs_trust_store.cpp: {a12_missing_src}"
        )
        assert any("`config.json`" in e for e in a12_missing_src), (
            f"A12 accepted unbackticked filename in prose: {a12_missing_src}"
        )
        write("src/core/config_json.h", "inline int renamedHelper() { return 0; }\n")
        write("src/gamestream/gs_trust_store.cpp", "static int unrelated() { return 0; }\n")
        a12_anchor = broken(check_law_a12)
        assert any("serializeConfigObj()" in e for e in a12_anchor), (
            f"A12 failed open on missing serializeConfigObj anchor: {a12_anchor}"
        )
        assert any("textOf()" in e for e in a12_anchor), (
            f"A12 failed open on missing textOf anchor: {a12_anchor}"
        )
        write(
            "src/core/config_json.h",
            'inline JsonOut serializeConfigObj(const Config& cfg) {\n'
            '    j["udpPort"] = cfg.udpPort;\n'
            '    nested["sneakyKey"] = d.sharedKeyHex;\n'
            '}\n',
        )
        write(
            "src/gamestream/gs_trust_store.cpp",
            'std::string textOf(const std::vector<PairedClient>& clients) {\n'
            '    entries.push_back(JsonOut{{"pairedAtUnixSec", c.pairedAtUnixSec}, '
            '{"isPrimary", c.isPrimary}});\n'
            '    return jsonDumpPretty(JsonOut{{"clients", std::move(entries)}});\n'
            '}\n',
        )
        write("PRIVACY.md", "Only `udpPort` and `config.json`.\n")
        a12_errs = broken(check_law_a12)
        assert any("`sneakyKey`" in e for e in a12_errs), f"A12 missed non-j/o key: {a12_errs}"
        assert any("`pairedAtUnixSec`" in e for e in a12_errs), f"A12 missed gs key: {a12_errs}"
        assert any("`isPrimary`" in e for e in a12_errs), f"A12 missed gs key: {a12_errs}"
        assert any("`server-key.pem`" in e for e in a12_errs), f"A12 missed file: {a12_errs}"
        write(
            "PRIVACY.md",
            "`udpPort` `sneakyKey` `pairedAtUnixSec` `isPrimary` `clients` "
            + " ".join(f"`{f}`" for f in PRIVACY_PERSISTED_FILES)
            + "\n",
        )
        assert broken(check_law_a12) == []

    print("check_architecture_laws.py --self-test: OK (10/10 assertions passed)")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description="Verify Satellite Architecture Laws (A1-A12).")
    parser.add_argument("--self-test", action="store_true", help="Run tokenizer & detector self-tests.")
    args = parser.parse_args()

    if args.self_test:
        return run_self_test()

    errors: list[str] = []
    check_law_a1(REPO_ROOT, errors)
    check_law_a2(REPO_ROOT, errors)
    check_law_a3(REPO_ROOT, errors)
    check_law_a4(REPO_ROOT, errors)
    check_law_a5(REPO_ROOT, errors)
    check_law_a6(REPO_ROOT, errors)
    check_law_a7(REPO_ROOT, errors)
    check_law_a8(REPO_ROOT, errors)
    check_law_a9(REPO_ROOT, errors)
    check_law_a10(REPO_ROOT, errors)
    check_law_a11(REPO_ROOT, errors)
    check_law_a12(REPO_ROOT, errors)

    if errors:
        print(f"architecture laws: FAILED ({len(errors)} violation(s)):", file=sys.stderr)
        for err in errors:
            print(f"  {err}", file=sys.stderr)
        return 1

    print(
        f"architecture laws: OK (A1 DAG, A2 OS #ifdef, A3 0-friend/0-zombie/single-Win-owner, "
        f"A4 0 hot-path locks [{len(HOT_PATH_FILES)} files], A5 shrink-only LOC ratchet "
        f"[{len(FILE_LOC_RATCHET)} entries <= {CODE_LOC_CAP} cap], A6 web ESM/CSP hygiene, "
        f"A7 one home for {len(ONE_HOME)} things, A8 0 acts on the PC open to a test, "
        f"A9 0 unbuilt files [{len(UNBUILT_FILES)} exempt], "
        f"A10 0 lines left out of tests [{len(OTHER_CODE_IN_TESTS)} files exempt], "
        f"A11 every suite listed, A12 PRIVACY.md parity)"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

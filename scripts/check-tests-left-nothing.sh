#!/usr/bin/env bash
# SPDX-License-Identifier: LGPL-3.0-or-later
#
# Fails when a test run left something in the account it ran in. For CI, straight after the tests
# and in the same shell: a fresh runner holds nothing of Satellite's, so what is in these places
# then was put there by a test, whatever way it took. tests/hermetic.h is what keeps the tests out
# of them. On a developer's machine they hold a real Satellite's.
#
#   scripts/check-tests-left-nothing.sh
set -euo pipefail

left=()
place() { if [ -e "$1" ] || [ -L "$1" ]; then left+=("$1"); fi; }
entry() { if reg.exe query "$@" >/dev/null 2>&1; then left+=("$*"); fi; }

case "$(uname -s)" in
MINGW* | MSYS* | CYGWIN*)
    # The shell would make a path of reg.exe's /v.
    export MSYS2_ARG_CONV_EXCL='*'
    entry 'HKCU\Software\TinkerNorth'
    entry 'HKCU\Software\Classes\satellite-pair'
    entry 'HKCU\Software\Microsoft\Windows\CurrentVersion\Run' /v Satellite
    place "$(cygpath -u "${APPDATA}")/satellite"
    place "$(cygpath -u "${LOCALAPPDATA}")/TinkerNorth"
    ;;
Darwin)
    place "${HOME}/Library/Application Support/satellite"
    place "${HOME}/Library/Logs/Satellite"
    place "${HOME}/Library/LaunchAgents/com.tinkernorth.satellite.plist"
    ;;
*)
    place "${XDG_CONFIG_HOME:-${HOME}/.config}/satellite"
    place "${XDG_CONFIG_HOME:-${HOME}/.config}/autostart/satellite.desktop"
    place "${XDG_CACHE_HOME:-${HOME}/.cache}/satellite"
    place "${XDG_STATE_HOME:-${HOME}/.local/state}/satellite"
    ;;
esac
for folder in "${TMPDIR:-/tmp}"/satellite-test-*; do place "${folder}"; done

if [ "${#left[@]}" -ne 0 ]; then
    printf '::error::a test left this in the account it ran in: %s\n' "${left[@]}"
    exit 1
fi
echo "the tests left nothing in this account"

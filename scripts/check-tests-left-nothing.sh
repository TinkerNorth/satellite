#!/usr/bin/env bash
# SPDX-License-Identifier: LGPL-3.0-or-later
#
# Fails when a test run left something in the account it ran in. For CI, straight after the tests
# and in the same shell: a fresh runner holds nothing of Satellite's, so what is in these places
# then was put there by a test, whatever way it took. tests/hermetic.h is what keeps the tests out
# of them. On a developer's machine they hold a real Satellite's.
#
#   scripts/check-tests-left-nothing.sh
#   scripts/check-tests-left-nothing.sh --self-test   # in a made-up account
set -euo pipefail

case "$(uname -s)" in
MINGW* | MSYS* | CYGWIN*) os=windows ;;
Darwin) os=macos ;;
*) os=linux ;;
esac
# The shell would make a path of reg.exe's /v.
export MSYS2_ARG_CONV_EXCL='*'

places() {
    case "${os}" in
    windows)
        echo "$(cygpath -u "${APPDATA}")/satellite"
        echo "$(cygpath -u "${LOCALAPPDATA}")/TinkerNorth"
        ;;
    macos)
        echo "${HOME}/Library/Application Support/satellite"
        echo "${HOME}/Library/Logs/Satellite"
        echo "${HOME}/Library/LaunchAgents/com.tinkernorth.satellite.plist"
        ;;
    linux)
        echo "${XDG_CONFIG_HOME:-${HOME}/.config}/satellite"
        echo "${XDG_CONFIG_HOME:-${HOME}/.config}/autostart/satellite.desktop"
        echo "${XDG_CONFIG_HOME:-${HOME}/.config}/systemd/user/satellite.service"
        echo "${XDG_CACHE_HOME:-${HOME}/.cache}/satellite"
        echo "${XDG_STATE_HOME:-${HOME}/.local/state}/satellite"
        ;;
    esac
    printf '%s\n' "${TMPDIR:-/tmp}"/satellite-test-*
}

entries() {
    [ "${os}" = windows ] || return 0
    echo 'HKCU\Software\TinkerNorth'
    echo 'HKCU\Software\Classes\satellite-pair'
    echo 'HKCU\Software\Microsoft\Windows\CurrentVersion\Run /v Satellite'
}

check() {
    local left=() place words
    # reg.exe says the same of an entry that is not there and of a registry it cannot read.
    if [ "${os}" = windows ] && ! reg.exe query 'HKCU\Software' >/dev/null 2>&1; then
        echo '::error::reg.exe cannot read this account, so what the tests left in it is not known'
        return 1
    fi
    while read -ra words; do
        if [ "${#words[@]}" -ne 0 ] && reg.exe query "${words[@]}" >/dev/null 2>&1 </dev/null; then
            left+=("${words[*]}")
        fi
    done <<<"$(entries)"
    while IFS= read -r place; do
        if [ -e "${place}" ] || [ -L "${place}" ]; then left+=("${place}"); fi
    done <<<"$(places)"

    if [ "${#left[@]}" -ne 0 ]; then
        printf '::error::a test left this in the account it ran in: %s\n' "${left[@]}"
        return 1
    fi
    echo "the tests left nothing in this account"
}

# Each place and entry in turn is all that a made-up account holds, and has to be named.
self_test() {
    local place entry said
    account="$(mktemp -d)" # not local: it is removed when this shell ends
    trap 'rm -rf "${account}"' EXIT
    export HOME="${account}" APPDATA="${account}" LOCALAPPDATA="${account}" TMPDIR="${account}"
    unset XDG_CONFIG_HOME XDG_CACHE_HOME XDG_STATE_HOME
    in_registry=$'HKCU\\Software'
    # The registry of that account. A shell finds a function before a program.
    reg.exe() {
        shift
        grep -qxF -- "$*" <<<"${in_registry}"
    }

    check >/dev/null || { echo "self-test: an empty account is not empty"; exit 1; }
    while IFS= read -r place; do
        place="${place/\*/1}" # satellite-test-*
        mkdir -p "${place}"
        if said="$(check)" || [[ "${said}" != *"${place}"* ]]; then
            echo "self-test: ${place} was not found"
            exit 1
        fi
        rm -rf "${place}"
    done <<<"$(places)"
    [ "${os}" = windows ] || return 0
    while IFS= read -r entry; do
        in_registry=$'HKCU\\Software\n'"${entry}"
        if said="$(check)" || [[ "${said}" != *"${entry}"* ]]; then
            echo "self-test: ${entry} was not found"
            exit 1
        fi
    done <<<"$(entries)"
    in_registry=''
    if check >/dev/null; then
        echo "self-test: a registry that cannot be read passes for an empty one"
        exit 1
    fi
}

if [ "${1:-}" = --self-test ]; then
    self_test
    echo "check-tests-left-nothing.sh --self-test: OK"
else
    check
fi

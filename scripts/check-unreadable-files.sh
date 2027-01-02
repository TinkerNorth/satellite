#!/usr/bin/env bash
# SPDX-License-Identifier: LGPL-3.0-or-later
#
# Starts the real program while its settings, and then the key of its certificate, cannot be read.
# Until they can be, the dashboard has to say so, the file has to stay as it is, and no device may be
# served: one that is turned away forgets this PC for good. After that the paired device, the
# certificate and what was changed meanwhile have to be there. The suites hold every part to this,
# and this script the way RuntimeHost puts them together. It needs a user whom a file's mode keeps
# out, so not root, and Satellite's own ports.
#
#   scripts/check-unreadable-files.sh <satellite-binary>
set -euo pipefail

bin="${1:?usage: check-unreadable-files.sh <satellite-binary>}"
[ "$(id -u)" != 0 ] || { echo "check-unreadable-files: root can read every file" >&2; exit 2; }

home="$(mktemp -d)"
export HOME="${home}" XDG_CONFIG_HOME="${home}/config" XDG_STATE_HOME="${home}/state"
settings="${XDG_CONFIG_HOME}/satellite/config.json"
key="${XDG_CONFIG_HOME}/satellite/server-key.pem"
app=
trap '[ -z "${app}" ] || kill -KILL "${app}" 2>/dev/null || true; chmod -R u+rwX "${home}" 2>/dev/null || true; rm -rf "${home}"' EXIT

fail() {
    echo "::error::check-unreadable-files: $*" >&2
    cat "${home}/launch.log" "${XDG_STATE_HOME}"/satellite/logs/* 2>/dev/null \
        | sed 's/^/[satellite] /' >&2 || true
    exit 1
}

# Longer than Satellite ever leaves a file alone that it could not read (core/own_file_policy.h).
comes_true() {
    for _ in $(seq 1 400); do
        if "$@"; then return 0; fi
        sleep 0.1
    done
    return 1
}

page() { curl -sf --max-time 5 "http://127.0.0.1:9877/api/$1" "${@:2}"; }
is_up() { page status >/dev/null; }
change() { page config -H 'Content-Type: application/json' -d "$1" >/dev/null; }
says() { [[ "$(page status)" == *"$1"* ]]; }
is_serving() { curl -sk --max-time 5 -o /dev/null https://127.0.0.1:9443/api/catalog; }
certificate() {
    openssl s_client -connect 127.0.0.1:9443 </dev/null 2>/dev/null \
        | openssl x509 -noout -fingerprint -sha256
}
state_of_settings() { stat -c '%i %s %Y' "${settings}"; }
has_everything() {
    grep -q '"a-phone"' "${settings}" && grep -qE '"allowMouseControl": *true' "${settings}" \
        && grep -qE '"discoverLocalGames": *false' "${settings}"
}

start() {
    "${bin}" >>"${home}/launch.log" 2>&1 &
    app=$!
    comes_true is_up || fail "the dashboard does not answer"
}

stop() {
    kill -TERM "${app}"
    wait "${app}" || fail "satellite did not exit 0 on SIGTERM"
    app=
}

start
comes_true is_serving || fail "devices are not served at the first start"
first="$(certificate)"
change '{"allowMouseControl":true}'
stop
python3 -I - "${settings}" <<'EOF'
import json
import sys

with open(sys.argv[1], encoding="utf-8") as file:
    settings = json.load(file)
settings["pairedDevices"].append({"id": "a-phone", "name": "Phone", "sharedKey": "00" * 32})
with open(sys.argv[1], "w", encoding="utf-8") as file:
    json.dump(settings, file)
EOF

chmod 000 "${settings}"*
before="$(state_of_settings)"
start
says '"trouble":"settings-unread"' || fail "the dashboard does not say that the settings cannot be read"
change '{"discoverLocalGames":false}'
sleep 2
if is_serving; then fail "devices are served while nobody knows which are paired"; fi
[ "$(state_of_settings)" = "${before}" ] || fail "the settings were replaced before they were read"
chmod 600 "${settings}"*
comes_true is_serving || fail "devices are not served once the settings can be read"
comes_true has_everything || fail "the paired device, or what was changed, is not in the settings"
comes_true says '"files":[]' || fail "the dashboard still says that the settings cannot be read"
[ "$(certificate)" = "${first}" ] || fail "the certificate is another one"
stop
echo "the settings: nobody was served without them, and nothing of them is lost"

chmod 000 "${key}"*
start
says '"trouble":"certificate-unread"' || fail "the dashboard does not say that the key cannot be read"
if is_serving; then fail "devices are served with another certificate"; fi
chmod 600 "${key}"*
comes_true is_serving || fail "devices are not served once the key can be read"
[ "$(certificate)" = "${first}" ] || fail "the certificate is another one"
stop
echo "the key: nobody was served without it, and it is the same as before"

#!/usr/bin/env bash
# SPDX-License-Identifier: LGPL-3.0-or-later
#
# Fails unless a packaged web/ folder carries the dashboard, all native ES
# modules under web/js/{client,state,views}/, all six locale catalogs, and the
# bundled controller database whole (matching controllers/v1/manifest.json),
# with dead images absent and core UI payload <= 120 KB gzipped.
#
#   scripts/check-web-payload.sh <packaged web dir>
set -euo pipefail

web="${1:?usage: check-web-payload.sh <packaged web dir>}"
repo_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
db="${web}/controllers/v1"
manifest="${db}/manifest.json"
max_core_gz_bytes=122880

fail() { echo "::error::check-web-payload: $*" >&2; exit 1; }

[ ! -d "${web}/api" ] || fail "${web}/api must not exist (collides with /api/* under httplib)"

for req in index.html dish-tokens.css style.css theme-init.js app.js; do
    [ -f "${web}/${req}" ] || fail "${web}/${req} is missing"
done

for loc in en bs de es fr pt-BR; do
    [ -f "${web}/lang/${loc}.json" ] || fail "${web}/lang/${loc}.json is missing"
done

for dead in img/ctrl-playstation.svg img/ctrl-xbox.svg img/dish-icon.png; do
    [ ! -e "${web}/${dead}" ] || fail "deleted unused asset ${web}/${dead} must not be packaged"
done

js_count=0
while IFS= read -r rel; do
    [ -f "${web}/${rel}" ] || fail "ES module ${web}/${rel} is missing"
    js_count=$((js_count + 1))
done < <(cd "${repo_root}/web" && find js -type f -name '*.js' | LC_ALL=C sort)
[ "${js_count}" -ge 20 ] || fail "expected ES modules under web/js/, found ${js_count}"

# Measure core UI gzipped budget (index.html + CSS + theme-init.js + app.js + js/**/*.js).
core_gz_bytes=0
while IFS= read -r file; do
    gz_size="$(gzip -9 -c "${file}" | wc -c | tr -d '[:space:]')"
    core_gz_bytes=$((core_gz_bytes + gz_size))
done < <(
    printf '%s\n' \
        "${web}/index.html" \
        "${web}/dish-tokens.css" \
        "${web}/style.css" \
        "${web}/theme-init.js" \
        "${web}/app.js"
    find "${web}/js" -type f -name '*.js' | LC_ALL=C sort
)
if [ "${core_gz_bytes}" -gt "${max_core_gz_bytes}" ]; then
    fail "core UI gzipped payload is ${core_gz_bytes} B, exceeding ${max_core_gz_bytes} B (120 KB) cap"
fi

grep -q -- '--dish-telemetry-hud-scrim:' "${web}/dish-tokens.css" \
    || fail "${web}/dish-tokens.css is missing Wave 0 --dish-telemetry-hud-scrim token"
grep -q -- '--dish-play-pill-surface:' "${web}/dish-tokens.css" \
    || fail "${web}/dish-tokens.css is missing Wave A --dish-play-pill-surface token"
grep -q -- '--dish-qr-quiet-zone:' "${web}/dish-tokens.css" \
    || fail "${web}/dish-tokens.css is missing Wave A --dish-qr-quiet-zone token"
[ -f "${manifest}" ] || fail "${manifest} is missing"
cmp -s "${manifest}" "${repo_root}/web/controllers/v1/manifest.json" \
    || fail "${manifest} differs from the checkout's"

# The manifest is the generator's pretty-printed form: a "<path>": { line,
# then its "sha256" and "bytes". Prints "<path> <sha256> <bytes>" per file.
entries="$(awk '
    /"[^"]+": *\{/ && infiles { match($0, /"[^"]+"/); path = substr($0, RSTART + 1, RLENGTH - 2) }
    /"files": *\{/ { infiles = 1 }
    /"sha256":/ { match($0, /: *"[0-9a-f]+"/); sha = substr($0, RSTART, RLENGTH); gsub(/[^0-9a-f]/, "", sha) }
    /"bytes":/ { match($0, /[0-9]+/); print path, sha, substr($0, RSTART, RLENGTH) }
' "${manifest}")"

count=0
while read -r path sha bytes; do
    file="${db}/${path}"
    [ -f "${file}" ] || fail "${file} is listed in the manifest but missing"
    got_bytes="$(wc -c < "${file}" | tr -d '[:space:]')"
    [ "${got_bytes}" = "${bytes}" ] || fail "${file} is ${got_bytes} bytes, the manifest says ${bytes}"
    got_sha="$(sha256sum "${file}" | cut -d' ' -f1)"
    [ "${got_sha}" = "${sha}" ] || fail "${file} has SHA-256 ${got_sha}, the manifest says ${sha}"
    count=$((count + 1))
done <<<"${entries}"

# controllers.json and the six locales' strings; with the manifest, eight files.
want=7
[ "${count}" -eq "${want}" ] || fail "the manifest lists ${count} files, expected ${want}"
echo "check-web-payload: ${web} holds index.html, app.js, ${js_count} ES modules (core ${core_gz_bytes} B gz <= ${max_core_gz_bytes} B), and the manifest's ${count} files, every size and SHA-256 as listed"

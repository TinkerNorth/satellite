#!/usr/bin/env bash
# SPDX-License-Identifier: LGPL-3.0-or-later
#
# Build stage/satellite-<version>-x86_64.AppImage (+ .zsync + the stable-name
# copy stage/satellite-x86_64.AppImage that /releases/latest/download/ serves).
#
# This is the recipe release.yml's appimage job runs; the workflow calls this
# script so a local AppImage and the released one are the same bytes-producing
# path (the dish-linux scripts/build-appimage.sh model). Run it on the oldest
# glibc you support (CI: ubuntu-22.04, glibc 2.35): an AppImage's floor is the
# glibc it linked against.
#
#   scripts/build-appimage.sh                            # a -dev build
#   SATELLITE_VERSION=1.2.3 scripts/build-appimage.sh   # the release passes the tag
#
# Needs the Linux build deps (scripts/install-deps.sh) plus curl, file and
# ImageMagick (convert). linuxdeploy is the release scripts/tools.sh pins.
set -euo pipefail

repo_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "${repo_root}"

if [[ "$(uname -s)" != "Linux" ]]; then
    echo "build-appimage.sh: only supported on Linux (got $(uname -s))." >&2
    exit 1
fi

version="${SATELLITE_VERSION:-}"
# Only the release names a version: without one the build is labelled
# <VERSION>-dev (the file name still carries VERSION), so a pull-request or
# hand-built AppImage never files itself under a real release.
release_args=()
if [ -n "${version}" ]; then
    release_args=(-DSATELLITE_RELEASE_VERSION="${version#v}")
else
    version="$(tr -d '[:space:]' < VERSION)"
fi
version="${version#v}"

tmp_dir="${RUNNER_TEMP:-$(mktemp -d)}"
appdir="${tmp_dir}/Satellite.AppDir"

echo "==> satellite ${version} AppImage (x86_64)"

# The package preset: the release flags and warnings-as-errors every lane
# builds with. SATELLITE_SENTRY_DSN is empty unless release.yml exported it
# from the repository secret, so a hand-run produces a build that cannot
# transmit.
launcher_args=()
if [ -n "${CMAKE_C_COMPILER_LAUNCHER:-}" ]; then
    launcher_args+=(-DCMAKE_C_COMPILER_LAUNCHER="${CMAKE_C_COMPILER_LAUNCHER}")
fi
if [ -n "${CMAKE_CXX_COMPILER_LAUNCHER:-}" ]; then
    launcher_args+=(-DCMAKE_CXX_COMPILER_LAUNCHER="${CMAKE_CXX_COMPILER_LAUNCHER}")
fi

cmake --preset package "${release_args[@]+"${release_args[@]}"}" "${launcher_args[@]+"${launcher_args[@]}"}" \
    -DSATELLITE_PACKAGE_FORMAT= \
    -DSATELLITE_SENTRY_DSN="${SATELLITE_SENTRY_DSN:-}"
cmake --build --preset package --target satellite -j "${SATELLITE_JOBS:-$(nproc)}"

# shellcheck source=scripts/tools.sh
source scripts/tools.sh
linuxdeploy="$(fetch_linuxdeploy)"

mkdir -p "${appdir}/usr/share/applications" "${appdir}/usr/share/icons/hicolor/256x256/apps"
convert web/img/satellite-icon.png -resize 256x256 "${tmp_dir}/satellite.png"

# The dashboard and the bundled controller database, where resolveWebDir()
# looks beside usr/bin/satellite (exeDir/../share/satellite/web). linuxdeploy
# copies only the binary, its libraries, the desktop file and the icon.
mkdir -p "${appdir}/usr/share/satellite"
cp -R web "${appdir}/usr/share/satellite/web"

# Embed AppImageUpdate metadata so AppImageUpdate / Gear Lever can
# delta-update off the newest release; appimagetool emits the matching
# .zsync, and release.yml's draft-then-flip publish keeps `latest` atomic.
export LDAI_UPDATE_INFORMATION="gh-releases-zsync|TinkerNorth|satellite|latest|satellite-*-x86_64.AppImage.zsync"

mkdir -p stage
out="stage/satellite-${version}-x86_64.AppImage"
OUTPUT="${out}" "${linuxdeploy}" --appimage-extract-and-run --appdir "${appdir}" \
    --executable satellite \
    --desktop-file packaging/debian/satellite.desktop \
    --icon-file "${tmp_dir}/satellite.png" \
    --output appimage

# appimagetool drops the .zsync next to the AppImage or in the CWD depending
# on version; normalise into stage/.
if [ ! -f "${out}.zsync" ] && [ -f "$(basename "${out}").zsync" ]; then
    mv "$(basename "${out}").zsync" "${out}.zsync"
fi
[ -f "${out}" ] || { echo "::error::linuxdeploy produced no AppImage"; exit 1; }

# Assert what the AppImage itself holds, not the AppDir it came from.
extract_dir="${tmp_dir}/appimage-content"
rm -rf "${extract_dir}"
mkdir -p "${extract_dir}"
(cd "${extract_dir}" && "${repo_root}/${out}" --appimage-extract >/dev/null)
[ -x "${extract_dir}/squashfs-root/usr/bin/satellite" ] \
    || { echo "::error::the AppImage holds no usr/bin/satellite"; exit 1; }
bash scripts/check-web-payload.sh "${extract_dir}/squashfs-root/usr/share/satellite/web"
if [ ! -f "${out}.zsync" ]; then
    echo "::warning::no .zsync emitted; AppImageUpdate delta updates unavailable for this build"
fi

# Stable-name copy for the /releases/latest/download/ permalink.
# No .zsync alias: AppImageUpdate matches the versioned pattern.
cp "${out}" stage/satellite-x86_64.AppImage

# What the AppImage carries, from its own content (the libraries linuxdeploy
# copied, by the Ubuntu package that owns each), for the release's bill of
# materials.
sbom_args=()
if [ -n "${SATELLITE_SENTRY_DSN:-}" ]; then sbom_args=(--sentry); fi
python3 scripts/write-sbom.py --lane appimage "${sbom_args[@]+"${sbom_args[@]}"}" \
    --appdir "${extract_dir}/squashfs-root" --out stage/satellite-appimage.components.spdx.json
python3 scripts/check-sbom.py --lane appimage "${sbom_args[@]+"${sbom_args[@]}"}" \
    stage/satellite-appimage.components.spdx.json
ls -l stage/

#!/usr/bin/env bash
# SPDX-License-Identifier: LGPL-3.0-or-later
#
# scripts/tools.sh fails loudly when a pinned tool cannot be installed, so a
# security gate never runs on a stand-in. Needs no network: a digest no wheel
# has is refused whether or not pip reaches PyPI. scripts/test-scripts.sh runs
# this.
set -euo pipefail
cd "$(dirname "$0")/.."

scratch="$(mktemp -d)"
trap 'rm -rf "${scratch}"' EXIT

export TOOLS="${scratch}/tools"
# shellcheck source=scripts/tools.sh
source scripts/tools.sh
PYYAML_SHA256S="0000000000000000000000000000000000000000000000000000000000000000"

if printed="$(fetch_pyyaml_python 2>/dev/null)"; then
    echo "FAIL: fetch_pyyaml_python succeeded with no installable wheel (printed ${printed})" >&2
    exit 1
fi
if [ -e "${TOOLS}/pyyaml-${PYYAML_VERSION}" ]; then
    echo "FAIL: fetch_pyyaml_python left a venv without PyYAML behind" >&2
    exit 1
fi
echo "fetch_pyyaml_python: fails, and leaves no venv, when no pinned wheel installs: OK"

#!/usr/bin/env bash
# SPDX-License-Identifier: LGPL-3.0-or-later
#
# The unit tests of the repository's scripts: the shared SARIF
# filter's (scripts/filter_sarif_test.py), scripts/tools.sh's fetchers
# (scripts/test-tools.sh) and the others'. linux-ci.yml's build, test, lint
# and format job and scripts/ci-local.sh both run this.
set -euo pipefail
cd "$(dirname "$0")/.."
# No __pycache__ beside the scripts: the source tree stays clean.
export PYTHONDONTWRITEBYTECODE=1
python3 -m unittest discover -s scripts -p 'filter_sarif_test.py' -t scripts
python3 -m unittest discover -s scripts -p 'tidy_cache_test.py' -t scripts
python3 -I scripts/check_sse_avx_mixing.py --self-test
bash scripts/test-tools.sh

#!/usr/bin/env bash
# SPDX-License-Identifier: LGPL-2.1-or-later

set -euo pipefail

script_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
repo_root="$(cd -- "${script_dir}/../../.." && pwd)"

cd "${repo_root}"

# Run both checks so failures from either stage remain visible.
unit_status=0
python3 -m unittest discover -s src/Tools/typing/stubgen -t src/Tools/typing || unit_status=$?

check_status=0
python3 src/Tools/typing/generate_stubs.py check \
    --root . \
    --out-dir src/Tools/typing/generated || check_status=$?

if (( check_status != 0 )); then
    exit "$check_status"
fi
exit "$unit_status"

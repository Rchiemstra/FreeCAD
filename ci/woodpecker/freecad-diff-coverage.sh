#!/bin/sh
# Diff-line coverage gate.
# Instrument PR-modified C/C++ with gcov (GCC) or prove llvm-cov on a Clang
# fixture, take the changed Python lines from freecad-diff-coverage-py, and
# require at least 85% line and branch coverage on those lines, separately for
# FreeCAD code (src/) and CI tooling. Changed test files run but are not scored.
# When .ci-diff-coverage/python.json is missing or belongs to another commit,
# the Python lines are measured here.
set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo_root=$(CDPATH= cd -- "$script_dir/../.." && pwd)
cd "$repo_root"
# shellcheck source=ci/woodpecker/diff-coverage-env.sh
. "$script_dir/diff-coverage-env.sh"

python3 ci/woodpecker/check-diff-coverage.py --enforce --build-dir build/debug \
  --python-json .ci-diff-coverage/python.json --jobs "${FREECAD_BUILD_JOBS:-4}"
echo "freecad-diff-coverage: PASS"

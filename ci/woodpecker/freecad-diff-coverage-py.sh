#!/bin/sh
# Diff-line coverage, Python half. Runs beside freecad-debug-build: the gate's
# self-tests, the tool smoke test, and coverage.py on the tests that belong to
# the changed Python files, a few test files at a time. Changed test files run
# but are not scored; when only test files changed they run without coverage.
# The result goes to .ci-diff-coverage/python.json; freecad-diff-coverage
# loads it after the build and gives the verdict for C/C++ and Python together.
set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo_root=$(CDPATH= cd -- "$script_dir/../.." && pwd)
cd "$repo_root"
# shellcheck source=ci/woodpecker/diff-coverage-env.sh
. "$script_dir/diff-coverage-env.sh"

python3 -m unittest discover -s ci/woodpecker -p test_check_diff_coverage.py -v
python3 -m unittest discover -s ci/woodpecker -p test_cpp_statements.py -v
python3 ci/woodpecker/check-diff-coverage.py --smoke-tools
python3 ci/woodpecker/check-diff-coverage.py --enforce --python-only \
  --python-json .ci-diff-coverage/python.json --jobs "${FREECAD_COVERAGE_PY_JOBS:-4}"
echo "freecad-diff-coverage-py: measured; freecad-diff-coverage gives the verdict"

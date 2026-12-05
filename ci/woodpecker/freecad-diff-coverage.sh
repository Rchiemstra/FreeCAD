#!/bin/sh
# Diff-line coverage gate.
# Instrument PR-modified C/C++ with gcov (GCC) or prove llvm-cov on a Clang
# fixture, measure changed Python with coverage.py, and require at least 85%
# line and branch coverage on those lines, separately for FreeCAD code (src/)
# and CI tooling. Changed test files run but are not scored.
set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo_root=$(CDPATH= cd -- "$script_dir/../.." && pwd)
cd "$repo_root"

git config --global --add safe.directory '*' 2>/dev/null || true

need_packages=0
python3 -c 'import coverage, pytest' >/dev/null 2>&1 || need_packages=1
if ! command -v llvm-cov >/dev/null 2>&1 && ! command -v llvm-cov-18 >/dev/null 2>&1; then
  need_packages=1
fi
if ! command -v clang++ >/dev/null 2>&1 && ! command -v clang++-18 >/dev/null 2>&1; then
  need_packages=1
fi
if [ "$need_packages" -eq 1 ]; then
  # shellcheck disable=SC1091
  . "$script_dir/apt-update.sh"
  apt_update
  DEBIAN_FRONTEND=noninteractive apt-get install -y -qq --no-install-recommends \
    python3-coverage python3-pytest llvm-18 clang libclang-rt-18-dev >/dev/null
fi

if [ -d /usr/lib/llvm-18/bin ]; then
  PATH="/usr/lib/llvm-18/bin:$PATH"
  export PATH
fi
target="${CI_COMMIT_TARGET_BRANCH:-}"
if [ -n "$target" ]; then
  git fetch origin "$target" --depth=200 >/dev/null 2>&1 || true
fi

python3 -m unittest discover -s ci/woodpecker -p test_check_diff_coverage.py -v
python3 -m unittest discover -s ci/woodpecker -p test_cpp_statements.py -v
python3 ci/woodpecker/check-diff-coverage.py --smoke-tools
python3 ci/woodpecker/check-diff-coverage.py --enforce --build-dir build/debug --jobs "${FREECAD_BUILD_JOBS:-4}"
echo "freecad-diff-coverage: PASS"

#!/bin/sh
# Compile the normal Debug tree once and publish it for Memcheck and Helgrind.
# This is not ci.yml's build/debug tree. That tree stays owned by the main workflow.
set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo_root=$(CDPATH= cd -- "$script_dir/../.." && pwd)
cd "$repo_root"

if [ -n "${CCACHE_DIR:-}" ]; then
  mkdir -p "$CCACHE_DIR"
  export CCACHE_BASEDIR="${CI_WORKSPACE:-$repo_root}"
  ccache -M "${CCACHE_MAXSIZE:-8G}" || true
fi

build_dir="${FREECAD_DEBUG_BUILD_DIR:-$repo_root/build/variant-debug}"
jobs="${FREECAD_BUILD_JOBS:-$(nproc)}"
available_kb=$(awk '/MemAvailable/ {print $2}' /proc/meminfo 2>/dev/null || echo 0)
compile_cap=$((available_kb / 2500000))
if [ "$compile_cap" -lt 1 ]; then
  compile_cap=1
fi
if [ "$jobs" -gt "$compile_cap" ]; then
  jobs=$compile_cap
fi

echo "== Configuring debug in $build_dir with -j $jobs =="
build_started=$(date +%s)
# shellcheck disable=SC2046
cmake -S "$repo_root" -B "$build_dir" -G Ninja \
  $(python3 "$script_dir/build_artifact.py" options --variant debug)
targets=$(awk '!/^#/ && NF {printf "%s ", $0}' "$script_dir/debug-test-binaries.txt")
# shellcheck disable=SC2086
cmake --build "$build_dir" --target $targets FreeCADMain FreeCADMainCmd -j "$jobs"
python3 "$script_dir/check-test-results.py" inventory "$build_dir/tests" >/dev/null
python3 "$script_dir/build_artifact.py" publish \
  --repo "$repo_root" \
  --variant debug \
  --build-dir "$build_dir" \
  --required-list "$script_dir/debug-test-binaries.txt"
echo "ARTIFACT build_seconds=$(( $(date +%s) - build_started ))"
if [ -n "${CCACHE_DIR:-}" ]; then
  ccache -s || true
fi
echo "freecad-valgrind-debug-build: PASS"

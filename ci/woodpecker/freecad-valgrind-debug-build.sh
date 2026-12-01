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

# shellcheck disable=SC1091
. "$script_dir/build-cache.sh"
# shellcheck disable=SC1091
. "$script_dir/build-jobs.sh"

build_dir="${FREECAD_DEBUG_BUILD_DIR:-$repo_root/build/variant-debug}"
jobs=$(cap_build_jobs "${FREECAD_BUILD_JOBS:-$(nproc)}")

cache_restored=0
save_cache() {
  rc=$?
  trap - EXIT
  if [ "$cache_restored" = 1 ]; then
    python3 "$script_dir/build_cache.py" save --repo "$repo_root" --build-dir "$build_dir" || true
  fi
  exit "$rc"
}
trap save_cache EXIT

build_started=$(date +%s)
if build_cache_enabled; then
  build_cache_lock "$build_dir"
  python3 "$script_dir/build_cache.py" restore \
    --repo "$repo_root" \
    --variant debug \
    --build-dir "$build_dir" \
    --key-part "$(python3 "$script_dir/build_artifact.py" options --variant debug)"
  cache_restored=1
fi

echo "== Configuring debug in $build_dir with -j $jobs =="
# shellcheck disable=SC2046
cmake -S "$repo_root" -B "$build_dir" -G Ninja \
  $(python3 "$script_dir/build_artifact.py" options --variant debug)
targets=$(awk '!/^#/ && NF {printf "%s ", $0}' "$script_dir/debug-test-binaries.txt")
# Memcheck runs the Python integration, GUI and MCP tests from this artifact,
# so build the default target: it copies every module's Python package.
# shellcheck disable=SC2086
cmake --build "$build_dir" --target all $targets FreeCADMain FreeCADMainCmd -j "$jobs"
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

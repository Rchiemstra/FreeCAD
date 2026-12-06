#!/bin/sh
set -e

# shellcheck disable=SC1091
. ci/woodpecker/build-cache.sh
# shellcheck disable=SC1091
. ci/woodpecker/build-jobs.sh
if build_cache_enabled; then
  build_cache_lock build/debug
  python3 ci/woodpecker/build_cache.py check-owner --build-dir build/debug
fi
jobs=$(cap_build_jobs "${FREECAD_BUILD_JOBS:-$(nproc)}")

mkdir -p "$CCACHE_DIR"
export CCACHE_BASEDIR="$CI_WORKSPACE"
ccache -M "$CCACHE_MAXSIZE" || true
ccache -z || true
echo "== Building build/debug with -j $jobs =="
rc=0
ci/run_cmake_build_with_log.sh build/debug debug \
  python3 build_freecad.py --config debug --no-pixi --no-configure \
  --jobs "$jobs" || rc=$?
if build_cache_enabled; then
  # Saved after a failure too: Ninja's log lists only finished outputs.
  python3 ci/woodpecker/build_cache.py save --repo . --build-dir build/debug || true
fi
echo "== ccache stats after debug build =="
ccache -svv || true
exit "$rc"

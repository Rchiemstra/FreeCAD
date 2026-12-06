# shellcheck shell=sh
# Source this file. Helpers around ci/woodpecker/build_cache.py.
#
# A workflow turns the cache on with FREECAD_CI_BUILD_CACHE=1. Without it the
# build scripts behave as before: nothing is restored, locked or wiped.

build_cache_enabled() {
  [ "${FREECAD_CI_BUILD_CACHE:-0}" = 1 ]
}

# build_cache_lock BUILD_DIR
# Hold an exclusive lock on BUILD_DIR until this shell exits. Workflows from
# different pipelines share the persistent build slot, so two builds of the
# same tree must not overlap. Uses file descriptor 9.
build_cache_lock() {
  lock_dir="$(dirname -- "$1")/.cache-locks"
  lock_file="$lock_dir/$(basename -- "$1").lock"
  mkdir -p "$lock_dir"
  if ! command -v flock >/dev/null 2>&1; then
    echo "build-cache: flock is not installed; building $1 without a lock" >&2
    return 0
  fi
  exec 9>"$lock_file"
  if ! flock -n 9; then
    echo "build-cache: waiting for another pipeline to finish with $1"
    flock 9
  fi
}

#!/bin/sh
# Build and run core FreeCAD native tests under GCC sanitizers.
#
# Usage:
#   SANITIZER_MODE=asan-ubsan sh ci/woodpecker/freecad-sanitizer-build-test.sh
#   SANITIZER_MODE=tsan       sh ci/woodpecker/freecad-sanitizer-build-test.sh
#
# Uses a dedicated build directory (build/asan-ubsan or build/tsan) so it never
# collides with build/debug, and reuses the persistent ccache volume.
set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo_root=$(CDPATH= cd -- "$script_dir/../.." && pwd)
cd "$repo_root"

mode="${SANITIZER_MODE:-asan-ubsan}"
jobs="${FREECAD_BUILD_JOBS:-$(nproc)}"
results=$(mktemp -d "/tmp/fc-${mode}.XXXXXX")
build_dir=""
cleanup() {
  rc=$?
  trap - EXIT
  rm -rf "$results"
  if [ "${FREECAD_SANITIZER_CLEAN_BUILD:-0}" = "1" ] && [ -n "$build_dir" ] && [ -d "$build_dir" ]; then
    rm -rf "$build_dir"
  fi
  exit "$rc"
}
trap cleanup EXIT

case "$mode" in
  asan-ubsan)
    build_dir="${FREECAD_SANITIZER_BUILD_DIR:-build/asan-ubsan}"
    san_cmake_args="-DFREECAD_USE_SANITIZER_ASAN=ON -DFREECAD_USE_SANITIZER_UBSAN=ON"
    targets="Base_tests_run App_tests_run Spreadsheet_tests_run"
    ;;
  tsan)
    build_dir="${FREECAD_SANITIZER_BUILD_DIR:-build/tsan}"
    san_cmake_args="-DFREECAD_USE_SANITIZER_TSAN=ON"
    targets="Base_tests_run App_tests_run Spreadsheet_tests_run"
    ;;
  *)
    echo "FATAL: unsupported SANITIZER_MODE='$mode' (expected asan-ubsan or tsan)" >&2
    exit 2
    ;;
esac

if [ -n "${CCACHE_DIR:-}" ]; then
  mkdir -p "$CCACHE_DIR"
  export CCACHE_BASEDIR="${CI_WORKSPACE:-$repo_root}"
  ccache -M "${CCACHE_MAXSIZE:-8G}" || true
fi

echo "== Configuring $mode in $build_dir =="
# Use FreeCAD's standard module set at configure time so inter-module CMake
# dependency checks (CheckInterModuleDependencies.cmake) always pass, while
# Ninja builds only the targeted core/spreadsheet test binaries below.
# shellcheck disable=SC2086
cmake -S "$repo_root" -B "$build_dir" -G Ninja \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DCMAKE_C_COMPILER=/usr/bin/gcc \
  -DCMAKE_CXX_COMPILER=/usr/bin/g++ \
  -DCMAKE_C_COMPILER_LAUNCHER=ccache \
  -DCMAKE_CXX_COMPILER_LAUNCHER=ccache \
  -DFREECAD_USE_PCH=OFF \
  -DFREECAD_VERSION_INCLUDE_GIT=OFF \
  -DENABLE_DEVELOPER_TESTS=ON \
  $san_cmake_args

echo "== Building $mode targets ($targets) with -j $jobs =="
# shellcheck disable=SC2086
cmake --build "$build_dir" --target $targets -j "$jobs"

if [ -n "${CCACHE_DIR:-}" ]; then
  ccache -s || true
fi

run_checked_gtest() {
  bin_name=$1
  filter=$2
  repeat=${3:-1}
  shuffle=${4:-0}
  stem="$results/${bin_name}-${repeat}"
  xml="${stem}.xml"
  log="${stem}.log"
  case "$build_dir" in
    /*) exe="$build_dir/tests/$bin_name" ;;
    *) exe="$repo_root/$build_dir/tests/$bin_name" ;;
  esac
  rm -f "$xml" "$log"
  set -- "$exe" "--gtest_filter=$filter" "--gtest_output=xml:$xml"
  if [ "$repeat" -gt 1 ]; then
    set -- "$@" "--gtest_repeat=$repeat"
  fi
  if [ "$shuffle" -eq 1 ]; then
    set -- "$@" "--gtest_shuffle"
  fi
  echo "== [$mode] running $bin_name (filter=$filter repeat=$repeat) =="
  set +e
  if [ "$mode" = "tsan" ] && setarch "$(uname -m)" -R true 2>/dev/null; then
    (cd /tmp && setarch "$(uname -m)" -R "$@") >"$log" 2>&1
    rc=$?
  else
    (cd /tmp && "$@") >"$log" 2>&1
    rc=$?
  fi
  set -e
  if [ "$rc" -ne 0 ]; then
    tail -n 120 "$log" >&2
  fi
  python3 "$script_dir/check-test-results.py" gtest \
    --binary "$bin_name" \
    "--filter=$filter" \
    --exit-code "$rc" \
    --log "$log" \
    "$xml"
}

if [ "$mode" = "asan-ubsan" ]; then
  # Always run the standalone strict ASan+UBSan+LSan probes too.
  sh "$script_dir/freecad-sanitizer-probes.sh"

  export UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1:suppressions=$script_dir/sanitizers/ubsan.supp"
  # allocator_may_return_null=1 allows intentional OOM tests (e.g. PyByteArray max-size test).
  # allow_user_segv_handler=1:handle_segv=0 lets CrashReporterTests verify its signal handler.
  export ASAN_OPTIONS="detect_leaks=0:halt_on_error=1:abort_on_error=0:allocator_may_return_null=1:allow_user_segv_handler=1:handle_segv=0"

  # CrashReporterTests.realCrashCapturesUsableFrames spawns a death-test child
  # whose SIGSEGV is intercepted by ASan before FreeCAD's .fcrash handler runs.
  run_checked_gtest Base_tests_run "-CrashReporterTests.realCrashCapturesUsableFrames"
  # Exclude only the 3 Part::Box tests (Part is not built in this core target
  # slice) and the RLIMIT_AS OOM worker test whose virtual-address cap
  # conflicts with ASan shadow memory.
  app_filter="-DocumentObjectTest.getSubObjectList:MoveProperty.staticProperty:PropertyExpressionEngineTest.executeCrossPropertyReference:GeometryProcessBackendTest.classifiesCrashOomTimeoutAndLostHeartbeat"
  run_checked_gtest App_tests_run "$app_filter"
  run_checked_gtest Spreadsheet_tests_run "*"

  # Focused LeakSanitizer pass with explicit third-party/singleton suppressions.
  export ASAN_OPTIONS="detect_leaks=1:halt_on_error=1:abort_on_error=0:allocator_may_return_null=1"
  export LSAN_OPTIONS="suppressions=$script_dir/sanitizers/lsan.supp:print_suppressions=0"
  run_checked_gtest Base_tests_run "-CrashReporterTests.*"
  echo "freecad-sanitizer-build-test (asan-ubsan+lsan): PASS"
else
  # ThreadSanitizer + repeated shuffled concurrency stress.
  export TSAN_OPTIONS="halt_on_error=1:second_deadlock_stack=1:history_size=7:suppressions=$script_dir/sanitizers/tsan.supp"
  repeat="${FREECAD_TSAN_REPEAT:-3}"
  tsan_app_filter="DocumentExecutionLane*:DocumentCollaborationConcurrency*:DocumentCrossDocumentSnapshot*:DocumentCommitCoordinator*:DocumentRecomputeCoordinator*:RecomputeHandle*:DocumentExecutionStall*:DocumentExecutionTelemetry*:DocumentMutationAuthority*:LaneTerminalFinalize*:PreparedEdit*:CollaborationRegistry*:CollaborativeSetProperty*"
  run_checked_gtest Base_tests_run "-CrashReporterTests.*" 1 0
  run_checked_gtest Spreadsheet_tests_run "*" 1 0
  run_checked_gtest App_tests_run "$tsan_app_filter" "$repeat" 1
  echo "freecad-sanitizer-build-test (tsan): PASS"
fi

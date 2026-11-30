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
sh "$script_dir/apply-coin-path-patch.sh"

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
    instrumented_lib="libasan.so"
    ;;
  tsan)
    build_dir="${FREECAD_SANITIZER_BUILD_DIR:-build/tsan}"
    san_cmake_args="-DFREECAD_USE_SANITIZER_TSAN=ON"
    instrumented_lib="libtsan.so"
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

echo "== Building $mode inventory with -j $jobs =="
targets=$(awk '!/^#/ && NF {printf "%s ", $0}' "$script_dir/debug-test-binaries.txt")
# shellcheck disable=SC2086
cmake --build "$build_dir" --target $targets -j "$jobs"
python3 "$script_dir/check-test-results.py" inventory "$build_dir/tests" >/dev/null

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
  if [ ! -x "$exe" ]; then
    echo "FATAL: missing sanitizer test binary $exe" >&2
    exit 1
  fi
  if ! ldd "$exe" | grep -q "$instrumented_lib"; then
    echo "FATAL: $exe is not linked with $instrumented_lib; refusing an uninstrumented run" >&2
    exit 1
  fi
  gui=0
  case "$bin_name" in
    *Gui*_tests_run|ViewDropDocking_tests_run) gui=1 ;;
  esac
  if [ "$gui" -eq 1 ] && [ "$mode" = "tsan" ]; then
    # Qt/Coin GUI loops report races whose stacks stay inside those libraries.
    # Suppressing every such frame would also hide FreeCAD races reached
    # through Qt. ASan+UBSan still executes this binary under Xvfb.
    echo "EXCLUSION: $bin_name is not a TSan target (Qt/Coin event-loop reports are not attributable to FreeCAD). ASan+UBSan covers it."
    return 0
  fi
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
  if [ "$gui" -eq 1 ]; then
    # Same display contract as run-gtest.sh. Leaving QT_QPA_PLATFORM empty makes
    # BodyMaterialTest switch to offscreen, and those color assertions failed
    # under ASan on pipeline 1288 while the xcb debug run passed.
    (cd /tmp && env QT_QPA_PLATFORM=xcb xvfb-run -a -s "-screen 0 1024x768x24" "$@") >"$log" 2>&1
    rc=$?
  elif [ "$mode" = "tsan" ] && setarch "$(uname -m)" -R true 2>/dev/null; then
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
  sh "$script_dir/freecad-sanitizer-probes.sh"
  export UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1:suppressions=$script_dir/sanitizers/ubsan.supp"
  # allocator_may_return_null=1: intentional OOM tests must observe a null
  # allocation instead of aborting inside ASan.
  # allow_user_segv_handler=1:handle_segv=0: CrashReporter death tests need the
  # process signal handler. The one test that still dies inside ASan's SEGV
  # intercept is filtered below.
  export ASAN_OPTIONS="detect_leaks=0:halt_on_error=1:abort_on_error=0:allocator_may_return_null=1:allow_user_segv_handler=1:handle_segv=0"
  for bin_name in $targets; do
    filter="*"
    case "$bin_name" in
      Base_tests_run)
        # Death-test child SIGSEGV is intercepted by ASan before the .fcrash handler.
        filter="-CrashReporterTests.realCrashCapturesUsableFrames"
        ;;
      App_tests_run)
        # RLIMIT_AS is smaller than ASan shadow, so the worker cannot demonstrate OOM.
        filter="-GeometryProcessBackendTest.classifiesCrashOomTimeoutAndLostHeartbeat"
        ;;
    esac
    run_checked_gtest "$bin_name" "$filter"
  done
  export ASAN_OPTIONS="detect_leaks=1:halt_on_error=1:abort_on_error=0:allocator_may_return_null=1"
  export LSAN_OPTIONS="suppressions=$script_dir/sanitizers/lsan.supp:print_suppressions=0"
  for bin_name in $targets; do
    filter="*"
    case "$bin_name" in
      Base_tests_run) filter="-CrashReporterTests.*" ;;
    esac
    run_checked_gtest "$bin_name" "$filter"
  done
  if [ -x "$build_dir/bin/FreeCADCmd" ]; then
    if ! ldd "$build_dir/bin/FreeCADCmd" | grep -q libasan.so; then
      echo "FATAL: FreeCADCmd is not ASan-instrumented" >&2
      exit 1
    fi
    echo "== [$mode] Python integration via instrumented FreeCADCmd =="
    FREECAD_CMD="$build_dir/bin/FreeCADCmd" FREECAD_INTEGRATION_JOBS=1 \
      sh "$script_dir/freecad-integration-tests.sh"
  fi
  echo "freecad-sanitizer-build-test (asan-ubsan+lsan): PASS"
else
  export TSAN_OPTIONS="halt_on_error=1:second_deadlock_stack=1:history_size=7:suppressions=$script_dir/sanitizers/tsan.supp"
  repeat="${FREECAD_TSAN_REPEAT:-3}"
  for bin_name in $targets; do
    case "$bin_name" in
      App_tests_run)
        run_checked_gtest "$bin_name" \
          "DocumentExecutionLane*:DocumentCollaborationConcurrency*:DocumentCrossDocumentSnapshot*:DocumentCommitCoordinator*:DocumentRecomputeCoordinator*:RecomputeHandle*:DocumentExecutionStall*:DocumentExecutionTelemetry*:DocumentMutationAuthority*:LaneTerminalFinalize*:PreparedEdit*:CollaborationRegistry*:CollaborativeSetProperty*" \
          "$repeat" 1
        ;;
      Base_tests_run)
        run_checked_gtest "$bin_name" "-CrashReporterTests.*" 1 0
        ;;
      *)
        run_checked_gtest "$bin_name" "*" 1 0
        ;;
    esac
  done
  echo "freecad-sanitizer-build-test (tsan): PASS"
fi

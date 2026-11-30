#!/bin/sh
# Build and run core FreeCAD native tests under one GCC sanitizer.
#
# Usage:
#   SANITIZER_MODE=asan  sh ci/woodpecker/freecad-sanitizer-build-test.sh
#   SANITIZER_MODE=ubsan sh ci/woodpecker/freecad-sanitizer-build-test.sh
#   SANITIZER_MODE=lsan  sh ci/woodpecker/freecad-sanitizer-build-test.sh
#   SANITIZER_MODE=tsan  sh ci/woodpecker/freecad-sanitizer-build-test.sh
#
# ASan and LSan compile the same AddressSanitizer binary. LSan is the
# detect_leaks=1 run of that binary, so those two workflows share one build
# directory and skip configure when the stamp matches this commit. UBSan and
# TSan each have their own build directory. ccache is shared across all of them.
# None of these directories is build/debug.
set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo_root=$(CDPATH= cd -- "$script_dir/../.." && pwd)
cd "$repo_root"

mode="${SANITIZER_MODE:-}"
jobs="${FREECAD_BUILD_JOBS:-$(nproc)}"
reuse="${FREECAD_SANITIZER_REUSE:-0}"
results=""
build_dir=""
stamp_family=""
san_cmake_args=""
instrumented_lib=""
cleanup() {
  rc=$?
  trap - EXIT
  if [ -n "$results" ]; then
    rm -rf "$results"
  fi
  # A reused address-sanitizer tree is the LSan workflow's input. Deleting it
  # at the end of ASan would force LSan to compile the same objects again.
  if [ "$reuse" != 1 ] && [ "${FREECAD_SANITIZER_CLEAN_BUILD:-0}" = "1" ] && [ -n "$build_dir" ] && [ -d "$build_dir" ]; then
    rm -rf "$build_dir"
  fi
  exit "$rc"
}
trap cleanup EXIT

case "$mode" in
  asan|lsan)
    build_dir="${FREECAD_SANITIZER_BUILD_DIR:-build/asan}"
    san_cmake_args="-DFREECAD_USE_SANITIZER_ASAN=ON"
    instrumented_lib="libasan.so"
    stamp_family="address"
    ;;
  ubsan)
    build_dir="${FREECAD_SANITIZER_BUILD_DIR:-build/ubsan}"
    san_cmake_args="-DFREECAD_USE_SANITIZER_UBSAN=ON"
    instrumented_lib="libubsan.so"
    stamp_family="undefined"
    ;;
  tsan)
    build_dir="${FREECAD_SANITIZER_BUILD_DIR:-build/tsan}"
    san_cmake_args="-DFREECAD_USE_SANITIZER_TSAN=ON"
    instrumented_lib="libtsan.so"
    stamp_family="thread"
    ;;
  *)
    echo "FATAL: unsupported SANITIZER_MODE='$mode' (expected asan, ubsan, lsan, or tsan)" >&2
    exit 2
    ;;
esac
results=$(mktemp -d "/tmp/fc-${mode}.XXXXXX")

if [ -n "${CCACHE_DIR:-}" ]; then
  mkdir -p "$CCACHE_DIR"
  export CCACHE_BASEDIR="${CI_WORKSPACE:-$repo_root}"
  ccache -M "${CCACHE_MAXSIZE:-8G}" || true
fi

configure_and_build() {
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
  # shellcheck disable=SC2086
  cmake --build "$build_dir" --target $targets -j "$jobs"
  python3 "$script_dir/check-test-results.py" inventory "$build_dir/tests" >/dev/null
}

instrumented_tree_ready() {
  [ -x "$build_dir/bin/FreeCADCmd" ] || return 1
  ldd "$build_dir/bin/FreeCADCmd" | grep -q "$instrumented_lib" || return 1
  for bin_name in $targets; do
    [ -x "$build_dir/tests/$bin_name" ] || return 1
  done
  ldd "$build_dir/tests/App_tests_run" | grep -q "$instrumented_lib"
}

build_or_reuse() {
  if ! command -v flock >/dev/null 2>&1; then
    echo "FATAL: flock is required so ASan and LSan do not configure one build together" >&2
    exit 1
  fi
  mkdir -p "$build_dir"
  lock="$build_dir/.build.lock"
  # ASan and LSan share this directory. The lock covers configure and compile
  # only, so the other workflow can run tests against the finished binaries.
  exec 9>>"$lock"
  flock 9
  # CI_COMMIT_SHA avoids git rev-parse. The Woodpecker checkout is owned by
  # another user, and rev-parse exits 128 on "dubious ownership".
  commit_sha="${CI_COMMIT_SHA:-}"
  if [ -z "$commit_sha" ]; then
    commit_sha=$(git -c safe.directory="$repo_root" -c safe.directory='*' -C "$repo_root" rev-parse HEAD)
  fi
  signature="$commit_sha $stamp_family $san_cmake_args"
  stamp="$build_dir/.freecad-sanitizer-stamp"
  if [ "$reuse" = 1 ] && [ -f "$stamp" ] && [ "$(cat "$stamp")" = "$signature" ] && instrumented_tree_ready; then
    echo "== Reusing $stamp_family build at $build_dir for $mode =="
  else
    configure_and_build
    if [ "$reuse" = 1 ]; then
      printf '%s\n' "$signature" >"$stamp"
    fi
  fi
  flock -u 9
}

targets=$(awk '!/^#/ && NF {printf "%s ", $0}' "$script_dir/debug-test-binaries.txt")
build_or_reuse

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
    echo "EXCLUSION: $bin_name is not a TSan target (Qt/Coin event-loop reports are not attributable to FreeCAD). The ASan, UBSan, and LSan workflows cover it."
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

require_instrumented_integration() {
  case "$build_dir" in
    /*) cmd="$build_dir/bin/FreeCADCmd" ;;
    *) cmd="$repo_root/$build_dir/bin/FreeCADCmd" ;;
  esac
  if [ ! -x "$cmd" ]; then
    echo "FATAL: $mode requires $cmd; refusing to skip instrumented integration" >&2
    exit 1
  fi
  if ! ldd "$cmd" | grep -q "$instrumented_lib"; then
    echo "FATAL: $cmd is not linked with $instrumented_lib" >&2
    exit 1
  fi
  echo "== [$mode] Python integration via instrumented FreeCADCmd =="
  FREECAD_CMD="$cmd" FREECAD_INTEGRATION_JOBS=1 \
    sh "$script_dir/freecad-integration-tests.sh"
}

native_filter() {
  bin_name=$1
  case "$mode" in
    asan|lsan)
      case "$bin_name" in
        Base_tests_run)
          # ASan intercepts the death-test SIGSEGV before the .fcrash handler.
          # The leak pass skips the whole fixture; the address pass skips the one case.
          if [ "$mode" = "lsan" ]; then
            printf '%s\n' "-CrashReporterTests.*"
          else
            printf '%s\n' "-CrashReporterTests.realCrashCapturesUsableFrames"
          fi
          ;;
        App_tests_run)
          # RLIMIT_AS is smaller than ASan shadow, so the worker cannot demonstrate OOM.
          printf '%s\n' "-GeometryProcessBackendTest.classifiesCrashOomTimeoutAndLostHeartbeat"
          ;;
        *) printf '%s\n' "*" ;;
      esac
      ;;
    *) printf '%s\n' "*" ;;
  esac
}

if [ "$mode" = "asan" ] || [ "$mode" = "ubsan" ] || [ "$mode" = "lsan" ]; then
  if [ "$mode" = "asan" ]; then
    sh "$script_dir/freecad-sanitizer-probes.sh"
  fi
  if [ "$mode" = "ubsan" ]; then
    export UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1:suppressions=$script_dir/sanitizers/ubsan.supp"
  fi
  if [ "$mode" = "asan" ] || [ "$mode" = "lsan" ]; then
    # allocator_may_return_null=1: intentional OOM tests must observe a null
    # allocation instead of aborting inside ASan.
    # allow_user_segv_handler=1:handle_segv=0: CrashReporter death tests need the
    # process signal handler. The one test that still dies inside ASan's SEGV
    # intercept is filtered above.
    leaks=0
    if [ "$mode" = "lsan" ]; then
      leaks=1
      export LSAN_OPTIONS="suppressions=$script_dir/sanitizers/lsan.supp:print_suppressions=0"
    fi
    export ASAN_OPTIONS="detect_leaks=${leaks}:halt_on_error=1:abort_on_error=0:allocator_may_return_null=1:allow_user_segv_handler=1:handle_segv=0"
  fi
  for bin_name in $targets; do
    run_checked_gtest "$bin_name" "$(native_filter "$bin_name")"
  done
  require_instrumented_integration
  echo "freecad-sanitizer-build-test ($mode): PASS"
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

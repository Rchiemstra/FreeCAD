#!/bin/sh
# Build or test one FreeCAD sanitizer variant.
#
#   SANITIZER_PHASE=build SANITIZER_MODE=asan   publish the address artifact
#   SANITIZER_PHASE=test  SANITIZER_MODE=asan   detect_leaks=0 against that artifact
#   SANITIZER_PHASE=test  SANITIZER_MODE=lsan   detect_leaks=1 against that artifact
#   SANITIZER_PHASE=build SANITIZER_MODE=ubsan  publish the UBSan artifact
#   SANITIZER_PHASE=test  SANITIZER_MODE=ubsan
#   SANITIZER_PHASE=build SANITIZER_MODE=tsan
#   SANITIZER_PHASE=test  SANITIZER_MODE=tsan
#
# Test jobs fetch the published artifact. They do not configure or compile.
set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo_root=$(CDPATH= cd -- "$script_dir/../.." && pwd)
cd "$repo_root"

mode="${SANITIZER_MODE:-}"
phase="${SANITIZER_PHASE:-}"
jobs="${FREECAD_BUILD_JOBS:-$(nproc)}"
results=""
build_dir=""
fetch_dir=""
variant=""
instrumented_lib=""
cache_restored=0
# shellcheck disable=SC1091
. "$script_dir/build-cache.sh"
# shellcheck disable=SC1091
. "$script_dir/build-jobs.sh"
case "$phase" in
  build|test) ;;
  *) echo "FATAL: SANITIZER_PHASE must be build or test" >&2; exit 2 ;;
esac
cleanup() {
  rc=$?
  trap - EXIT
  if [ "$phase" = test ] && [ -n "$results" ] && [ -d "$results" ]; then
    python3 "$script_dir/build_artifact.py" save-reports \
      --repo "$repo_root" --job "sanitizer-$mode" --source "$results" || true
  fi
  if [ -n "$results" ]; then
    rm -rf "$results"
  fi
  if [ -n "$fetch_dir" ]; then
    rm -rf "$fetch_dir"
  fi
  if [ "$cache_restored" = 1 ]; then
    # Also after a failed build: Ninja's log only lists finished outputs, so
    # the next pipeline still rebuilds whatever this one did not complete.
    python3 "$script_dir/build_cache.py" save --repo "$repo_root" --build-dir "$build_dir" || true
  fi
  exit "$rc"
}
trap cleanup EXIT

case "$mode" in
  asan|lsan)
    variant=address
    instrumented_lib="libasan.so"
    ;;
  ubsan)
    variant=ubsan
    instrumented_lib="libubsan.so"
    ;;
  tsan)
    variant=tsan
    instrumented_lib="libtsan.so"
    ;;
  *)
    echo "FATAL: unsupported SANITIZER_MODE='$mode' (expected asan, ubsan, lsan, or tsan)" >&2
    exit 2
    ;;
esac

# ThreadSanitizer accepts at most 28 random address bits here. With more, most
# programs stop at start, before their first test (#1085). run_checked_gtest turns the
# random layout off with setarch, but Docker's default profile refuses that
# call, so then the host setting decides.
check_tsan_address_layout() {
  if setarch "$(uname -m)" -R true 2>/dev/null; then
    return 0
  fi
  bits=$(cat "${FREECAD_MMAP_RND_BITS_FILE:-/proc/sys/vm/mmap_rnd_bits}" 2>/dev/null) || bits=""
  case "$bits" in
    ''|*[!0-9]*)
      echo "WARN: cannot read vm.mmap_rnd_bits; ThreadSanitizer needs 28 or less on the CI host" >&2
      ;;
    *)
      if [ "$bits" -gt 28 ]; then
        echo "FATAL: the CI host has vm.mmap_rnd_bits=$bits, but ThreadSanitizer programs only start with 28 or less" >&2
        echo "FATAL: run this on the host, not in the container: sudo sysctl -w vm.mmap_rnd_bits=28" >&2
        return 1
      fi
      ;;
  esac
}
if [ "$phase" = test ] && [ "$mode" = tsan ]; then
  check_tsan_address_layout
fi
build_dir="${FREECAD_SANITIZER_BUILD_DIR:-$repo_root/build/$variant}"
results=$(mktemp -d "/tmp/fc-${mode}.XXXXXX")

if [ -n "${CCACHE_DIR:-}" ]; then
  mkdir -p "$CCACHE_DIR"
  export CCACHE_BASEDIR="${CI_WORKSPACE:-$repo_root}"
  ccache -M "${CCACHE_MAXSIZE:-8G}" || true
fi

configure_and_build() {
  if build_cache_enabled; then
    build_cache_lock "$build_dir"
    python3 "$script_dir/build_cache.py" restore \
      --repo "$repo_root" \
      --variant "$variant" \
      --build-dir "$build_dir" \
      --key-part "$(python3 "$script_dir/build_artifact.py" options --variant "$variant")"
    cache_restored=1
  fi
  echo "== Configuring $mode in $build_dir =="
  # Use FreeCAD's standard module set at configure time so inter-module CMake
  # dependency checks (CheckInterModuleDependencies.cmake) always pass.
  # shellcheck disable=SC2086
  # shellcheck disable=SC2046
  cmake -S "$repo_root" -B "$build_dir" -G Ninja \
    $(python3 "$script_dir/build_artifact.py" options --variant "$variant")

  jobs=$(cap_build_jobs "$jobs")
  echo "== Building $variant inventory with -j $jobs =="
  # Build the default target, not only the test binaries. The instrumented
  # integration run (FreeCADCmd -t 0) imports every module's Python package,
  # and those are copied by custom targets such as AssemblyScripts. Pipeline
  # 1327 built only the test binaries and tsan failed with "module 'Assembly'
  # has no attribute 'createGroundedJoint'". The test binaries and
  # FreeCAD/FreeCADCmd are named as well so a missing one fails here, not at
  # publish (pipeline 1308).
  # shellcheck disable=SC2086
  cmake --build "$build_dir" --target all $targets FreeCADMain FreeCADMainCmd -j "$jobs"
  python3 "$script_dir/check-test-results.py" inventory "$build_dir/tests" >/dev/null
}

targets=$(awk '!/^#/ && NF {printf "%s ", $0}' "$script_dir/debug-test-binaries.txt")
if [ "$phase" = build ]; then
  if [ "$mode" = lsan ]; then
    echo "FATAL: LSan tests the address artifact and does not compile a second one" >&2
    exit 2
  fi
  build_started=$(date +%s)
  configure_and_build
  python3 "$script_dir/build_artifact.py" publish \
    --repo "$repo_root" \
    --variant "$variant" \
    --build-dir "$build_dir" \
    --required-list "$script_dir/debug-test-binaries.txt"
  echo "ARTIFACT build_seconds=$(( $(date +%s) - build_started ))"
  if [ -n "${CCACHE_DIR:-}" ]; then
    ccache -s || true
  fi
  echo "freecad-sanitizer-build ($variant): PASS"
  exit 0
fi

# shellcheck disable=SC1091
. "$script_dir/job-isolation.sh"
isolate_ci_job "$mode"
fetch_dir="$repo_root/build/fetched-${variant}-${mode}"
python3 "$script_dir/build_artifact.py" fetch \
  --repo "$repo_root" \
  --variant "$variant" \
  --dest "$fetch_dir" \
  --required-list "$script_dir/debug-test-binaries.txt"
build_dir=$fetch_dir
use_fetched_libraries "$build_dir"
test_started=$(date +%s)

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
  platform=xcb
  case "$bin_name" in
    # Same platforms as run-gtest.sh: this fixture models the offscreen
    # backend's two-pixel window frame. Xvfb has no window manager and so no
    # frame, which failed 6 docking tests under ASan in pipeline 1331.
    ViewDropDocking_tests_run) gui=1; platform=offscreen ;;
    *Gui*_tests_run) gui=1 ;;
  esac
  if [ "$gui" -eq 1 ] && [ "$mode" = "tsan" ]; then
    # Qt/Coin GUI loops report races whose stacks stay inside those libraries.
    # Suppressing every such frame would also hide FreeCAD races reached
    # through Qt. ASan+UBSan still executes this binary under Xvfb.
    echo "EXCLUSION: $bin_name is not a TSan target (Qt/Coin event-loop reports are not attributable to FreeCAD). The ASan, UBSan, and LSan workflows cover it."
    return 0
  fi
  rm -f "$xml" "$log"
  # A hang must end with a log that names the test. All binaries together take
  # about 20 minutes. TSan hung for three hours in pipeline 1368.
  set -- timeout -k 60 3600 "$exe" "--gtest_filter=$filter" "--gtest_output=xml:$xml"
  if [ "$repeat" -gt 1 ]; then
    set -- "$@" "--gtest_repeat=$repeat"
  fi
  if [ "$shuffle" -eq 1 ]; then
    set -- "$@" "--gtest_shuffle"
  fi
  echo "== [$mode] running $bin_name (filter=$filter repeat=$repeat) =="
  set +e
  if [ "$gui" -eq 1 ] && [ "$platform" = offscreen ]; then
    (cd "${TMPDIR:-/tmp}" && env QT_QPA_PLATFORM=offscreen "$@") >"$log" 2>&1
    rc=$?
  elif [ "$gui" -eq 1 ]; then
    # Same display contract as run-gtest.sh. Leaving QT_QPA_PLATFORM empty makes
    # BodyMaterialTest switch to offscreen, and those color assertions failed
    # under ASan on pipeline 1288 while the xcb debug run passed.
    (cd "${TMPDIR:-/tmp}" && env QT_QPA_PLATFORM=xcb xvfb-run -a -s "-screen 0 1024x768x24" "$@") >"$log" 2>&1
    rc=$?
  elif [ "$mode" = "tsan" ] && setarch "$(uname -m)" -R true 2>/dev/null; then
    (cd "${TMPDIR:-/tmp}" && setarch "$(uname -m)" -R "$@") >"$log" 2>&1
    rc=$?
  else
    (cd "${TMPDIR:-/tmp}" && "$@") >"$log" 2>&1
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
  FREECAD_CMD="$cmd" FREECAD_INTEGRATION_JOBS=1 FREECAD_TEST_TIME_SCALE="${FREECAD_TEST_TIME_SCALE:-4}" \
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
    # allow_user_segv_handler=1:handle_segv=0: as for ASan below, the CrashReporter
    # tests need FreeCAD's own SIGSEGV handler to run, not the sanitizer's.
    export UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1:allow_user_segv_handler=1:handle_segv=0:suppressions=$script_dir/sanitizers/ubsan.supp"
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
  echo "ARTIFACT test_seconds=$(( $(date +%s) - test_started ))"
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
  echo "ARTIFACT test_seconds=$(( $(date +%s) - test_started ))"
  echo "freecad-sanitizer-build-test (tsan): PASS"
fi

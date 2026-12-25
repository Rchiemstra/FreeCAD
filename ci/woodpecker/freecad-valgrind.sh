#!/bin/sh
# Non-sanitized Valgrind merge gate.
#
# VALGRIND_TOOL=memcheck  a FreeCAD smoke test, and the native test programs and
#                         FreeCAD scenarios of valgrind/scenarios.txt that cover
#                         what the pull request changes. Runs without a pull
#                         request, such as the weekly one, run all of them.
# VALGRIND_TOOL=helgrind  the concurrency manifest in valgrind/helgrind-targets.txt.
#
# VALGRIND_SCOPE=suites   with memcheck: instead the complete Python
#                         integration, GUI end-to-end and MCP suites. They need
#                         most of a day, so they have a schedule of their own.
#                         Every pull request runs them without Valgrind.
#
# Workers run isolated Valgrind processes. The pool size follows the CPU count
# and available memory; it does not drop tests. Reports are XML, one file per
# process id, and a missing or unfinished report fails the gate.
set -eu

tool="${VALGRIND_TOOL:-memcheck}"
case "$tool" in
  memcheck|helgrind) ;;
  *) echo "FATAL: VALGRIND_TOOL must be memcheck or helgrind" >&2; exit 2 ;;
esac
scope="${VALGRIND_SCOPE:-pull-request}"
case "$tool-$scope" in
  memcheck-pull-request|helgrind-pull-request) job="valgrind-$tool" ;;
  memcheck-suites) job="valgrind-$tool-suites" ;;
  *) echo "FATAL: VALGRIND_SCOPE=$scope is not defined for $tool" >&2; exit 2 ;;
esac

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo_root=$(CDPATH= cd -- "$script_dir/../.." && pwd)
cd "$repo_root"

if ! command -v valgrind >/dev/null 2>&1 || ! command -v g++ >/dev/null 2>&1; then
  # shellcheck disable=SC1091
  . "$script_dir/apt-update.sh"
  apt_update
  DEBIAN_FRONTEND=noninteractive apt-get install -y -qq --no-install-recommends valgrind g++ >/dev/null
fi

reports=$(mktemp -d "/tmp/fc-valgrind-$tool.XXXXXX")
build_dir=""
test_started=$(date +%s)
cleanup() {
  rc=$?
  trap - EXIT
  if [ -n "$reports" ] && [ -d "$reports" ]; then
    python3 "$script_dir/build_artifact.py" save-reports \
      --repo "$repo_root" --job "$job" --source "$reports" || true
  fi
  if [ "${FREECAD_VALGRIND_KEEP_REPORTS:-0}" != 1 ]; then
    rm -rf "$reports"
    # The fetched copy of the debug artifact; the store keeps the original.
    if [ -n "$build_dir" ]; then
      rm -rf "$build_dir"
    fi
  else
    echo "valgrind reports kept at $reports"
  fi
  exit "$rc"
}
trap cleanup EXIT

# One worker per 3 GB that the container may use. Seven workers in an 8 GiB
# container needed up to 2.8 GB each, swapped, and one was OOM-killed (pipeline
# 1368). Counted before the fetch, whose page cache counts as used memory.
# shellcheck disable=SC1091
. "$script_dir/build-jobs.sh"
slots=${VALGRIND_JOBS:-$(FREECAD_BUILD_JOB_KB=3000000 cap_build_jobs "$(nproc)")}
echo "== [$tool] workers=$slots =="

supp="$script_dir/valgrind/$tool.supp"
common_flags="--tool=$tool --xml=yes --num-callers=40 --suppressions=$supp"
child_flags="--trace-children=yes"
# Environment for the Valgrind process; `env` with nothing set is a no-op.
preload=""
# How a GUI target starts. The test binaries choose offscreen themselves when
# QT_QPA_PLATFORM is unset.
gui_launch='env QT_QPA_PLATFORM=xcb xvfb-run -a -s "-screen 0 1024x768x24"'
# ViewDropDocking models the offscreen backend's two-pixel window frame, as in
# run-gtest.sh. Xvfb has no window manager and so no frame.
dock_launch="env QT_QPA_PLATFORM=offscreen"
# Valgrind runs one thread at a time. Without fair scheduling a thread that
# polls in a loop keeps the CPU, and its peer never runs: 0 of 50 polls under
# Helgrind, and App_tests_run hung 3 h 20 min under memcheck in pipeline 1328
# (DocumentTest.concurrentTransactionHistoryReadsDuringUndoRedo).
common_flags="$common_flags --fair-sched=yes"
if [ "$tool" = "memcheck" ]; then
  # No --error-exitcode: with --trace-children it also replaces the exit code
  # of every child, and tests that check the code of a process they start then
  # fail with "99 != 0". The XML reports decide instead. run-one and the
  # inventories read those of all processes and fail on every counted error.
  # Possibly lost blocks are in the reports but do not fail the gate; the last
  # inventory compares them with valgrind/possibly-lost-baseline.txt. Still
  # reachable blocks stay out: they made up most of a 240 MB GUI report.
  common_flags="$common_flags --leak-check=full --show-leak-kinds=definite,indirect,possible --errors-for-leak-kinds=definite,indirect --track-origins=yes"
  # The first two children exist to crash, hang or be killed, so their reports
  # would always be unfinished. They check the parent, which stays traced, as
  # does the real FreeCADCmd worker. The X server that WslgMenuTest starts
  # through xvfb-run is killed the same way, while its xkbcomp still runs. The
  # test program that xvfb-run starts stays traced.
  child_flags="$child_flags '--trace-children-skip=*/GeometryProcessTestWorker*,*/Xvfb'"
  child_flags="$child_flags '--trace-children-skip-by-arg=--isolated-mode=harness_timeout_probe'"
  # A forked child holds a copy of the heap, but not the threads that own parts
  # of it, so its leak check reports blocks that the parent still uses. A child
  # that execs a program Valgrind does not trace leaves an unfinished report.
  # Silent children write nothing until they exec a traced program, which then
  # writes its own report. Cost: errors in the four writer processes of
  # DocumentFileWriter.cpp and the one of Parameter.cpp, which fork and never
  # exec, are not reported.
  child_flags="$child_flags --child-silent-after-fork=yes"
  # Deadlines that only a hang should reach. App_tests_run alone takes 14 to
  # 20 s to run one isolated test here, and over a minute on a busy machine. A
  # geometry worker sends its first heartbeat after loading the debug
  # information of every library, which took longer than the 40 s that a factor
  # of 20 allows. A hang is still caught, only later. Tests wait for the worker,
  # so both factors are the same.
  export FREECAD_TEST_TIME_SCALE=60
  export FREECAD_GEOMETRY_WORKER_TIME_SCALE=60
  # Qt compiles regular expressions to machine code that reads its input in
  # blocks, past both ends. Memcheck reports that as uninitialised values and
  # invalid reads, with no symbol to name in a suppression. Qt's interpreter
  # gives the same matches.
  export QT_ENABLE_REGEXP_JIT=0
  # The hash function that Qt uses with a random seed reads the last bytes of a
  # string in a block of 16, past the end of the buffer. Qt checks that the block
  # does not cross a memory page, so that is safe, but memcheck reports an invalid
  # read. With seed 0 Qt uses its ordinary hash function.
  export QT_HASH_SEED=0
  # Names the functions of a library that is unloaded before the leak check, such
  # as the OpenGL driver. Without it those frames are empty.
  common_flags="$common_flags --keep-debuginfo=yes"
else
  common_flags="$common_flags --error-exitcode=99"
  # Allow test hang deadlines for the slowdown under Helgrind.
  export FREECAD_TEST_TIME_SCALE=60
  # The isolated recompute venue starts tests/FreeCADCmd and waits 30 s for
  # its heartbeat, which never arrives under Helgrind. The child runs
  # natively here; memcheck still traces it.
  child_flags="$child_flags '--trace-children-skip=*/FreeCADCmd'"
  # Between fork and that skipped exec the child is still under Helgrind. It
  # opened its own XML and the exec cut it off unfinished, which the checker
  # reports as FATAL. A silent child writes nothing until it execs a traced
  # program. Cost: code a child runs after fork without exec is not checked.
  child_flags="$child_flags --child-silent-after-fork=yes"
  # The debug build and this job use the same pinned CI image, including its
  # Python headers and library. The shim checks the runtime version as well.
  # Acquire/release annotations for libatomic calls; see the file header.
  python_includes=$(python3.12-config --includes)
  # shellcheck disable=SC2086
  gcc -O2 -fPIC -shared -Wall -Wextra -Werror -o "$reports/hgatomic.so" \
    $python_includes "$script_dir/valgrind/hgatomic.c" -ldl
  preload="LD_PRELOAD=$reports/hgatomic.so"
  # Qt's own locks are futexes that Helgrind cannot see, so every thread Qt
  # starts for itself produced Qt-internal races: the xcb event reader and the
  # AT-SPI D-Bus thread under Xvfb, and the image thread pool that SVG icon
  # rendering uses (319 races in GuiShutdown_tests_run, no FreeCAD thread in
  # any of them). GUI targets therefore run offscreen without the GUI thread
  # pool, and Qt starts no thread of its own. That removes those threads
  # instead of suppressing their reports: any thread FreeCAD starts is still
  # checked.
  gui_launch="env QT_QPA_PLATFORM=offscreen QT_NO_GUI_THREADPOOL=1"
  dock_launch=$gui_launch
fi

# run_control NAME DEFECT: DEFECT "clean" must report nothing; any other value
# is passed to the control as DEFECT and must report the tool's defect kind.
run_control() {
  name=$1
  defect=$2
  src="$script_dir/valgrind/controls/${tool}_control.cpp"
  bin="$reports/$name"
  if [ "$tool" = "helgrind" ]; then
    # Built like the debug artifact, so the atomic cases go through the shim.
    g++ -std=c++20 -g -O0 -pthread -fno-inline-atomics -o "$bin" "$src" -latomic
  else
    g++ -g -O0 -pthread -o "$bin" "$src"
  fi
  # shellcheck disable=SC2086
  if [ "$defect" = clean ]; then
    env $preload valgrind $common_flags "--xml-file=$reports/control-$name.%p.xml" "$bin"
    python3 "$script_dir/check-valgrind-results.py" control \
      --xml "$reports/control-$name."*.xml --expect-clean
  else
    env $preload DEFECT="$defect" valgrind $common_flags \
      "--xml-file=$reports/control-$name.%p.xml" "$bin" || true
    kind=Leak_DefinitelyLost
    if [ "$tool" = "helgrind" ]; then
      kind=Race
    fi
    python3 "$script_dir/check-valgrind-results.py" control \
      --xml "$reports/control-$name."*.xml --expect-kind "$kind"
  fi
}

echo "== [$tool] positive control =="
run_control clean clean
echo "== [$tool] negative control =="
if [ "$tool" = "helgrind" ]; then
  # An unlocked write, and a payload published with relaxed atomics: the
  # second proves the shim adds no edge that relaxed order does not give.
  run_control defect-lock lock
  run_control defect-relaxed relaxed
else
  run_control defect 1
fi

# shellcheck disable=SC1091
. "$script_dir/job-isolation.sh"
isolate_ci_job "$job"
build_dir="$repo_root/build/fetched-debug-$job"
python3 "$script_dir/build_artifact.py" fetch \
  --repo "$repo_root" \
  --variant debug \
  --dest "$build_dir" \
  --required-list "$script_dir/debug-test-binaries.txt"
use_fetched_libraries "$build_dir"
case "$build_dir" in
  "${FREECAD_ARTIFACT_ROOT:-/nonexistent}"|"${FREECAD_ARTIFACT_ROOT:-/nonexistent}"/*)
    echo "FATAL: refusing to test inside the shared artifact store" >&2
    exit 1
    ;;
esac
python3 "$script_dir/check-test-results.py" inventory "$build_dir/tests" >/dev/null

cat > "$reports/run-one" << EOF
#!/bin/sh
set -eu
name=\$1
filter=\$2
exe="$build_dir/tests/\$name"
log="$reports/\$name.log"
gtest="$reports/\$name.gtest.xml"
if [ ! -x "\$exe" ]; then
  echo "FATAL: missing \$exe" >&2
  exit 1
fi
if ldd "\$exe" | grep -E 'libasan|libtsan' >/dev/null; then
  echo "FATAL: \$exe is sanitized; Valgrind requires a normal debug build" >&2
  exit 1
fi
# The positional parameters now hold the launcher (none for App targets).
case "\$name" in
  ViewDropDocking_tests_run) set -- $dock_launch ;;
  *Gui*_tests_run) set -- $gui_launch ;;
  *) set -- ;;
esac
rm -f "\$log" "\$gtest"
set +e
# A hang must end with a log that names the test. The slowest binary (Part)
# takes about 95 minutes under memcheck.
(cd "\${TMPDIR:-/tmp}" && timeout -k 60 14400 "\$@" env $preload valgrind $common_flags $child_flags "--xml-file=$reports/\$name.%p.xml" \\
  "\$exe" "--gtest_filter=\$filter" "--gtest_output=xml:\$gtest") >"\$log" 2>&1
rc=\$?
set -e
report_rc=0
if [ "$tool" = "memcheck" ]; then
  printf '%s\n' "\$name" > "$reports/\$name.expect"
  python3 "$script_dir/check-valgrind-results.py" inventory \\
    --tool memcheck --build-dir "$build_dir" --reports "$reports" --expect "$reports/\$name.expect" || report_rc=1
fi
if [ "\$rc" -ne 0 ] || [ "\$report_rc" -ne 0 ]; then
  tail -n 40 "\$log" >&2 || true
  python3 "$script_dir/check-valgrind-results.py" summarize \\
    --build-dir "$build_dir" --reports "$reports" --name "\$name" --limit 6 || true
fi
python3 "$script_dir/check-test-results.py" gtest \\
  --binary "\$name" --filter="\$filter" --exit-code "\$rc" --log "\$log" "\$gtest"
exit "\$report_rc"
EOF
chmod +x "$reports/run-one"

# FreeCAD itself starts through launchers, so the scripts of the normal jobs run
# unchanged. The binaries stay in place: FreeCAD finds its worker next to them,
# and Valgrind follows that child by itself. VALGRIND_REPORT names the reports.
launch_dir="$reports/launch"
mkdir -p "$launch_dir/bin"
for program in FreeCADCmd FreeCAD; do
  if [ ! -x "$build_dir/bin/$program" ]; then
    echo "FATAL: missing $build_dir/bin/$program" >&2
    exit 1
  fi
  cat > "$launch_dir/bin/$program" << EOF
#!/bin/sh
exec valgrind $common_flags $child_flags "--xml-file=$reports/\${VALGRIND_REPORT:-$program}.%p.xml" "$build_dir/bin/$program" "\$@"
EOF
  chmod +x "$launch_dir/bin/$program"
done

expect="$reports/expect.txt"
: > "$expect"

# A pool of $slots workers: launch takes a token from the pipe and the worker
# puts it back. The pipe has no name once it is open, so nothing can block on it.
pids=""
mkfifo "$reports/tokens"
exec 9<> "$reports/tokens"
rm "$reports/tokens"
slot=0
while [ "$slot" -lt "$slots" ]; do
  echo >&9
  slot=$((slot + 1))
done
launch() {
  read -r _ <&9
  (
    rc=0
    "$@" 9>&- || rc=$?
    echo >&9
    [ "$rc" -eq 0 ] || echo "FATAL: exit $rc from: $*" >&2
    exit "$rc"
  ) &
  pids="$pids $!"
}
reap() {
  pool_rc=0
  for pid in $pids; do
    wait "$pid" || pool_rc=1
  done
  pids=""
}

if [ "$tool" = "helgrind" ]; then
  plan="$script_dir/valgrind/helgrind-targets.txt"
  python3 "$script_dir/check-valgrind-results.py" helgrind-targets \
    --manifest "$plan" > "$reports/helgrind-plan.txt"
  while IFS=$(printf '\t') read -r name filter reason; do
    case "$name" in ''|\#*) continue ;; esac
    printf '%s\n' "$name" >> "$expect"
    echo "== [helgrind] $name ($reason) =="
    launch "$reports/run-one" "$name" "$filter"
  done < "$plan"
  reap
  python3 "$script_dir/check-valgrind-results.py" inventory \
    --tool helgrind --reports "$reports" --expect "$expect" || pool_rc=1
elif [ "$scope" = "pull-request" ]; then
  export VALGRIND_REPORTS="$reports"
  export VALGRIND_LAUNCH="$launch_dir"
  export VALGRIND_BUILD_DIR="$build_dir"
  # Only a pull request may leave something out. Other events can also carry a
  # branch name, and must run everything.
  case "${CI_PIPELINE_EVENT:-}" in
    pull_request*) target="${CI_COMMIT_TARGET_BRANCH:-}" ;;
    *) target="" ;;
  esac
  python3 "$script_dir/valgrind_scenarios.py" --repo "$repo_root" \
    --manifest "$script_dir/valgrind/scenarios.txt" \
    --target "$target" > "$reports/memcheck-plan.txt"
  while IFS=$(printf '\t') read -r name kind tests; do
    printf '%s\n' "$name" >> "$expect"
    echo "== [memcheck] $name ($kind): $tests =="
    case "$kind" in
      native) launch "$reports/run-one" "$name" "$tests" ;;
      *) launch sh "$script_dir/valgrind-scenario.sh" "$name" "$kind" "$tests" ;;
    esac
  done < "$reports/memcheck-plan.txt"
  reap
  python3 "$script_dir/check-valgrind-results.py" inventory \
    --tool memcheck --build-dir "$build_dir" --reports "$reports" --expect "$expect" \
    --possibly-lost-baseline "$script_dir/valgrind/possibly-lost-baseline.txt" || pool_rc=1
else
  # One suite after the other, each with its own report name. A failed suite
  # does not stop the next one. The time limits are those of the normal jobs
  # times the slowdown of FreeCAD under memcheck, which is 10 to 40.
  suite_jobs=$slots
  if [ "$suite_jobs" -gt 4 ]; then
    suite_jobs=4
  fi
  export CI_WORKSPACE="$repo_root"
  export FREECAD_BUILD_DIR="$launch_dir"
  export FREECAD_CMD="$launch_dir/bin/FreeCADCmd"
  export FREECAD_MCP_ISOLATED_FREECAD="$launch_dir/bin/FreeCAD"
  export FREECAD_INTEGRATION_JOBS="${FREECAD_INTEGRATION_JOBS:-$suite_jobs}"
  export FREECAD_INTEGRATION_TEST_TIMEOUT="${FREECAD_INTEGRATION_TEST_TIMEOUT:-43200}"
  export FREECAD_GUI_TEST_JOBS="${FREECAD_GUI_TEST_JOBS:-$suite_jobs}"
  export FREECAD_GUI_TEST_STALL_TIMEOUT="${FREECAD_GUI_TEST_STALL_TIMEOUT:-10800}"
  export FREECAD_GUI_TEST_MODULE_TIMEOUT="${FREECAD_GUI_TEST_MODULE_TIMEOUT:-43200}"
  export MARKER=core
  pool_rc=0
  run_suite() {
    suite=$1
    shift
    printf '%s\n' "$suite" >> "$expect"
    echo "== [memcheck] suite $suite =="
    suite_started=$(date +%s)
    suite_rc=0
    VALGRIND_REPORT="$suite" nice -n 10 sh "$@" || suite_rc=$?
    echo "suite $suite: exit=$suite_rc seconds=$(( $(date +%s) - suite_started ))"
    [ "$suite_rc" -eq 0 ] || pool_rc=1
  }
  run_suite integration "$script_dir/freecad-integration-tests.sh"
  run_suite mcp-core "$script_dir/freecad-mcp-freecad-tests.sh"
  run_suite mcp-live-gui "$script_dir/freecad-mcp-live-gui.sh"
  # The longest one last: if the pipeline limit cuts it off, the others are done.
  run_suite gui "$script_dir/freecad-e2e.sh"
  python3 "$script_dir/check-valgrind-results.py" inventory \
    --tool memcheck --build-dir "$build_dir" --reports "$reports" --expect "$expect" \
    --possibly-lost-baseline "$script_dir/valgrind/possibly-lost-baseline.txt" || pool_rc=1
fi

if [ "$pool_rc" -ne 0 ]; then
  echo "FATAL: Valgrind found errors or a test failed" >&2
  python3 "$script_dir/check-valgrind-results.py" summarize \
    --build-dir "$build_dir" --reports "$reports" --limit 12 || true
  exit 1
fi
echo "ARTIFACT test_seconds=$(( $(date +%s) - test_started ))"
echo "freecad-valgrind ($job): PASS"

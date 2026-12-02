#!/bin/sh
# Non-sanitized Valgrind merge gate.
#
# VALGRIND_TOOL=memcheck  every native test binary, then Python integration,
#                         GUI end-to-end, and the MCP tests that launch FreeCAD.
# VALGRIND_TOOL=helgrind  the concurrency manifest in valgrind/helgrind-targets.txt.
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
      --repo "$repo_root" --job "valgrind-$tool" --source "$reports" || true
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

jobs=$(nproc)
available_kb=$(awk '/MemAvailable/ {print $2}' /proc/meminfo 2>/dev/null || echo 0)
slots=$((available_kb / 3000000))
if [ "$slots" -lt 1 ]; then
  slots=1
fi
if [ "$slots" -gt "$jobs" ]; then
  slots=$jobs
fi
if [ -n "${VALGRIND_JOBS:-}" ]; then
  slots=$VALGRIND_JOBS
fi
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
  common_flags="$common_flags --leak-check=full --show-leak-kinds=all --errors-for-leak-kinds=definite,indirect,possible --track-origins=yes"
  # These two children exist to crash, hang or be killed, so their reports
  # would always be unfinished. They check the parent, which stays traced, as
  # does the real FreeCADCmd worker.
  child_flags="$child_flags '--trace-children-skip=*/GeometryProcessTestWorker*'"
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
  # 20 s to run one isolated test here, and over a minute on a busy machine.
  # A hang is still caught, only later.
  export FREECAD_TEST_TIME_SCALE=20
  export FREECAD_GEOMETRY_WORKER_TIME_SCALE=20
  # Qt compiles regular expressions to machine code that reads its input in
  # blocks, past both ends. Memcheck reports that as uninitialised values and
  # invalid reads, with no symbol to name in a suppression. Qt's interpreter
  # gives the same matches.
  export QT_ENABLE_REGEXP_JIT=0
else
  common_flags="$common_flags --error-exitcode=99"
  # The isolated recompute venue starts tests/FreeCADCmd and waits 30 s for
  # its heartbeat, which never arrives under Helgrind. The child runs
  # natively here; memcheck still traces it.
  child_flags="$child_flags '--trace-children-skip=*/FreeCADCmd'"
  # Between fork and that skipped exec the child is still under Helgrind. It
  # opened its own XML and the exec cut it off unfinished, which the checker
  # reports as FATAL. A silent child writes nothing until it execs a traced
  # program. Cost: code a child runs after fork without exec is not checked.
  child_flags="$child_flags --child-silent-after-fork=yes"
  # Acquire/release annotations for libatomic calls; see the file header.
  gcc -O2 -fPIC -shared -Wall -Wextra -Werror -o "$reports/hgatomic.so" \
    "$script_dir/valgrind/hgatomic.c"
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
isolate_ci_job "valgrind-$tool"
build_dir="$repo_root/build/fetched-debug-$tool"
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
targets=$(awk '!/^#/ && NF {printf "%s ", $0}' "$script_dir/debug-test-binaries.txt")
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
(cd "\${TMPDIR:-/tmp}" && "\$@" env $preload valgrind $common_flags $child_flags "--xml-file=$reports/\$name.%p.xml" \\
  "\$exe" "--gtest_filter=\$filter" "--gtest_output=xml:\$gtest") >"\$log" 2>&1
rc=\$?
set -e
report_rc=0
if [ "$tool" = "memcheck" ]; then
  printf '%s\n' "\$name" > "$reports/\$name.expect"
  python3 "$script_dir/check-valgrind-results.py" inventory \\
    --tool memcheck --reports "$reports" --expect "$reports/\$name.expect" || report_rc=1
fi
if [ "\$rc" -ne 0 ] || [ "\$report_rc" -ne 0 ]; then
  tail -n 40 "\$log" >&2 || true
  python3 "$script_dir/check-valgrind-results.py" summarize \\
    --reports "$reports" --name "\$name" --limit 6 || true
fi
python3 "$script_dir/check-test-results.py" gtest \\
  --binary "\$name" --filter="\$filter" --exit-code "\$rc" --log "\$log" "\$gtest"
exit "\$report_rc"
EOF
chmod +x "$reports/run-one"

expect="$reports/expect.txt"
: > "$expect"
if [ "$tool" = "helgrind" ]; then
  python3 "$script_dir/check-valgrind-results.py" helgrind-targets \
    --manifest "$script_dir/valgrind/helgrind-targets.txt" > "$reports/helgrind-plan.txt"
  plan="$script_dir/valgrind/helgrind-targets.txt"
else
  plan=""
  for name in $targets; do
    printf '%s\n' "$name" >> "$expect"
  done
fi

pids=""
reap() {
  pool_rc=0
  for pid in $pids; do
    if ! wait "$pid"; then
      pool_rc=1
    fi
  done
  pids=""
  if [ "$pool_rc" -ne 0 ]; then
    echo "FATAL: a Valgrind test process failed" >&2
    python3 "$script_dir/check-valgrind-results.py" summarize \
      --reports "$reports" --limit 12 || true
    exit 1
  fi
}
launch() {
  "$@" &
  pids="$pids $!"
  count=0
  for pid in $pids; do
    count=$((count + 1))
  done
  if [ "$count" -ge "$slots" ]; then
    reap
  fi
}
if [ "$tool" = "helgrind" ]; then
  while IFS=$(printf '\t') read -r name filter reason; do
    case "$name" in ''|\#*) continue ;; esac
    printf '%s\n' "$name" >> "$expect"
    echo "== [helgrind] $name ($reason) =="
    launch "$reports/run-one" "$name" "$filter"
  done < "$plan"
else
  for name in $targets; do
    filter='*'
    case "$name" in
      Base_tests_run)
        # The test raises SIGSEGV on purpose so the crash reporter can write
        # .fcrash. Memcheck reports that access; it is not a product defect.
        filter='-CrashReporterTests.realCrashCapturesUsableFrames'
        ;;
    esac
    echo "== [memcheck] $name =="
    launch "$reports/run-one" "$name" "$filter"
  done
fi
reap

python3 "$script_dir/check-valgrind-results.py" inventory \
  --tool "$tool" --reports "$reports" --expect "$expect"

if [ "$tool" != "memcheck" ]; then
  echo "ARTIFACT test_seconds=$(( $(date +%s) - test_started ))"
  echo "freecad-valgrind ($tool): PASS"
  exit 0
fi

wrap_binary() {
  case "$build_dir" in
    "${FREECAD_ARTIFACT_ROOT:-/nonexistent}"|"${FREECAD_ARTIFACT_ROOT:-/nonexistent}"/*)
      echo "FATAL: refusing to wrap a binary in the shared artifact" >&2
      exit 1
      ;;
  esac
  path="$build_dir/bin/$1"
  if [ ! -x "$path" ] || [ -f "$path.unwrapped" ]; then
    echo "FATAL: cannot wrap $path" >&2
    exit 1
  fi
  # The wrapper replaces the private extract only. The published artifact stays intact.
  mv "$path" "$path.unwrapped"
  cat > "$path" << EOF
#!/bin/sh
exec valgrind $common_flags --trace-children=yes --xml-file=$reports/$1.%p.xml "$path.unwrapped" "\$@"
EOF
  chmod +x "$path"
}

echo "== [memcheck] Python integration, GUI, and MCP tests that launch FreeCAD =="
wrap_binary FreeCADCmd
wrap_binary FreeCAD
export CI_WORKSPACE="$repo_root"
export FREECAD_BUILD_DIR="$build_dir"
export FREECAD_CMD="$build_dir/bin/FreeCADCmd"
export FREECAD_MCP_ISOLATED_FREECAD="$build_dir/bin/FreeCAD"
export FREECAD_INTEGRATION_JOBS="${FREECAD_INTEGRATION_JOBS:-2}"
sh "$script_dir/freecad-integration-tests.sh"
export FREECAD_GUI_TEST_JOBS="${FREECAD_GUI_TEST_JOBS:-2}"
sh "$script_dir/freecad-e2e.sh"
export MARKER=core
sh "$script_dir/freecad-mcp-freecad-tests.sh"
sh "$script_dir/freecad-mcp-live-gui.sh"

python3 - << PY
from pathlib import Path
import sys
reports = Path("$reports")
names = ("FreeCADCmd", "FreeCAD")
missing = [name for name in names if not list(reports.glob(name + ".*.xml"))]
if missing:
    print("FATAL: wrapped FreeCAD runs produced no Valgrind report for " + ", ".join(missing), file=sys.stderr)
    sys.exit(1)
expect = reports / "wrapped.txt"
expect.write_text("\\n".join(names) + "\\n", encoding="utf-8")
PY
python3 "$script_dir/check-valgrind-results.py" inventory \
  --tool memcheck --reports "$reports" --expect "$reports/wrapped.txt"
echo "ARTIFACT test_seconds=$(( $(date +%s) - test_started ))"
echo "freecad-valgrind (memcheck): PASS"

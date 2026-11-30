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
# Not build/debug. This pipeline shares one workspace with the debug, ASan,
# and TSan builds, and Memcheck and Helgrind run at the same time.
build_dir="${FREECAD_VALGRIND_BUILD_DIR:-build/valgrind-$tool}"
jobs="${FREECAD_BUILD_JOBS:-$(nproc)}"
cleanup() {
  rc=$?
  trap - EXIT
  if [ "${FREECAD_VALGRIND_KEEP_REPORTS:-0}" != 1 ]; then
    rm -rf "$reports"
  else
    echo "valgrind reports kept at $reports"
  fi
  exit "$rc"
}
trap cleanup EXIT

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
echo "== [$tool] workers=$slots build=$build_dir =="

supp="$script_dir/valgrind/$tool.supp"
common_flags="--tool=$tool --error-exitcode=99 --xml=yes --num-callers=40 --suppressions=$supp"
if [ "$tool" = "memcheck" ]; then
  common_flags="$common_flags --leak-check=full --show-leak-kinds=all --errors-for-leak-kinds=definite,indirect,possible --track-origins=yes"
fi

run_control() {
  name=$1
  expect=$2
  src="$script_dir/valgrind/controls/${tool}_control.cpp"
  bin="$reports/$name"
  g++ -g -O0 -pthread -o "$bin" "$src"
  # shellcheck disable=SC2086
  if [ "$expect" = clean ]; then
    valgrind $common_flags "--xml-file=$reports/control-$name.%p.xml" "$bin"
    python3 "$script_dir/check-valgrind-results.py" control \
      --xml "$reports/control-$name."*.xml --expect-clean
  else
    DEFECT=1 valgrind $common_flags "--xml-file=$reports/control-$name.%p.xml" "$bin" || true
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
run_control defect defect

sh "$script_dir/apply-coin-path-patch.sh"
echo "== [$tool] configuring $build_dir =="
# shellcheck disable=SC2086
cmake -S "$repo_root" -B "$build_dir" -G Ninja \
  -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_C_COMPILER=/usr/bin/gcc \
  -DCMAKE_CXX_COMPILER=/usr/bin/g++ \
  -DCMAKE_C_COMPILER_LAUNCHER=ccache \
  -DCMAKE_CXX_COMPILER_LAUNCHER=ccache \
  -DFREECAD_USE_PCH=OFF \
  -DFREECAD_VERSION_INCLUDE_GIT=OFF \
  -DENABLE_DEVELOPER_TESTS=ON
targets=$(awk '!/^#/ && NF {printf "%s ", $0}' "$script_dir/debug-test-binaries.txt")
echo "== [$tool] building inventory =="
# FreeCAD and FreeCADCmd are the installed binary names. The Ninja targets
# are FreeCADMain and FreeCADMainCmd.
# shellcheck disable=SC2086
cmake --build "$build_dir" --target $targets FreeCADMain FreeCADMainCmd -j "$jobs"
python3 "$script_dir/check-test-results.py" inventory "$build_dir/tests" >/dev/null

cat > "$reports/run-one" << EOF
#!/bin/sh
set -eu
name=\$1
filter=\$2
exe="$repo_root/$build_dir/tests/\$name"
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
gui=0
case "\$name" in
  *Gui*_tests_run|ViewDropDocking_tests_run) gui=1 ;;
esac
rm -f "\$log" "\$gtest"
set +e
if [ "\$gui" -eq 1 ]; then
  (cd /tmp && env QT_QPA_PLATFORM=xcb xvfb-run -a -s "-screen 0 1024x768x24" \\
    valgrind $common_flags --trace-children=yes "--xml-file=$reports/\$name.%p.xml" \\
    "\$exe" "--gtest_filter=\$filter" "--gtest_output=xml:\$gtest") >"\$log" 2>&1
else
  (cd /tmp && valgrind $common_flags --trace-children=yes "--xml-file=$reports/\$name.%p.xml" \\
    "\$exe" "--gtest_filter=\$filter" "--gtest_output=xml:\$gtest") >"\$log" 2>&1
fi
rc=\$?
set -e
if [ "\$rc" -ne 0 ]; then
  tail -n 40 "\$log" >&2 || true
  python3 "$script_dir/check-valgrind-results.py" summarize \\
    --reports "$reports" --name "\$name" --limit 6 || true
fi
python3 "$script_dir/check-test-results.py" gtest \\
  --binary "\$name" --filter="\$filter" --exit-code "\$rc" --log "\$log" "\$gtest"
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
  echo "freecad-valgrind ($tool): PASS"
  exit 0
fi

wrap_binary() {
  path="$repo_root/$build_dir/bin/$1"
  if [ ! -x "$path" ] || [ -f "$path.unwrapped" ]; then
    echo "FATAL: cannot wrap $path" >&2
    exit 1
  fi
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
export FREECAD_CMD="$repo_root/$build_dir/bin/FreeCADCmd"
export FREECAD_MCP_ISOLATED_FREECAD="$repo_root/$build_dir/bin/FreeCAD"
export LD_LIBRARY_PATH="$repo_root/$build_dir/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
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
echo "freecad-valgrind (memcheck): PASS"

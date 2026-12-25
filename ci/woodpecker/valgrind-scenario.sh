#!/bin/sh
# Run one Memcheck scenario of freecad-valgrind.sh: valgrind-scenario.sh NAME KIND TESTS
#
#   KIND  cmd  TESTS are unittest names that run in FreeCADCmd
#         gui  TESTS are unittest names that run in FreeCAD under Xvfb
#         mcp  TESTS are pytest paths below tools/mcp/freecad-mcp
#
# VALGRIND_REPORTS is the report directory of the gate and VALGRIND_LAUNCH the
# directory with the bin/FreeCADCmd and bin/FreeCAD launchers.
# VALGRIND_BUILD_DIR identifies the build whose executable reports are counted.
set -eu

name=$1
kind=$2
tests=$3
script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo_root=$(CDPATH= cd -- "$script_dir/../.." && pwd)
cd "$repo_root"

log="$VALGRIND_REPORTS/$name.log"
export VALGRIND_REPORT="$name"
export PYTHONUNBUFFERED=1
# shellcheck disable=SC1091
. "$script_dir/job-isolation.sh"
isolate_ci_job "valgrind-$name" >/dev/null

started=$(date +%s)
rc=0
case "$kind" in
  cmd|gui)
    set -- -P "$script_dir/valgrind/smoke"
    for test in $tests; do
      set -- "$@" -t "$test"
    done
    if [ "$kind" = cmd ]; then
      "$VALGRIND_LAUNCH/bin/FreeCADCmd" "$@" >"$log" 2>&1 </dev/null || rc=$?
    else
      QT_QPA_PLATFORM=xcb xvfb-run -a -s "-screen 0 1024x768x24" \
        "$VALGRIND_LAUNCH/bin/FreeCAD" "$@" >"$log" 2>&1 </dev/null || rc=$?
    fi
    python3 "$script_dir/check-test-results.py" integration --exit-code "$rc" "$log" || rc=$?
    ;;
  mcp)
    # The MCP script takes a missing FreeCADCmd as "nothing to test". It fails
    # by itself when no test ran or one was skipped.
    test -x "$VALGRIND_LAUNCH/bin/FreeCADCmd"
    env CI_WORKSPACE="$repo_root" MARKER=core TEST_RUN_ID="$name" PYTEST_ADDOPTS="$tests" \
      FREECAD_CMD="$VALGRIND_LAUNCH/bin/FreeCADCmd" FREECAD_MCP_REQUIRE_NATIVE_COLLABORATION=1 \
      sh "$script_dir/freecad-mcp-freecad-tests.sh" >"$log" 2>&1 || rc=$?
    ;;
  *)
    echo "FATAL: scenario $name has the unknown kind '$kind'" >&2
    exit 2
    ;;
esac

printf '%s\n' "$name" > "$VALGRIND_REPORTS/$name.expect"
python3 "$script_dir/check-valgrind-results.py" inventory --tool memcheck \
  --build-dir "$VALGRIND_BUILD_DIR" --reports "$VALGRIND_REPORTS" \
  --expect "$VALGRIND_REPORTS/$name.expect" || rc=1
if [ "$rc" -ne 0 ]; then
  tail -n 40 "$log" >&2 || true
  python3 "$script_dir/check-valgrind-results.py" summarize \
    --build-dir "$VALGRIND_BUILD_DIR" --reports "$VALGRIND_REPORTS" --name "$name" --limit 6 || true
fi
echo "scenario $name: exit=$rc seconds=$(( $(date +%s) - started ))"
rm -rf "$FREECAD_ISOLATION_ROOT"
exit "$rc"

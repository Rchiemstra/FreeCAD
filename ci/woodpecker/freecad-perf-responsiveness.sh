#!/bin/sh
# Performance and responsiveness regression gate:
#   1. Native stall/telemetry and GUI responsiveness/presentation slice gtests.
#   2. Headless FreeCADCmd startup, recompute, and save/reopen latency budgets.
set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo_root=$(CDPATH= cd -- "$script_dir/../.." && pwd)
cd "$repo_root"

results=$(mktemp -d /tmp/fc-perf-gate.XXXXXX)
trap 'rm -rf "$results"' EXIT

run_gtest_part() {
  bin_name=$1
  filter=$2
  stem="$results/${bin_name}"
  sh "$script_dir/run-gtest.sh" "$repo_root/build/debug/tests/$bin_name" "$filter" "$stem"
  python3 "$script_dir/check-test-results.py" xml "$stem.xml"
}

echo "== Native responsiveness & telemetry gtests =="
run_gtest_part App_tests_run "DocumentExecutionStall*:DocumentExecutionTelemetry*"
run_gtest_part Gui_tests_run "CollaborationResponsiveness*:PresentationApplyScheduler*:DocumentPresentationCache*"

echo "== FreeCADCmd performance budget check =="
python3 "$script_dir/check-perf-responsiveness.py" \
  "$repo_root/build/debug/bin/FreeCADCmd"

echo "freecad-perf-responsiveness: PASS"

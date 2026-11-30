#!/bin/sh
# Backward compatibility gate:
#   1. Native C++ backward-compatibility, collaboration-compatibility, and
#      schema regression gtest suites.
#   2. Multi-version legacy .FCStd fixture open, recompute, and save/reopen
#      round-trip validation under FreeCADCmd.
set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo_root=$(CDPATH= cd -- "$script_dir/../.." && pwd)
cd "$repo_root"

results=$(mktemp -d /tmp/fc-compat-gate.XXXXXX)
trap 'rm -rf "$results"' EXIT

run_gtest_part() {
  bin_name=$1
  filter=$2
  stem="$results/${bin_name}"
  sh "$script_dir/run-gtest.sh" "$repo_root/build/debug/tests/$bin_name" "$filter" "$stem"
  python3 "$script_dir/check-test-results.py" xml "$stem.xml"
}

echo "== Native backward-compatibility & schema gtests =="
run_gtest_part Base_tests_run "Schema*"
run_gtest_part App_tests_run "*Compatibility*"
run_gtest_part PartDesign_tests_run "*Compatibility*"
run_gtest_part Spreadsheet_tests_run "*Compatibility*"
run_gtest_part Gui_tests_run "*Compatibility*"

echo "== Legacy .FCStd fixture sweep =="
python3 "$script_dir/check-backward-compat.py" \
  "$repo_root/build/debug/bin/FreeCADCmd"

echo "freecad-backward-compat: PASS"

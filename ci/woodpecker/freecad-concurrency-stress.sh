#!/bin/sh
# Cross-document concurrency stress gate (native C++ repeated shuffled gtests +
# parallel multi-document FreeCADCmd chain stress).
set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo_root=$(CDPATH= cd -- "$script_dir/../.." && pwd)
cd "$repo_root"

results=$(mktemp -d /tmp/fc-concurrency-stress.XXXXXX)
trap 'rm -rf "$results"' EXIT

app_repeat="${FREECAD_STRESS_REPEAT:-5}"
gui_repeat="${FREECAD_GUI_STRESS_REPEAT:-2}"
py_workers="${FREECAD_STRESS_WORKERS:-4}"
py_iterations="${FREECAD_STRESS_ITERATIONS:-6}"

run_stress_gtest() {
  bin_name=$1
  filter=$2
  repeat=$3
  use_xvfb=$4
  stem="$results/${bin_name}-stress"
  xml="${stem}.xml"
  log="${stem}.log"
  exe="$repo_root/build/debug/tests/$bin_name"
  if [ ! -x "$exe" ]; then
    echo "FATAL: missing gtest binary $exe" >&2
    exit 2
  fi
  echo "== Concurrency stress: $bin_name filter=$filter repeat=$repeat shuffle=1 =="
  set +e
  if [ "$use_xvfb" -eq 1 ]; then
    env QT_QPA_PLATFORM=xcb xvfb-run -a -s "-screen 0 1024x768x24" \
      "$exe" "--gtest_filter=$filter" "--gtest_repeat=$repeat" --gtest_shuffle \
      "--gtest_output=xml:$xml" >"$log" 2>&1
    rc=$?
  else
    (cd /tmp && "$exe" "--gtest_filter=$filter" "--gtest_repeat=$repeat" --gtest_shuffle \
      "--gtest_output=xml:$xml") >"$log" 2>&1
    rc=$?
  fi
  set -e
  if [ "$rc" -ne 0 ]; then
    tail -n 120 "$log" >&2
  fi
  python3 "$script_dir/check-test-results.py" gtest \
    --binary "$bin_name" \
    --filter "$filter" \
    --exit-code "$rc" \
    --log "$log" \
    "$xml"
}

app_filter="DocumentCollaborationConcurrency*:DocumentCrossDocumentSnapshot*:DocumentExecutionLane*:DocumentCommitCoordinator*:DocumentRecomputeCoordinator*:RecomputeHandle*:LaneTerminalFinalize*"
gui_filter="CollaborationDomainIntegration*:CollaborationViewIsolation*:CollaborationLinkReplayGuard*:SharedPresentationCoordinator*"

run_stress_gtest App_tests_run "$app_filter" "$app_repeat" 0
run_stress_gtest Gui_tests_run "$gui_filter" "$gui_repeat" 1

python3 "$script_dir/check-cross-doc-stress.py" \
  --workers "$py_workers" \
  --iterations "$py_iterations" \
  "$repo_root/build/debug/bin/FreeCADCmd"

echo "freecad-concurrency-stress: PASS"

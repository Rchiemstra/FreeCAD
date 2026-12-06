#!/bin/sh
set -e

# Live GUI stress scenarios (tools/mcp/freecad-mcp/tests/live_gui): launch THIS
# branch's build/debug FreeCAD GUI under Xvfb with the MCP addon and drive it
# through the real MCP server. A scenario fails on any MCP error and on any new
# warning or error line FreeCAD prints (Report view, Coin, Qt). The runner
# treats a skipped or empty run as a failure.
#
# Optional LIVE_GUI_SHARD (1..LIVE_GUI_TOTAL_SHARDS) runs a disjoint balanced
# subset in an isolated temporary copy so multiple Woodpecker steps can execute
# concurrently without colliding on results_live_gui.xml or editable-install
# metadata.
build_dir="${FREECAD_BUILD_DIR:-build/debug}"
export FREECAD_MCP_ISOLATED_FREECAD="${FREECAD_MCP_ISOLATED_FREECAD:-$CI_WORKSPACE/$build_dir/bin/FreeCAD}"
export QT_QPA_PLATFORM="${QT_QPA_PLATFORM:-xcb}"

# The live-GUI harness attaches gdb to a FreeCAD that stops answering (the
# child permits ptrace).
sh ci/woodpecker/ensure-gdb.sh

package_root=$PWD/tools/mcp/freecad-mcp
shard="${LIVE_GUI_SHARD:-}"
total="${LIVE_GUI_TOTAL_SHARDS:-1}"
shard_root=
run_root=$package_root
report_name="results_live_gui.xml"

if [ -n "$shard" ]; then
  case "$shard" in
    ''|*[!0-9]*|0)
      echo "FATAL: LIVE_GUI_SHARD must be a positive integer (got '$shard')" >&2
      exit 2
      ;;
  esac
  case "$total" in
    ''|*[!0-9]*|0)
      echo "FATAL: LIVE_GUI_TOTAL_SHARDS must be a positive integer (got '$total')" >&2
      exit 2
      ;;
  esac
  shard_root=$(mktemp -d "$CI_WORKSPACE/.mcp-live-gui-${shard}of${total}.XXXXXX")
  run_root=$shard_root
  report_name="results_live_gui_shard_${shard}of${total}.xml"
fi

if [ -z "$shard_root" ]; then
  shard_root=$(mktemp -d "$CI_WORKSPACE/.mcp-live-gui.XXXXXX")
  run_root=$shard_root
fi
log_root=$(mktemp -d "$CI_WORKSPACE/.mcp-gui-logs.XXXXXX")

cleanup() {
  rc=$?
  trap - EXIT
  if ! python3 "$CI_WORKSPACE/ci/woodpecker/coin_errors.py" \
      --gui-logs "$log_root" "$FREECAD_CI_COIN_ERRORS"; then
    [ "$rc" -ne 0 ] || rc=1
  fi
  if [ ! -f "$FREECAD_CI_COIN_ERRORS.active" ]; then
    echo "FATAL: the MCP Coin-error pytest policy did not start" >&2
    [ "$rc" -ne 0 ] || rc=1
  fi
  rm -rf "$log_root"
  if [ -n "$shard_root" ] && [ -d "$shard_root" ]; then
    [ ! -f "$shard_root/$report_name" ] || cp "$shard_root/$report_name" "$package_root/$report_name"
    rm -rf "$shard_root"
  fi
  exit "$rc"
}
trap cleanup EXIT

if [ -n "$shard_root" ]; then
  cp -a "$package_root/." "$shard_root/"
fi
# shellcheck source=ci/woodpecker/mcp-coin-gate.sh
. "$CI_WORKSPACE/ci/woodpecker/mcp-coin-gate.sh"

cd "$run_root"
pip install --no-build-isolation --no-deps -e .
export LIVE_GUI_JUNIT="$report_name"

if [ -n "$shard" ]; then
  shard_script="$CI_WORKSPACE/ci/woodpecker/freecad-mcp-live-gui-shards.py"
  ignore_args=$(python3 "$shard_script" --root "$PWD" --shard "$shard" --total "$total" --ignore-args)
  echo "[freecad-mcp-live-gui] running shard $shard/$total"
  # shellcheck disable=SC2086  # intentional word-splitting of repo-relative --ignore paths
  sh scripts/run_live_gui_tests.sh -rfE --tb=short --basetemp="$log_root" $ignore_args
else
  sh scripts/run_live_gui_tests.sh -rfE --tb=short --basetemp="$log_root"
fi

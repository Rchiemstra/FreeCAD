#!/bin/sh
set -e

# The core shards and e2e use when.status: [success, failure] so a failure in
# a step they do not depend on does not skip them. That same flag also starts
# them when ci-images-ready or debug-build never produced FreeCADCmd. Skip
# cleanly in that case (exit 0). Do not skip when the binary exists -- real
# test failures must still go red. freecad-mcp-load-preflight and live-gui have
# no such skip, so a green build without the binary still fails the pipeline.
build_dir="${FREECAD_BUILD_DIR:-build/debug}"
FC="${FREECAD_CMD:-$CI_WORKSPACE/$build_dir/bin/FreeCADCmd}"
if [ ! -x "$FC" ]; then
	echo "[freecad-mcp-freecad-tests] MARKER=$MARKER CORE_SHARD=${CORE_SHARD:-}: FreeCADCmd not found at $FC" >&2
	echo "[freecad-mcp-freecad-tests] images-ready/debug-build did not run; skipping this step (not a test failure)" >&2
	exit 0
fi

package_root=$PWD/tools/mcp/freecad-mcp
result_id=${CORE_SHARD:-${TEST_RUN_ID:-$MARKER}}
case "$result_id" in
	''|[!A-Za-z0-9]*|*[!A-Za-z0-9._-]*)
		echo "invalid TEST_RUN_ID '$result_id'; use an alphanumeric prefix followed by letters, digits, '.', '_' or '-'" >&2
		exit 2
		;;
esac

# Parallel shards and e2e run concurrently and must not share result files or
# an editable-install workspace. Give each invocation a temporary private
# checkout, then preserve its verdict and JUnit report under its unique name in
# the shared package directory.
shard_root=$(mktemp -d "$CI_WORKSPACE/.mcp-core-${result_id}.XXXXXX")
run_root=$shard_root
cleanup() {
	rc=$?
	trap - EXIT
	if [ -n "$shard_root" ] && [ -d "$shard_root" ]; then
		[ ! -f "$shard_root/ci_rc_${MARKER}.txt" ] || cp "$shard_root/ci_rc_${MARKER}.txt" "$package_root/ci_rc_${result_id}.txt"
		[ ! -f "$shard_root/results_${MARKER}.xml" ] || cp "$shard_root/results_${MARKER}.xml" "$package_root/results_${result_id}.xml"
		rm -rf "$shard_root"
	fi
	exit "$rc"
}
trap cleanup EXIT
cp -a "$package_root/." "$shard_root/"
# shellcheck source=ci/woodpecker/mcp-coin-gate.sh
. "$CI_WORKSPACE/ci/woodpecker/mcp-coin-gate.sh"
cd "$run_root"
rm -f "ci_rc_${MARKER}.txt" "results_${MARKER}.xml"
pip install --no-build-isolation --no-deps -e .

# Optional CORE_SHARD=collab|sketch|part|rest restricts pytest -m core to one
# filename partition via PYTEST_ADDOPTS (pytest.main honours it). Independent
# Woodpecker shards run in parallel with isolated verdict and JUnit filenames.
if [ -n "${CORE_SHARD:-}" ]; then
	shard_script="$CI_WORKSPACE/ci/woodpecker/freecad-mcp-core-shards.py"
	paths=$(python3 "$shard_script" --root "$PWD" --shard "$CORE_SHARD") || {
		echo "core shard '$CORE_SHARD' produced no paths" >&2
		exit 1
	}
	if [ -n "${PYTEST_ADDOPTS:-}" ]; then
		PYTEST_ADDOPTS="$PYTEST_ADDOPTS $paths"
	else
		PYTEST_ADDOPTS=$paths
	fi
	export PYTEST_ADDOPTS
	echo "[freecad-mcp-freecad-tests] CORE_SHARD=$CORE_SHARD PYTEST_ADDOPTS has $(echo "$paths" | wc -w) path(s)"
fi

export LD_LIBRARY_PATH="$CI_WORKSPACE/$build_dir/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
# Keep native stdout/stderr visible to the outer Coin-error gate even when a
# passing pytest test would otherwise capture and discard it.
export PYTEST_ADDOPTS="${PYTEST_ADDOPTS:+$PYTEST_ADDOPTS }-s"

set +e
"$FC" ci/run_freecad_tests.py < /dev/null > "$run_root/freecad-native.log" 2>&1
rc=$?
cat "$run_root/freecad-native.log"
if ! python3 "$CI_WORKSPACE/ci/woodpecker/coin_errors.py" \
    "$run_root/freecad-native.log" "$FREECAD_CI_COIN_ERRORS"; then
	[ "$rc" -ne 0 ] || rc=1
fi
if [ ! -f "$FREECAD_CI_COIN_ERRORS.active" ]; then
	echo "FATAL: the MCP Coin-error pytest policy did not start" >&2
	[ "$rc" -ne 0 ] || rc=1
fi
[ "$rc" -ne 0 ] && exit "$rc"
if [ ! -f "$run_root/ci_rc_${MARKER}.txt" ]; then
	echo "$run_root/ci_rc_${MARKER}.txt missing: FreeCADCmd exited 0 but never wrote a verdict (likely crashed mid-run); treating as failure" >&2
	exit 1
fi
exit "$(cat "$run_root/ci_rc_${MARKER}.txt")"

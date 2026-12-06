#!/bin/sh
# Standalone ASan + UBSan + LSan probes (no full FreeCAD build required).
# Exercises known-bad trap verification plus fixed grid/camera/Coin ownership
# regression probes under strict -fno-sanitize-recover=all.
set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo_root=$(CDPATH= cd -- "$script_dir/../.." && pwd)
standalone_dir="$repo_root/tests/standalone"
src_dir="$repo_root/src"

work=$(mktemp -d /tmp/fc-sanitizer-probes.XXXXXX)
trap 'rm -rf "$work"' EXIT

SAN="-fsanitize=undefined,float-cast-overflow -fno-sanitize-recover=all"
ASAN="-fsanitize=address -fno-sanitize-recover=all"
CXX="${CXX:-g++} -std=c++20 -O0 -g -I$src_dir -I$standalone_dir"

echo "=== [UBSan] known-bad old arithmetic (must trap) ==="
# shellcheck disable=SC2086
$CXX $SAN "$standalone_dir/ubsan_old_grid_offsets.cpp" -o "$work/ubsan_old_grid"
for case_id in 1 2 3; do
  if "$work/ubsan_old_grid" "$case_id" >/dev/null 2>&1; then
    echo "FAIL: old UB probe case $case_id exited 0 (expected sanitizer trap)" >&2
    exit 1
  fi
  echo "  old case $case_id trapped as expected"
done

echo "=== [UBSan] grid offset overflow regressions (must pass) ==="
# shellcheck disable=SC2086
$CXX $SAN "$standalone_dir/test_grid_offset_overflow.cpp" -o "$work/grid_offsets"
UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1" "$work/grid_offsets"

echo "=== [UBSan] camera/grid guards (must pass) ==="
# shellcheck disable=SC2086
$CXX $SAN "$standalone_dir/test_camera_grid_guards.cpp" -o "$work/camera_grid_guards"
UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1" "$work/camera_grid_guards"

echo "=== [ASan + LSan] Coin ownership / leak probe (must pass) ==="
# shellcheck disable=SC2086
$CXX $ASAN "$standalone_dir/test_grid_coin_ownership.cpp" -o "$work/grid_coin"
ASAN_OPTIONS="detect_leaks=1:halt_on_error=1:abort_on_error=0" "$work/grid_coin"

echo "freecad-sanitizer-probes: PASS (ASan + UBSan + LSan)"

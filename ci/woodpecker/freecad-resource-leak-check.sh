#!/bin/sh
# Memory and resource leak detection gate:
#   1. Standalone ASan+LSan Coin ownership leak check (strict detect_leaks=1).
#   2. Repeated FreeCADCmd document lifecycle FD, thread, temp-file, and RSS
#      growth detector.
set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo_root=$(CDPATH= cd -- "$script_dir/../.." && pwd)
cd "$repo_root"

work=$(mktemp -d /tmp/fc-lsan-coin.XXXXXX)
trap 'rm -rf "$work"' EXIT

echo "== [ASan + LSan] Coin node ownership leak probe =="
g++ -std=c++20 -O0 -g -fsanitize=address -fno-sanitize-recover=all \
  -I"$repo_root/src" -I"$repo_root/tests/standalone" \
  "$repo_root/tests/standalone/test_grid_coin_ownership.cpp" \
  -o "$work/grid_coin"
ASAN_OPTIONS="detect_leaks=1:halt_on_error=1:abort_on_error=0" "$work/grid_coin"

echo "== FreeCADCmd document lifecycle resource & RSS leak check =="
python3 "$script_dir/check-resource-leaks.py" \
  --warmup "${FREECAD_LEAK_WARMUP:-5}" \
  --measured "${FREECAD_LEAK_MEASURED:-20}" \
  "$repo_root/build/debug/bin/FreeCADCmd"

echo "freecad-resource-leaks: PASS"

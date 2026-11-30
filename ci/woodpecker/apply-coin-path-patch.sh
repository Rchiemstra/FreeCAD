#!/bin/sh
# UBSan aborts on the SoPath-to-SoFullPath downcast in bundled Coin
# (pipeline 1293, SoBoxSelectionRenderAction). The coin submodule stays at
# its pinned commit; this applies the parent-repo patch after checkout.
# Callers share one workspace, so they serialize on the submodule gitlink.
set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo_root=$(CDPATH= cd -- "$script_dir/../.." && pwd)
target="$repo_root/src/3rdParty/coin/src/misc/SoCompactPathList.cpp"
lock="$repo_root/src/3rdParty/coin/.git"

if [ "${FREECAD_COIN_PATCH_LOCKED:-0}" != 1 ]; then
  export FREECAD_COIN_PATCH_LOCKED=1
  exec flock -w 120 "$lock" sh "$0"
fi

if grep -q 'PATH_AT(list, i)' "$target"; then
  echo "coin SoCompactPathList patch already applied"
  exit 0
fi

patch -d "$repo_root/src/3rdParty/coin" -p1 --forward \
  --input "$script_dir/patches/coin-so-compact-path-list.patch"
echo "coin SoCompactPathList patch applied"

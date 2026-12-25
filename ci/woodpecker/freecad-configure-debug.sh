#!/bin/sh
set -e

python3 tests/cmake/test_compiler_launchers.py -v
python3 tests/cmake/test_e57_compiler_launchers.py -v
python3 tests/cmake/test_conda_cxx_runtime_link.py -v

# shellcheck disable=SC1091
. ci/woodpecker/build-cache.sh
if build_cache_enabled; then
  # freecad-debug-build saves the stamp after it compiles. The lock covers each
  # step, not the gap between them; build/debug is shared by every ci.yml run.
  # freecad-debug-build stops if another pipeline restored the tree in that gap.
  build_cache_lock build/debug
  python3 ci/woodpecker/build_cache.py restore \
    --repo . \
    --variant ci-debug \
    --build-dir build/debug \
    --key-file ci/woodpecker/freecad-configure-debug.sh \
    --key-file build_freecad.py \
    --key-file CMakePresets.json \
    --key-file cMake/FreeCAD_Helpers/InitializeFreeCADBuildOptions.cmake
fi

mkdir -p "$CCACHE_DIR"
ccache -M "$CCACHE_MAXSIZE" || true
python3 build_freecad.py --config debug --no-pixi --configure --configure-only \
  --skip-submodules \
  --cmake-arg=-G \
  --cmake-arg=Ninja \
  --cmake-arg=-DCMAKE_C_COMPILER=/usr/bin/gcc \
  --cmake-arg=-DCMAKE_CXX_COMPILER=/usr/bin/g++ \
  --cmake-arg=-DCMAKE_EXPORT_COMPILE_COMMANDS=ON \
  --cmake-arg=-DCMAKE_C_COMPILER_LAUNCHER=ccache \
  --cmake-arg=-DCMAKE_CXX_COMPILER_LAUNCHER=ccache

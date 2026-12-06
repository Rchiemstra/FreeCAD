# Sourced by freecad-diff-coverage.sh and freecad-diff-coverage-py.sh with
# script_dir set and the repository root as the working directory: installs
# coverage.py, pytest and LLVM 18 when the image lacks them, puts LLVM on PATH
# and fetches the target branch for the diff.

git config --global --add safe.directory '*' 2>/dev/null || true

need_packages=0
python3 -c 'import coverage, pytest' >/dev/null 2>&1 || need_packages=1
if ! command -v llvm-cov >/dev/null 2>&1 && ! command -v llvm-cov-18 >/dev/null 2>&1; then
  need_packages=1
fi
if ! command -v clang++ >/dev/null 2>&1 && ! command -v clang++-18 >/dev/null 2>&1; then
  need_packages=1
fi
if [ "$need_packages" -eq 1 ]; then
  # shellcheck disable=SC1091
  . "$script_dir/apt-update.sh"
  apt_update
  DEBIAN_FRONTEND=noninteractive apt-get install -y -qq --no-install-recommends \
    python3-coverage python3-pytest llvm-18 clang libclang-rt-18-dev >/dev/null
fi

if [ -d /usr/lib/llvm-18/bin ]; then
  PATH="/usr/lib/llvm-18/bin:$PATH"
  export PATH
fi
target="${CI_COMMIT_TARGET_BRANCH:-}"
if [ -n "$target" ]; then
  git fetch origin "$target" --depth=200 >/dev/null 2>&1 || true
fi

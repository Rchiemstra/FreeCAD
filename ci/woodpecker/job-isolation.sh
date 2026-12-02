#!/bin/sh
# Private home, temp, and XDG directories for one CI test job.
isolate_ci_job() {
  root=$(mktemp -d "/tmp/fc-isolate-${1:-job}.XXXXXX")
  export FREECAD_ISOLATION_ROOT="$root"
  export HOME="$root/home"
  export TMPDIR="$root/tmp"
  export XDG_CONFIG_HOME="$root/config"
  export XDG_CACHE_HOME="$root/cache"
  export XDG_RUNTIME_DIR="$root/runtime"
  mkdir -p "$HOME" "$TMPDIR" "$XDG_CONFIG_HOME" "$XDG_CACHE_HOME" "$XDG_RUNTIME_DIR"
  # mktemp makes the root 0700. Tests that run as root start unprivileged children
  # to exercise real permission errors, and those need a reachable, writable temp
  # directory, as /tmp is outside the isolation.
  chmod 711 "$root"
  chmod 1777 "$TMPDIR"
  chmod 700 "$XDG_RUNTIME_DIR"
  echo "ARTIFACT isolation=$root"
}

# Load the libraries of a fetched artifact tree, not of the tree it was built in.
# Binaries carry an absolute RUNPATH into their original build tree (for
# example build/address/lib). That tree is a cached build that stays in the
# slot, so without this a fetched test binary links the cached libraries while
# Python imports the fetched Mod/*.so files. Two copies of a module then live in
# one process, and their static state (Materials libraries, type registries)
# is cleaned up for one copy only, which LSan reports as leaks. RUNPATH, unlike
# RPATH, yields to LD_LIBRARY_PATH, so every lib and Mod dir that holds a
# shared object goes in front.
use_fetched_libraries() {
  tree=$1
  dirs=$(find "$tree/lib" "$tree/Mod" -name '*.so*' 2>/dev/null \
    | sed 's|/[^/]*$||' | sort -u | paste -sd: -)
  if [ -z "$dirs" ]; then
    echo "FATAL: no shared objects under $tree/lib or $tree/Mod" >&2
    exit 1
  fi
  export LD_LIBRARY_PATH="$dirs${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
  echo "ARTIFACT library_dirs=$(printf '%s\n' "$dirs" | tr ':' '\n' | wc -l) from=$tree"
}

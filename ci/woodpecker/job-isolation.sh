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
  chmod 700 "$XDG_RUNTIME_DIR"
  echo "ARTIFACT isolation=$root"
}

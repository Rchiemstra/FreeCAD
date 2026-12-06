# shellcheck shell=sh
# Source this file.
#
# cap_build_jobs REQUESTED
# Print REQUESTED, lowered so every compile job gets about 2.5 GB.
# The budget is the smaller of the host's MemAvailable and what the container's
# cgroup v2 limit still allows. /proc/meminfo inside a container shows the host,
# so without the cgroup check a 16-core host started 16 jobs in an 8 GiB
# container and the kernel OOM-killed the debug build (pipeline 1308).
cap_build_jobs() {
  requested=$1
  per_job_kb=${FREECAD_BUILD_JOB_KB:-2500000}
  budget_kb=$(awk '/^MemAvailable:/ {print $2}' /proc/meminfo 2>/dev/null || true)
  budget_kb=${budget_kb:-0}
  cgroup=${FREECAD_CGROUP_DIR:-/sys/fs/cgroup}
  if [ -r "$cgroup/memory.max" ]; then
    limit=$(cat "$cgroup/memory.max")
    if [ "$limit" != max ]; then
      used=$(cat "$cgroup/memory.current" 2>/dev/null || echo 0)
      cgroup_kb=$(( (limit - used) / 1024 ))
      if [ "$budget_kb" -le 0 ] || [ "$cgroup_kb" -lt "$budget_kb" ]; then
        budget_kb=$cgroup_kb
      fi
    fi
  fi
  cap=$((budget_kb / per_job_kb))
  if [ "$cap" -lt 1 ]; then
    cap=1
  fi
  if [ "$requested" -gt "$cap" ]; then
    requested=$cap
  fi
  echo "$requested"
}

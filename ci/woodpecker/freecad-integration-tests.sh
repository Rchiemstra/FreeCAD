#!/bin/sh
set -e

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
# Hang guard with headroom for pipelines sharing the CI agent.
integration_timeout="${FREECAD_INTEGRATION_TEST_TIMEOUT:-2400}"
integration_jobs="${FREECAD_INTEGRATION_JOBS:-1}"
log=$(mktemp /tmp/freecad-integration.XXXXXX.log)
freecad_cmd="${FREECAD_CMD:-build/debug/bin/FreeCADCmd}"
echo "== integration log: $log (jobs=$integration_jobs cmd=$freecad_cmd) =="

case "$integration_jobs" in
  1)
    if timeout "$integration_timeout" "$freecad_cmd" -t 0 >"$log" 2>&1; then
      command_rc=0
    else
      command_rc=$?
    fi
    ;;
  ''|*[!0-9]*|0)
    echo "FATAL: FREECAD_INTEGRATION_JOBS must be a positive integer (got '$integration_jobs')" >&2
    exit 2
    ;;
  *)
    if python3 "$script_dir/run-integration-parallel.py" \
      --jobs "$integration_jobs" \
      --timeout "$integration_timeout" \
      --log "$log" \
      "$freecad_cmd"; then
      command_rc=0
    else
      command_rc=$?
    fi
    ;;
esac

cat "$log"
if [ "$command_rc" -eq 124 ]; then
  echo "FATAL: integration process exit 124: hang guard reached ${integration_timeout}s" >&2
  exit 1
fi
result_rc=0
python3 "$script_dir/check-test-results.py" integration --exit-code "$command_rc" "$log" || result_rc=$?
log_rc=0
python3 "$script_dir/check-log-errors.py" --format integration \
  --baseline "${FREECAD_LOG_ERROR_BASELINE:-$script_dir/log-error-baseline.json}" \
  "$log" || log_rc=$?
if [ "$result_rc" -ne 0 ]; then
  exit "$result_rc"
fi
exit "$log_rc"

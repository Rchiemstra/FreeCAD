#!/bin/sh
set -e

mkdir -p /tmp/gtest
script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
# Preflight the whole inventory before running anything. Never infer coverage
# from whichever executables happen to exist in an incomplete build.
expected=$(python3 "$script_dir/check-test-results.py" inventory build/debug/tests)
results=$(mktemp -d /tmp/gtest/run_XXXXXX)
jobs="${FREECAD_UNIT_TEST_JOBS:-4}"
case "$jobs" in
  ''|*[!0-9]*|0)
    echo "FATAL: FREECAD_UNIT_TEST_JOBS must be a positive integer (got '$jobs')" >&2
    exit 2
    ;;
esac
echo "== C++ test results: $results (jobs=$jobs) =="
started=$(date +%s)

# Run the inventory with bounded concurrency in a helper so each gtest task
# gets isolated TMPDIR/HOME/XDG directories, longest binaries launch first,
# every XML report is validated strictly, and logs never interleave.
python3 - "$script_dir" "$results" "$jobs" $expected <<'EOF'
from __future__ import annotations

from concurrent.futures import ThreadPoolExecutor, as_completed
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time

script_dir = Path(sys.argv[1])
results = Path(sys.argv[2])
jobs = int(sys.argv[3])
expected = sys.argv[4:]

GUI_FILTERS = (
    "-CollaborationDomainIntegration*:CollaborationDomainIntegrationStandalone*:CollaborationViewIsolation*:CollaborationResponsiveness*",
    "CollaborationDomainIntegration*:CollaborationDomainIntegrationStandalone*",
    "CollaborationViewIsolation*",
    "CollaborationResponsiveness*",
)

# Schedule the heaviest binaries first to minimize parallel tail latency.
PRIORITY = {
    "App_tests_run": 0,
    "Gui_tests_run": 1,
    "Part_tests_run": 2,
    "Sketcher_tests_run": 3,
    "Assembly_tests_run": 4,
    "Base_tests_run": 5,
    "PartDesign_tests_run": 6,
    "AssemblyGui_tests_run": 7,
}

tasks: list[tuple[int, str, int, str]] = []
reports_by_binary: dict[str, list[Path]] = {name: [] for name in expected}
for order_idx, name in enumerate(expected):
    filters = GUI_FILTERS if name == "Gui_tests_run" else ("*",)
    prio = PRIORITY.get(name, 100 + order_idx)
    for part_idx, flt in enumerate(filters, start=1):
        stem = results / f"{name}-{part_idx}"
        reports_by_binary[name].append(Path(f"{stem}.xml"))
        tasks.append((prio * 10 + part_idx, name, part_idx, flt))

tasks.sort(key=lambda item: item[0])


def run_task(task: tuple[int, str, int, str]) -> tuple[str, int, int, str, float]:
    _, name, part_idx, flt = task
    binary = Path("build/debug/tests") / name
    stem = results / f"{name}-{part_idx}"
    sandbox = Path(tempfile.mkdtemp(prefix=f"gtest-{name}-{part_idx}-", dir=str(results)))
    home = sandbox / "home"
    tmp = sandbox / "tmp"
    xdg_cfg = sandbox / "xdg-config"
    xdg_data = sandbox / "xdg-data"
    xdg_run = sandbox / "xdg-runtime"
    for d in (home, tmp, xdg_cfg, xdg_data, xdg_run):
        d.mkdir(parents=True, exist_ok=True)
    xdg_run.chmod(0o700)

    env = os.environ.copy()
    env.update(
        HOME=str(home),
        TMPDIR=str(tmp),
        TEMP=str(tmp),
        TMP=str(tmp),
        XDG_CONFIG_HOME=str(xdg_cfg),
        XDG_DATA_HOME=str(xdg_data),
        XDG_RUNTIME_DIR=str(xdg_run),
        FREECAD_USER_HOME=str(home),
        FREECAD_USER_DATA=str(xdg_data),
    )
    t0 = time.monotonic()
    try:
        proc = subprocess.run(
            ["sh", str(script_dir / "run-gtest.sh"), str(binary), flt, str(stem)],
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            errors="replace",
            check=False,
        )
        return name, part_idx, proc.returncode, proc.stdout, time.monotonic() - t0
    finally:
        shutil.rmtree(sandbox, ignore_errors=True)


task_status: dict[str, list[int]] = {name: [] for name in expected}
if jobs == 1:
    outcomes = [run_task(task) for task in tasks]
else:
    outcomes = []
    with ThreadPoolExecutor(max_workers=jobs) as pool:
        future_map = {pool.submit(run_task, task): task for task in tasks}
        for future in as_completed(future_map):
            outcomes.append(future.result())

# Print per-task output in deterministic inventory order.
order_map = {name: idx for idx, name in enumerate(expected)}
outcomes.sort(key=lambda item: (order_map[item[0]], item[1]))
for name, part_idx, rc, out, elapsed in outcomes:
    task_status[name].append(rc)
    if out:
        sys.stdout.write(out)
        if not out.endswith("\n"):
            sys.stdout.write("\n")
    sys.stdout.flush()

# Assemble per-binary combined logs in part order and validate every report.
all_reports: list[str] = []
failed: list[str] = []
for name in expected:
    main_log = results / f"{name}.log"
    with main_log.open("w", encoding="utf-8") as combined:
        for part_idx in range(1, len(reports_by_binary[name]) + 1):
            part_log = results / f"{name}-{part_idx}.log"
            if part_log.is_file():
                combined.write(part_log.read_text(encoding="utf-8", errors="replace"))
    reports = [str(p) for p in reports_by_binary[name]]
    all_reports.extend(reports)
    binary_rc = 0 if all(code == 0 for code in task_status[name]) else 1
    xml_check = subprocess.run(
        [sys.executable, str(script_dir / "check-test-results.py"), "xml", *reports],
        check=False,
    )
    if xml_check.returncode != 0:
        binary_rc = 1
    if binary_rc != 0:
        failed.append(name)

if failed:
    print("one or more C++ gtest binaries failed:", flush=True)
    for name in failed:
        log = results / f"{name}.log"
        print(f"== {name} ==", flush=True)
        if not log.is_file():
            print("(no log file)", flush=True)
            continue
        text = log.read_text(encoding="utf-8", errors="replace")
        lines = text.splitlines()
        print("-- failure context (filtered) --", flush=True)
        filtered = []
        hold = 0
        for line in lines:
            if line.startswith("[  FAILED  ]"):
                filtered.append(line)
            elif line.endswith(": Failure") or line.endswith(": Skipped"):
                hold = 20
                filtered.append(line)
            elif hold > 0:
                if not line.strip():
                    hold = 0
                else:
                    filtered.append(line)
                    hold -= 1
            elif any(tok in line for tok in ("native personal", "empty image", "renderToImage")):
                filtered.append(line)
        for line in filtered[-200:]:
            print(line)
        if len(lines) <= 200:
            print(f"-- full log ({len(lines)} lines) --")
            print(text)
        else:
            print(f"-- log tail (last 120 of {len(lines)} lines) --")
            print("\n".join(lines[-120:]))
    sys.exit(1)

final_check = subprocess.run(
    [sys.executable, str(script_dir / "check-test-results.py"), "xml", *all_reports],
    check=False,
)
sys.exit(final_check.returncode)
EOF

echo "== C++ inventory complete: $(echo "$expected" | wc -w) binaries; duration=$(($(date +%s) - started))s =="

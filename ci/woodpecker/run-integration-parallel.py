#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Run registered FreeCADCmd console test suites in parallel with strict gating.

Discovers registered console test units from ``FreeCADCmd -t``, runs each unit
in an isolated sandbox (separate HOME, FREECAD_USER_HOME, XDG dirs, TMPDIR)
across ``--jobs`` worker processes, validates every unit's exit status and
unittest summary, and writes non-interleaved per-module logs plus an aggregate
summary compatible with ``check-test-results.py integration`` and
``check-log-errors.py --format integration``.
"""
from __future__ import annotations

import argparse
from concurrent.futures import ThreadPoolExecutor, as_completed
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import time

_LISTING_HEADER = "Registered test units:"
_LISTING_FOOTER = "Please choose one or use 0 for all"
_TEST_UNIT_NAME = re.compile(r"^[A-Za-z_][A-Za-z0-9_]*(?:\.[A-Za-z_][A-Za-z0-9_]*)*$")
_UNITTEST_RULE = re.compile(r"^-{10,}$")
_RAN_TESTS = re.compile(r"^Ran (\d+) tests? in (\d+(?:\.\d+)?)s\s*$", re.MULTILINE)
_STATUS_OK = re.compile(
    r"^OK(?: \((?:skipped=(\d+)|expected failures=(\d+))"
    r"(?:, (?:skipped=(\d+)|expected failures=(\d+)))*\))?$"
)

# Heaviest console suites first to minimize parallel tail latency.
_HEAVY_ORDER = {
    "TestFemApp": 0,
    "TestArch": 1,
    "TestDraft": 2,
    "TestPartDesignApp": 3,
    "TestCAMApp": 4,
    "TestSketcherApp": 5,
    "TestPartApp": 6,
    "TestTechDrawApp": 7,
    "TestSpreadsheet": 8,
    "TestAssemblyWorkbench": 9,
    "MeshTestsApp": 10,
}


def parse_console_units(output: str) -> list[str]:
    if _LISTING_HEADER not in output:
        raise ValueError(f"console test discovery missing '{_LISTING_HEADER}'")
    units: list[str] = []
    seen: set[str] = set()
    started = False
    complete = False
    for raw in output.splitlines():
        if not started:
            if _LISTING_HEADER in raw:
                started = True
            continue
        s = raw.strip()
        if not s:
            continue
        if s == _LISTING_FOOTER:
            complete = True
            break
        if _UNITTEST_RULE.match(s) or _RAN_TESTS.match(s) or s == "System exit":
            break
        if _TEST_UNIT_NAME.fullmatch(s) and s not in seen:
            seen.add(s)
            units.append(s)
    if not complete:
        raise ValueError(f"console test discovery incomplete (missing '{_LISTING_FOOTER}')")
    if not units:
        raise ValueError("console test discovery returned zero units")
    return units


def parse_module_summary(output: str) -> tuple[int, int, int]:
    """Return (ran, skipped, expected_failures) or raise ValueError on failure."""
    summaries = list(_RAN_TESTS.finditer(output))
    if not summaries:
        raise ValueError("missing 'Ran N tests' summary")
    last = summaries[-1]
    ran = int(last.group(1))
    tail_lines = output[last.end() :].lstrip().splitlines()
    status = tail_lines[0].strip() if tail_lines else ""
    if not _STATUS_OK.fullmatch(status):
        raise ValueError(f"unsuccessful/incomplete unittest outcome: {status!r}")
    sk_m = re.search(r"skipped=(\d+)", status)
    xf_m = re.search(r"expected failures=(\d+)", status)
    skipped = int(sk_m.group(1)) if sk_m else 0
    expected_failures = int(xf_m.group(1)) if xf_m else 0
    if ran < 0 or (ran > 0 and ran - skipped < 0):
        raise ValueError(f"invalid counts: ran={ran} skipped={skipped}")
    return ran, skipped, expected_failures


def _isolated_env(sandbox: Path) -> dict[str, str]:
    # Woodpecker runs as root and tests like TestModelDiff drop privileges to
    # nobody (uid 65534) inside $TMPDIR; keep the sandbox traversable and tmp
    # world-writable (sticky) just like /tmp.
    sandbox.chmod(0o755)
    home = sandbox / "home"
    tmp = sandbox / "tmp"
    xdg_cfg = sandbox / "xdg-config"
    xdg_data = sandbox / "xdg-data"
    for d in (home, tmp, xdg_cfg, xdg_data):
        d.mkdir(parents=True, exist_ok=True)
    tmp.chmod(0o1777)
    home.chmod(0o755)
    xdg_cfg.chmod(0o755)
    xdg_data.chmod(0o755)
    env = os.environ.copy()
    env.update(
        HOME=str(home),
        TMPDIR=str(tmp),
        TEMP=str(tmp),
        TMP=str(tmp),
        XDG_CONFIG_HOME=str(xdg_cfg),
        XDG_DATA_HOME=str(xdg_data),
        FREECAD_USER_HOME=str(home),
        FREECAD_USER_DATA=str(xdg_data),
    )
    return env


def run_single_unit(
    freecad_cmd: str, unit: str, per_module_timeout: float
) -> tuple[str, int, str, float, str]:
    sandbox = Path(tempfile.mkdtemp(prefix=f"fc-int-{unit}-"))
    started = time.monotonic()
    try:
        try:
            proc = subprocess.run(
                [freecad_cmd, "-t", unit],
                env=_isolated_env(sandbox),
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                text=True,
                errors="replace",
                timeout=per_module_timeout,
                check=False,
            )
            elapsed = time.monotonic() - started
            return unit, proc.returncode, proc.stdout, elapsed, ""
        except subprocess.TimeoutExpired as exc:
            elapsed = time.monotonic() - started
            out = exc.stdout if isinstance(exc.stdout, str) else (
                exc.stdout.decode("utf-8", "replace") if exc.stdout else ""
            )
            msg = f"hang guard reached {per_module_timeout:g}s for module {unit}"
            return unit, 124, out + f"\nFATAL: {msg}\n", elapsed, msg
    finally:
        shutil.rmtree(sandbox, ignore_errors=True)


def run_parallel_integration(
    freecad_cmd: str,
    *,
    jobs: int,
    timeout: float,
    log_path: Path,
) -> int:
    if jobs < 1:
        print(f"FATAL: --jobs must be >= 1 (got {jobs})", file=sys.stderr)
        return 2
    started = time.monotonic()
    disc_sandbox = Path(tempfile.mkdtemp(prefix="fc-int-disc-"))
    try:
        disc = subprocess.run(
            [freecad_cmd, "-t"],
            env=_isolated_env(disc_sandbox),
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            errors="replace",
            timeout=min(timeout, 120.0),
            check=False,
        )
    except subprocess.TimeoutExpired:
        print("FATAL: FreeCADCmd -t discovery timed out", file=sys.stderr)
        return 124
    finally:
        shutil.rmtree(disc_sandbox, ignore_errors=True)

    if disc.returncode != 0:
        print(f"FATAL: FreeCADCmd -t exited {disc.returncode}", file=sys.stderr)
        print(disc.stdout, file=sys.stderr)
        return disc.returncode if disc.returncode > 0 else 1

    try:
        units = parse_console_units(disc.stdout)
    except ValueError as exc:
        print(f"FATAL: {exc}", file=sys.stderr)
        return 2

    scheduled = sorted(
        units, key=lambda name: (_HEAVY_ORDER.get(name, 100), units.index(name))
    )
    per_module_timeout = max(60.0, min(timeout, 900.0))
    print(
        f"== Parallel integration: {len(units)} console modules, jobs={jobs}, "
        f"per-module timeout={per_module_timeout:g}s ==",
        flush=True,
    )

    results_by_unit: dict[str, tuple[int, str, float, str]] = {}
    if jobs == 1:
        for unit in scheduled:
            u, rc, out, elapsed, err = run_single_unit(freecad_cmd, unit, per_module_timeout)
            results_by_unit[u] = (rc, out, elapsed, err)
    else:
        with ThreadPoolExecutor(max_workers=jobs) as pool:
            futs = {
                pool.submit(run_single_unit, freecad_cmd, unit, per_module_timeout): unit
                for unit in scheduled
            }
            for fut in as_completed(futs):
                u, rc, out, elapsed, err = fut.result()
                results_by_unit[u] = (rc, out, elapsed, err)
                status_tag = "ok" if rc == 0 else f"rc={rc}"
                print(f"  [{status_tag}] {u} ({elapsed:.1f}s)", flush=True)

    total_ran = 0
    total_skipped = 0
    total_xfail = 0
    failures: list[str] = []
    timed_out = False

    with log_path.open("w", encoding="utf-8") as log_file:
        for unit in units:
            rc, out, elapsed, err = results_by_unit[unit]
            log_file.write(f"\n=== Integration module: {unit} ({elapsed:.1f}s, rc={rc}) ===\n")
            log_file.write(out)
            if out and not out.endswith("\n"):
                log_file.write("\n")
            if rc == 124:
                timed_out = True
                failures.append(f"{unit}: {err or 'timeout (exit 124)'}")
                continue
            if rc != 0:
                failures.append(f"{unit}: process exit {rc}")
                continue
            try:
                ran, skipped, xfail = parse_module_summary(out)
            except ValueError as exc:
                failures.append(f"{unit}: {exc}")
                continue
            total_ran += ran
            total_skipped += skipped
            total_xfail += xfail

        wall = time.monotonic() - started
        log_file.write("\n" + "-" * 70 + "\n")
        log_file.write(f"Ran {total_ran} tests in {wall:.3f}s\n\n")
        if failures:
            log_file.write(f"FAILED (module_failures={len(failures)})\n")
            for item in failures:
                log_file.write(f"  - {item}\n")
        else:
            extras = []
            if total_skipped:
                extras.append(f"skipped={total_skipped}")
            if total_xfail:
                extras.append(f"expected failures={total_xfail}")
            suffix = f" ({', '.join(extras)})" if extras else ""
            log_file.write(f"OK{suffix}\n")

    if failures:
        print("FATAL: one or more integration modules failed:", file=sys.stderr)
        for item in failures:
            print(f"  - {item}", file=sys.stderr)
        return 124 if timed_out else 1
    if total_ran - total_skipped <= 0:
        print("FATAL: parallel integration executed zero tests", file=sys.stderr)
        return 1
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("freecad_cmd", help="Path to FreeCADCmd executable")
    parser.add_argument("--jobs", type=int, default=4)
    parser.add_argument("--timeout", type=float, default=2400.0)
    parser.add_argument("--log", type=Path, required=True)
    args = parser.parse_args(argv)
    return run_parallel_integration(
        args.freecad_cmd,
        jobs=args.jobs,
        timeout=args.timeout,
        log_path=args.log,
    )


if __name__ == "__main__":
    sys.exit(main())

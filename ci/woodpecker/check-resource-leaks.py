#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Memory and OS resource leak detector across repeated FreeCADCmd lifecycles.

Runs warmup cycles followed by measured cycles of full document creation,
Part/Spreadsheet/Expression recompute, .FCStd save, close, reopen, recompute,
and close. Enforces fail-closed ceilings on:
  - Open file descriptor delta (/proc/self/fd)
  - OS thread count delta (/proc/self/status Threads:)
  - Dangling open documents or leftover temp files
  - Resident memory growth rate (VmRSS KiB per cycle after warmup)
"""
from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys

# Also support importlib-based gate tests.
sys.path.insert(0, str(Path(__file__).resolve().parent))
from coin_errors import require_clean  # noqa: E402
import tempfile

_LEAK_DRIVER = r"""
import gc
import json
import os
import sys
import tempfile
import traceback
from pathlib import Path

import FreeCAD as App
import Part

report_path = Path(os.environ["FC_LEAK_REPORT"])
warmup = int(os.environ.get("FC_LEAK_WARMUP", "5"))
measured = int(os.environ.get("FC_LEAK_MEASURED", "20"))
scratch = Path(tempfile.mkdtemp(prefix="fc-leak-"))


def sample_resources() -> dict:
    fd_count = len(os.listdir("/proc/self/fd"))
    rss_kib = 0
    threads = 0
    with open("/proc/self/status", "r", encoding="utf-8") as fh:
        for line in fh:
            if line.startswith("VmRSS:"):
                rss_kib = int(line.split()[1])
            elif line.startswith("Threads:"):
                threads = int(line.split()[1])
    return {
        "fd_count": fd_count,
        "threads": threads,
        "rss_kib": rss_kib,
        "open_docs": len(App.listDocuments()),
        "scratch_entries": len(list(scratch.iterdir())),
    }


def run_cycle(idx: int) -> None:
    name = f"LeakCycle_{idx}"
    doc = App.newDocument(name)
    sheet = doc.addObject("Spreadsheet::Sheet", "Params")
    sheet.set("A1", str(12 + (idx % 7)))
    box = doc.addObject("Part::Box", "Box")
    box.setExpression("Length", "Params.A1")
    box.Width = 8.0
    box.Height = 5.0
    cyl = doc.addObject("Part::Cylinder", "Cyl")
    cyl.Radius = 2.0
    cyl.Height = 10.0
    cut = doc.addObject("Part::Cut", "Cut")
    cut.Base = box
    cut.Tool = cyl
    doc.recompute()
    if cut.Shape.isNull() or cut.Shape.Volume <= 0:
        raise RuntimeError(f"cycle {idx}: invalid cut shape")

    fcstd = scratch / f"cycle_{idx}.FCStd"
    doc.saveAs(str(fcstd))
    App.closeDocument(doc.Name)

    reopened = App.openDocument(str(fcstd))
    reopened.recompute()
    obj = reopened.getObject("Cut")
    if obj is None or obj.Shape.isNull() or obj.Shape.Volume <= 0:
        raise RuntimeError(f"cycle {idx}: reopened shape invalid")
    App.closeDocument(reopened.Name)
    fcstd.unlink()
    gc.collect()


result = {"ok": False, "warmup": warmup, "measured": measured, "error": None}
try:
    for i in range(warmup):
        run_cycle(i)
    gc.collect()
    before = sample_resources()
    for i in range(warmup, warmup + measured):
        run_cycle(i)
    gc.collect()
    after = sample_resources()
    result["before"] = before
    result["after"] = after
    result["ok"] = True
except Exception:
    result["error"] = traceback.format_exc()
finally:
    for name in list(App.listDocuments()):
        try:
            App.closeDocument(name)
        except Exception:
            pass
    try:
        import shutil as _shutil
        _shutil.rmtree(scratch, ignore_errors=True)
    except Exception:
        pass
    report_path.write_text(json.dumps(result), encoding="utf-8")
    if not result["ok"]:
        sys.stderr.write(str(result["error"]) + "\n")
"""


def evaluate_leak_report(
    report: dict,
    *,
    max_fd_delta: int = 0,
    max_thread_delta: int = 0,
    max_rss_kib_per_cycle: float = 2048.0,
) -> list[str]:
    violations: list[str] = []
    if not report.get("ok"):
        return [f"leak driver failed: {report.get('error')}"]
    before = report["before"]
    after = report["after"]
    measured = int(report["measured"])
    if measured <= 0:
        return ["measured cycle count must be positive"]

    fd_delta = int(after["fd_count"]) - int(before["fd_count"])
    thread_delta = int(after["threads"]) - int(before["threads"])
    rss_delta = int(after["rss_kib"]) - int(before["rss_kib"])
    rss_per_cycle = rss_delta / measured

    if fd_delta > max_fd_delta:
        violations.append(
            f"file descriptor leak: delta={fd_delta} (before={before['fd_count']}, "
            f"after={after['fd_count']}, max={max_fd_delta})"
        )
    if thread_delta > max_thread_delta:
        violations.append(
            f"thread leak: delta={thread_delta} (before={before['threads']}, "
            f"after={after['threads']}, max={max_thread_delta})"
        )
    if int(after["open_docs"]) != 0:
        violations.append(f"dangling open documents after cleanup: {after['open_docs']}")
    if int(after["scratch_entries"]) != 0:
        violations.append(f"leftover temp files in scratch dir: {after['scratch_entries']}")
    if rss_per_cycle > max_rss_kib_per_cycle:
        violations.append(
            f"RSS memory growth exceeded ceiling: {rss_per_cycle:.1f} KiB/cycle "
            f"(total delta={rss_delta} KiB over {measured} cycles, "
            f"max={max_rss_kib_per_cycle:.1f} KiB/cycle)"
        )
    return violations


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("freecad_cmd", help="Path to FreeCADCmd executable")
    parser.add_argument("--warmup", type=int, default=5)
    parser.add_argument("--measured", type=int, default=20)
    parser.add_argument("--max-fd-delta", type=int, default=0)
    parser.add_argument("--max-thread-delta", type=int, default=0)
    parser.add_argument("--max-rss-kib-per-cycle", type=float, default=2048.0)
    args = parser.parse_args(argv)

    exe = Path(args.freecad_cmd)
    if not exe.is_file() or not os.access(exe, os.X_OK):
        print(f"FATAL: FreeCADCmd not executable: {exe}", file=sys.stderr)
        return 2

    sandbox = Path(tempfile.mkdtemp(prefix="fc-leak-env-"))
    try:
        home = sandbox / "home"
        data = sandbox / "data"
        tmp = sandbox / "tmp"
        for d in (home, data, tmp):
            d.mkdir(parents=True, exist_ok=True)
        driver = sandbox / "leak_driver.py"
        driver.write_text(_LEAK_DRIVER, encoding="utf-8")
        report_path = sandbox / "report.json"
        env = os.environ.copy()
        env.update(
            HOME=str(home),
            TMPDIR=str(tmp),
            TEMP=str(tmp),
            TMP=str(tmp),
            XDG_CONFIG_HOME=str(home),
            XDG_DATA_HOME=str(data),
            FREECAD_USER_HOME=str(home),
            FREECAD_USER_DATA=str(data),
            FC_LEAK_REPORT=str(report_path),
            FC_LEAK_WARMUP=str(args.warmup),
            FC_LEAK_MEASURED=str(args.measured),
        )
        # OpenCASCADE's TBB pool starts its workers on demand, up to the number
        # of usable CPUs. On a loaded machine the last one can start after the
        # warmup and look like a leaked thread. With two CPUs the pool has one
        # worker, which the first boolean operation starts.
        os.sched_setaffinity(0, sorted(os.sched_getaffinity(0))[:2])
        proc = subprocess.run(
            [str(exe), "-c", f"exec(open({str(driver)!r}).read())"],
            env=env,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            errors="replace",
            timeout=240.0,
            check=False,
        )
        require_clean(proc.stdout)
        if proc.returncode != 0 or not report_path.is_file():
            print(f"FATAL: leak probe exited {proc.returncode}", file=sys.stderr)
            print(proc.stdout[-1500:], file=sys.stderr)
            return 1
        report = json.loads(report_path.read_text(encoding="utf-8"))
    finally:
        shutil.rmtree(sandbox, ignore_errors=True)

    before = report.get("before", {})
    after = report.get("after", {})
    print(
        f"Resource leak sample ({args.warmup} warmup + {args.measured} measured cycles): "
        f"before={before} after={after}",
        flush=True,
    )
    violations = evaluate_leak_report(
        report,
        max_fd_delta=args.max_fd_delta,
        max_thread_delta=args.max_thread_delta,
        max_rss_kib_per_cycle=args.max_rss_kib_per_cycle,
    )
    if violations:
        for item in violations:
            print(f"FAIL: {item}", file=sys.stderr)
        return 1
    print("resource-leaks: PASS", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())

#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Performance and responsiveness regression gate against FreeCADCmd.

Measures cold startup latency, parametric expression chain recompute latency,
Part solid/boolean recompute throughput, and .FCStd save/reopen roundtrip time
against explicit budgets in ``perf-budgets.json``. Fails closed on missing
metrics, invalid geometry/recompute failures, or budget violations.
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
import time

_BENCH_DRIVER = r"""
import json
import os
import sys
import tempfile
import time
import traceback
from pathlib import Path

import FreeCAD as App
import Part

report_path = Path(os.environ["FC_PERF_REPORT"])
scratch = Path(tempfile.mkdtemp(prefix="fc-perf-"))
result = {"ok": False, "metrics": {}, "error": None}
try:
    # 1. Parametric 60-node expression dependency chain build + recompute.
    doc_chain = App.newDocument("PerfChain")
    t0 = time.perf_counter()
    prev = None
    for idx in range(60):
        obj = doc_chain.addObject("App::FeaturePython", f"Node{idx:02d}")
        obj.addProperty("App::PropertyFloat", "Val")
        if prev is None:
            obj.Val = 1.5
        else:
            obj.setExpression("Val", f"{prev.Name}.Val + 1.0")
        prev = obj
    doc_chain.recompute()
    chain_sec = time.perf_counter() - t0
    final_val = float(prev.Val)
    if abs(final_val - 60.5) > 1e-6:
        raise RuntimeError(f"chain final value mismatch: expected 60.5, got {final_val}")
    App.closeDocument(doc_chain.Name)

    # Load Part/OCCT through a small, separate recompute before timed work.
    doc_warmup = App.newDocument("PerfPartWarmup")
    box_a = doc_warmup.addObject("Part::Box", "WarmupBoxA")
    box_b = doc_warmup.addObject("Part::Box", "WarmupBoxB")
    box_b.Placement.Base = App.Vector(1.0, 0.0, 0.0)
    warmup_fuse = doc_warmup.addObject("Part::MultiFuse", "WarmupFuse")
    warmup_fuse.Shapes = [box_a, box_b]
    t0 = time.perf_counter()
    doc_warmup.recompute()
    part_warmup_sec = time.perf_counter() - t0
    if warmup_fuse.Shape.isNull() or warmup_fuse.Shape.Volume <= 0:
        raise RuntimeError("invalid warmup fused solid")
    # Exercise save/reopen separately before measuring the real roundtrip.
    warmup_path = scratch / "perf_warmup.FCStd"
    t0 = time.perf_counter()
    doc_warmup.saveAs(str(warmup_path))
    App.closeDocument(doc_warmup.Name)
    reopened_warmup = App.openDocument(str(warmup_path))
    reopened_warmup.recompute()
    save_reopen_warmup_sec = time.perf_counter() - t0
    reopened_warmup_fuse = reopened_warmup.getObject("WarmupFuse")
    if reopened_warmup_fuse is None or reopened_warmup_fuse.Shape.Volume <= 0:
        raise RuntimeError("reopened warmup fused solid missing or empty")
    App.closeDocument(reopened_warmup.Name)

    # 2. Part primitives + boolean fuse recompute throughput.
    doc_part = App.newDocument("PerfPart")
    t0 = time.perf_counter()
    boxes = []
    for idx in range(25):
        b = doc_part.addObject("Part::Box", f"Box{idx:02d}")
        b.Length = 10.0 + (idx % 5)
        b.Width = 8.0
        b.Height = 6.0
        b.Placement.Base = App.Vector(idx * 5.0, 0.0, 0.0)
        boxes.append(b)
    fuse = doc_part.addObject("Part::MultiFuse", "ChainFuse")
    fuse.Shapes = boxes[:6]
    doc_part.recompute()
    part_sec = time.perf_counter() - t0
    if fuse.Shape.isNull() or fuse.Shape.Volume <= 0:
        raise RuntimeError(f"invalid fused solid volume: {fuse.Shape.Volume}")

    # 3. Document save + close + reopen + recompute roundtrip.
    fcstd = scratch / "perf_roundtrip.FCStd"
    t0 = time.perf_counter()
    doc_part.saveAs(str(fcstd))
    App.closeDocument(doc_part.Name)
    reopened = App.openDocument(str(fcstd))
    reopened.recompute()
    roundtrip_sec = time.perf_counter() - t0
    reopened_fuse = reopened.getObject("ChainFuse")
    if reopened_fuse is None or reopened_fuse.Shape.Volume <= 0:
        raise RuntimeError("reopened fused solid missing or empty")
    App.closeDocument(reopened.Name)

    result["metrics"] = {
        "chain_recompute_sec": round(chain_sec, 4),
        "part_warmup_sec": round(part_warmup_sec, 4),
        "save_reopen_warmup_sec": round(save_reopen_warmup_sec, 4),
        "part_primitives_recompute_sec": round(part_sec, 4),
        "save_reopen_roundtrip_sec": round(roundtrip_sec, 4),
    }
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


def _sandbox_env(sandbox: Path) -> dict[str, str]:
    home = sandbox / "home"
    data = sandbox / "data"
    tmp = sandbox / "tmp"
    for d in (home, data, tmp):
        d.mkdir(parents=True, exist_ok=True)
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
    )
    return env


def load_budgets(path: Path) -> dict[str, float]:
    data = json.loads(path.read_text(encoding="utf-8"))
    if data.get("schema_version") != 1 or not isinstance(data.get("budgets_sec"), dict):
        raise ValueError(f"invalid perf budgets schema in {path}")
    budgets: dict[str, float] = {}
    for key, val in data["budgets_sec"].items():
        if not isinstance(val, (int, float)) or isinstance(val, bool) or val <= 0:
            raise ValueError(f"invalid budget for {key!r}: {val!r}")
        budgets[key] = float(val)
    return budgets


def evaluate_metrics(
    metrics: dict[str, float], budgets: dict[str, float], *, multiplier: float = 1.0
) -> list[str]:
    if multiplier <= 0:
        raise ValueError(f"multiplier must be positive, got {multiplier}")
    violations: list[str] = []
    for key, limit in budgets.items():
        if key not in metrics:
            violations.append(f"missing required metric {key!r}")
            continue
        actual = float(metrics[key])
        ceiling = limit * multiplier
        if actual > ceiling:
            violations.append(
                f"{key} exceeded budget: actual={actual:.4f}s > ceiling={ceiling:.4f}s "
                f"(base={limit:.4f}s x {multiplier:g})"
            )
    return violations


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("freecad_cmd", help="Path to FreeCADCmd executable")
    parser.add_argument(
        "--budgets",
        type=Path,
        default=Path(__file__).with_name("perf-budgets.json"),
    )
    parser.add_argument(
        "--multiplier",
        type=float,
        default=float(os.environ.get("FREECAD_PERF_BUDGET_MULTIPLIER", "1.0")),
    )
    parser.add_argument("--metrics-out", type=Path, default=None)
    args = parser.parse_args(argv)

    exe = Path(args.freecad_cmd)
    if not exe.is_file() or not os.access(exe, os.X_OK):
        print(f"FATAL: FreeCADCmd not executable: {exe}", file=sys.stderr)
        return 2

    try:
        budgets = load_budgets(args.budgets)
    except (OSError, ValueError, json.JSONDecodeError) as exc:
        print(f"FATAL: {exc}", file=sys.stderr)
        return 2

    sandbox = Path(tempfile.mkdtemp(prefix="fc-perf-env-"))
    try:
        env = _sandbox_env(sandbox)
        # Measure startup latency.
        t0 = time.perf_counter()
        start_proc = subprocess.run(
            [str(exe), "-c", "import FreeCAD; print('PERF_STARTUP_OK')"],
            env=env,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            errors="replace",
            timeout=max(60.0, budgets.get("startup_sec", 15.0) * args.multiplier * 2),
            check=False,
        )
        require_clean(start_proc.stdout)
        startup_sec = round(time.perf_counter() - t0, 4)
        if start_proc.returncode != 0 or "PERF_STARTUP_OK" not in start_proc.stdout:
            print(f"FATAL: FreeCADCmd startup probe failed (rc={start_proc.returncode})", file=sys.stderr)
            print(start_proc.stdout[-1000:], file=sys.stderr)
            return 1

        driver = sandbox / "bench.py"
        driver.write_text(_BENCH_DRIVER, encoding="utf-8")
        report_path = sandbox / "report.json"
        env["FC_PERF_REPORT"] = str(report_path)
        proc = subprocess.run(
            [str(exe), "-c", f"exec(open({str(driver)!r}).read())"],
            env=env,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            errors="replace",
            timeout=180.0,
            check=False,
        )
        require_clean(proc.stdout)
        if proc.returncode != 0 or not report_path.is_file():
            print(f"FATAL: perf benchmark process failed (rc={proc.returncode})", file=sys.stderr)
            print(proc.stdout[-1500:], file=sys.stderr)
            return 1
        report = json.loads(report_path.read_text(encoding="utf-8"))
        if not report.get("ok"):
            print(f"FATAL: perf benchmark error:\n{report.get('error')}", file=sys.stderr)
            return 1
        metrics = dict(report["metrics"])
        metrics["startup_sec"] = startup_sec
    finally:
        shutil.rmtree(sandbox, ignore_errors=True)

    if args.metrics_out:
        args.metrics_out.write_text(json.dumps(metrics, indent=2, sort_keys=True) + "\n", encoding="utf-8")

    print("Performance metrics:", json.dumps(metrics, sort_keys=True), flush=True)
    violations = evaluate_metrics(metrics, budgets, multiplier=args.multiplier)
    if violations:
        for item in violations:
            print(f"FAIL: {item}", file=sys.stderr)
        return 1
    print(f"perf-responsiveness: PASS (multiplier={args.multiplier:g})", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())

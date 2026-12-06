#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Cross-document concurrency & multi-process stress gate driven via FreeCADCmd.

Runs two real FreeCAD stress phases:
  1. Multi-document cross-link graph stress inside FreeCADCmd: constructs a
     4-document chain (DocA -> DocB -> DocC -> DocD) with cross-document
     expressions + Part geometry, repeatedly mutates, recomputes, saves,
     reopens, and validates propagated values and clean teardown.
  2. Multi-process concurrent FreeCADCmd worker stress: spawns N parallel
     FreeCADCmd instances simultaneously creating, recomputing, saving, and
     reopening independent documents in shared/isolated scratch spaces to catch
     file-lock, temp-file, or startup concurrency regressions.

Fails closed on any non-zero exit, missing sentinel JSON report, timeout, or
mismatch in expected geometric/expression values.
"""
from __future__ import annotations

import argparse
from concurrent.futures import ThreadPoolExecutor, as_completed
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

_CROSS_DOC_DRIVER = r"""
import gc
import json
import os
import sys
import tempfile
import traceback
from pathlib import Path

import FreeCAD as App

report_path = Path(os.environ["FC_STRESS_REPORT"])
iterations = int(os.environ.get("FC_STRESS_ITERATIONS", "8"))
worker_id = os.environ.get("FC_STRESS_WORKER", "main")
scratch = Path(tempfile.mkdtemp(prefix=f"fc-xdoc-{worker_id}-"))

result = {"ok": False, "worker": worker_id, "iterations": 0, "error": None}
try:
    for it in range(iterations):
        suffix = f"{worker_id}_{it}"
        docs = []
        paths = []
        for idx in range(4):
            name = f"XDoc_{suffix}_{idx}"
            doc = App.newDocument(name)
            box = doc.addObject("Part::Box", "Block")
            base = float(10 + it + idx)
            box.Length = base
            box.Width = 5.0 + idx
            box.Height = 3.0 + idx
            path = scratch / f"{name}.FCStd"
            doc.saveAs(str(path))
            if idx > 0:
                prev = docs[idx - 1]
                box.setExpression("Length", f"{prev.Name}#Block.Length + 2 mm")
            docs.append(doc)
            paths.append(path)

        # Recompute in dependency order and verify cross-document propagation.
        for idx, doc in enumerate(docs):
            recomputed = doc.recompute()
            if recomputed < 0:
                raise RuntimeError(f"recompute returned {recomputed} for {doc.Name}")
            box = doc.getObject("Block")
            if not box.isValid() or box.Shape.isNull():
                raise RuntimeError(f"invalid shape in {doc.Name}")
            expected_len = float(10 + it) + 2.0 * idx
            actual_len = float(box.Length.Value)
            if abs(actual_len - expected_len) > 1e-6:
                raise RuntimeError(
                    f"iteration {it} doc {idx}: expected Length={expected_len}, got {actual_len}"
                )

        # Mutate root parameter and re-propagate across all 4 linked documents.
        docs[0].getObject("Block").Length = float(25 + it)
        for idx, doc in enumerate(docs):
            doc.recompute()
            expected_len = float(25 + it) + 2.0 * idx
            actual_len = float(doc.getObject("Block").Length.Value)
            if abs(actual_len - expected_len) > 1e-6:
                raise RuntimeError(
                    f"re-propagate iter {it} doc {idx}: expected {expected_len}, got {actual_len}"
                )

        # Save all documents, close in reverse order, reopen and verify values.
        for doc, path in zip(docs, paths):
            doc.saveAs(str(path))
        doc_names = [doc.Name for doc in docs]
        for name in reversed(doc_names):
            App.closeDocument(name)
        if App.listDocuments():
            raise RuntimeError(f"dangling documents after close: {list(App.listDocuments())}")

        reopened = [App.openDocument(str(path)) for path in paths]
        for idx, doc in enumerate(reopened):
            doc.recompute()
            expected_len = float(25 + it) + 2.0 * idx
            actual_len = float(doc.getObject("Block").Length.Value)
            if abs(actual_len - expected_len) > 1e-6:
                raise RuntimeError(
                    f"reopen iter {it} doc {idx}: expected {expected_len}, got {actual_len}"
                )
        for doc in reversed(reopened):
            App.closeDocument(doc.Name)
        if App.listDocuments():
            raise RuntimeError(f"dangling documents after reopen close: {list(App.listDocuments())}")
        gc.collect()
        result["iterations"] = it + 1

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


def _run_worker(
    freecad_cmd: str, worker_id: str, iterations: int, timeout: float
) -> tuple[str, int, dict | None, str, float]:
    sandbox = Path(tempfile.mkdtemp(prefix=f"fc-xdoc-env-{worker_id}-"))
    started = time.monotonic()
    try:
        driver = sandbox / "driver.py"
        driver.write_text(_CROSS_DOC_DRIVER, encoding="utf-8")
        report = sandbox / "report.json"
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
            FC_STRESS_REPORT=str(report),
            FC_STRESS_ITERATIONS=str(iterations),
            FC_STRESS_WORKER=worker_id,
        )
        try:
            proc = subprocess.run(
                [freecad_cmd, "-c", f"exec(open({str(driver)!r}).read())"],
                env=env,
                stdin=subprocess.DEVNULL,
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                text=True,
                errors="replace",
                timeout=timeout,
                check=False,
            )
        except subprocess.TimeoutExpired:
            return worker_id, 124, None, f"timed out after {timeout:g}s", time.monotonic() - started
        parsed = None
        if report.is_file():
            try:
                parsed = json.loads(report.read_text(encoding="utf-8"))
            except (OSError, json.JSONDecodeError):
                parsed = None
        return worker_id, proc.returncode, parsed, proc.stdout, time.monotonic() - started
    finally:
        shutil.rmtree(sandbox, ignore_errors=True)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("freecad_cmd", help="Path to FreeCADCmd executable")
    parser.add_argument("--workers", type=int, default=4)
    parser.add_argument("--iterations", type=int, default=6)
    parser.add_argument("--timeout", type=float, default=300.0)
    args = parser.parse_args(argv)

    if args.workers < 1 or args.iterations < 1:
        print("FATAL: --workers and --iterations must be >= 1", file=sys.stderr)
        return 2
    exe = Path(args.freecad_cmd)
    if not exe.is_file() or not os.access(exe, os.X_OK):
        print(f"FATAL: FreeCADCmd not executable: {exe}", file=sys.stderr)
        return 2

    started = time.monotonic()
    print(
        f"== Cross-document stress: {args.workers} parallel FreeCADCmd workers x "
        f"{args.iterations} 4-doc chain cycles ==",
        flush=True,
    )
    failures: list[str] = []
    total_cycles = 0
    with ThreadPoolExecutor(max_workers=args.workers) as pool:
        futs = [
            pool.submit(_run_worker, str(exe), f"w{idx}", args.iterations, args.timeout)
            for idx in range(args.workers)
        ]
        for fut in as_completed(futs):
            wid, rc, report, out, elapsed = fut.result()
            require_clean(out)
            if rc != 0 or not report or not report.get("ok") or report.get("iterations") != args.iterations:
                err = (report or {}).get("error") or out[-1000:]
                failures.append(f"worker {wid} failed (rc={rc}, report={report}):\n{err}")
                print(f"  [FAIL] {wid} rc={rc} ({elapsed:.1f}s)", flush=True)
            else:
                total_cycles += int(report["iterations"])
                print(f"  [PASS] {wid}: {report['iterations']} cycles ({elapsed:.1f}s)", flush=True)

    wall = time.monotonic() - started
    if failures:
        for msg in failures:
            print(f"FATAL: {msg}", file=sys.stderr)
        return 1
    print(
        f"cross-doc-stress: PASS (workers={args.workers}, total_cycles={total_cycles}, "
        f"wall={wall:.1f}s)",
        flush=True,
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())

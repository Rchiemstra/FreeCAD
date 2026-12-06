#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Backward compatibility gate: open, recompute, and round-trip legacy .FCStd models.

Drives ``FreeCADCmd`` over every fixture listed in
``backward-compat-manifest.json``. Fails closed if any manifest file is missing,
fails to open, loses objects across save/reopen, or produces recompute errors.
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

_COMPAT_DRIVER = r"""
import gc
import json
import os
import sys
import tempfile
import traceback
from pathlib import Path

import FreeCAD as App

manifest_path = Path(os.environ["FC_COMPAT_MANIFEST"])
repo_root = Path(os.environ["FC_COMPAT_REPO_ROOT"])
report_path = Path(os.environ["FC_COMPAT_REPORT"])
scratch = Path(tempfile.mkdtemp(prefix="fc-compat-"))

fixtures = json.loads(manifest_path.read_text(encoding="utf-8"))["fixtures"]
results = []
overall_ok = True

try:
    for idx, entry in enumerate(fixtures):
        rel = entry["path"]
        full = repo_root / rel
        rec = {"path": rel, "ok": False, "objects": 0, "error": None}
        try:
            if not full.is_file():
                raise FileNotFoundError(f"missing fixture: {full}")
            doc = App.openDocument(str(full))
            if doc is None:
                raise RuntimeError("openDocument returned None")
            objs = list(doc.Objects)
            rec["objects"] = len(objs)
            if len(objs) < int(entry.get("min_objects", 1)):
                raise RuntimeError(
                    f"expected >= {entry.get('min_objects', 1)} objects, found {len(objs)}"
                )
            initial_map = {obj.Name: obj.TypeId for obj in objs}

            if entry.get("recompute", True):
                doc.recompute()
                invalid = [
                    f"{obj.Name} ({obj.TypeId}): {obj.State}"
                    for obj in doc.Objects
                    if "Invalid" in getattr(obj, "State", [])
                ]
                if invalid:
                    raise RuntimeError("invalid objects after recompute: " + "; ".join(invalid))

            if entry.get("roundtrip_save", True):
                out_file = scratch / f"roundtrip_{idx}.FCStd"
                doc.saveAs(str(out_file))
                doc_name = doc.Name
                App.closeDocument(doc_name)
                reopened = App.openDocument(str(out_file))
                if reopened is None:
                    raise RuntimeError("roundtrip openDocument returned None")
                reopened_map = {obj.Name: obj.TypeId for obj in reopened.Objects}
                if reopened_map != initial_map:
                    raise RuntimeError(
                        f"object schema changed across save/reopen: "
                        f"before={len(initial_map)} after={len(reopened_map)}"
                    )
                App.closeDocument(reopened.Name)
            else:
                App.closeDocument(doc.Name)

            # Close any externally linked documents opened transitively.
            for open_name in list(App.listDocuments()):
                App.closeDocument(open_name)
            gc.collect()
            rec["ok"] = True
        except Exception:
            overall_ok = False
            rec["error"] = traceback.format_exc()
            for open_name in list(App.listDocuments()):
                try:
                    App.closeDocument(open_name)
                except Exception:
                    pass
        results.append(rec)
finally:
    try:
        import shutil as _shutil
        _shutil.rmtree(scratch, ignore_errors=True)
    except Exception:
        pass
    report_path.write_text(
        json.dumps({"ok": overall_ok, "results": results}, indent=2),
        encoding="utf-8",
    )
"""


def load_manifest(path: Path) -> list[dict]:
    data = json.loads(path.read_text(encoding="utf-8"))
    if data.get("schema_version") != 1 or not isinstance(data.get("fixtures"), list):
        raise ValueError(f"invalid backward-compat manifest schema in {path}")
    if not data["fixtures"]:
        raise ValueError(f"backward-compat manifest has zero fixtures: {path}")
    for entry in data["fixtures"]:
        if not isinstance(entry, dict) or not isinstance(entry.get("path"), str):
            raise ValueError(f"malformed fixture entry in {path}: {entry!r}")
    return data["fixtures"]


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("freecad_cmd", help="Path to FreeCADCmd executable")
    parser.add_argument(
        "--manifest",
        type=Path,
        default=Path(__file__).with_name("backward-compat-manifest.json"),
    )
    parser.add_argument(
        "--repo-root",
        type=Path,
        default=Path(__file__).resolve().parents[2],
    )
    args = parser.parse_args(argv)

    exe = Path(args.freecad_cmd)
    if not exe.is_file() or not os.access(exe, os.X_OK):
        print(f"FATAL: FreeCADCmd not executable: {exe}", file=sys.stderr)
        return 2
    try:
        fixtures = load_manifest(args.manifest)
    except (OSError, ValueError, json.JSONDecodeError) as exc:
        print(f"FATAL: {exc}", file=sys.stderr)
        return 2

    repo_root = args.repo_root.resolve()
    missing = [e["path"] for e in fixtures if not (repo_root / e["path"]).is_file()]
    if missing:
        print(f"FATAL: missing backward-compat fixture(s): {missing}", file=sys.stderr)
        return 1

    sandbox = Path(tempfile.mkdtemp(prefix="fc-compat-env-"))
    try:
        home = sandbox / "home"
        data = sandbox / "data"
        tmp = sandbox / "tmp"
        for d in (home, data, tmp):
            d.mkdir(parents=True, exist_ok=True)
        driver = sandbox / "compat_driver.py"
        driver.write_text(_COMPAT_DRIVER, encoding="utf-8")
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
            FC_COMPAT_MANIFEST=str(args.manifest.resolve()),
            FC_COMPAT_REPO_ROOT=str(repo_root),
            FC_COMPAT_REPORT=str(report_path),
        )
        proc = subprocess.run(
            [str(exe), "-c", f"exec(open({str(driver)!r}).read())"],
            env=env,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            errors="replace",
            timeout=300.0,
            check=False,
        )
        require_clean(proc.stdout)
        if proc.returncode != 0 or not report_path.is_file():
            print(f"FATAL: backward-compat process exited {proc.returncode}", file=sys.stderr)
            print(proc.stdout[-1500:], file=sys.stderr)
            return 1
        report = json.loads(report_path.read_text(encoding="utf-8"))
    finally:
        shutil.rmtree(sandbox, ignore_errors=True)

    results = report.get("results", [])
    passed = 0
    failed = 0
    for rec in results:
        if rec.get("ok"):
            passed += 1
            print(f"  [PASS] {rec['path']} (objects={rec['objects']})", flush=True)
        else:
            failed += 1
            print(f"  [FAIL] {rec['path']}:\n{rec.get('error')}", file=sys.stderr)

    if not report.get("ok") or failed > 0 or passed != len(fixtures):
        print(
            f"backward-compat: FAIL (passed={passed}/{len(fixtures)}, failed={failed})",
            file=sys.stderr,
        )
        return 1
    print(f"backward-compat: PASS ({passed}/{len(fixtures)} legacy fixtures)", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())

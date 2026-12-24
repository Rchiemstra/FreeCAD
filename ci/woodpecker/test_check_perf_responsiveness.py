# SPDX-License-Identifier: LGPL-2.1-or-later
"""Offline tests for the performance-budget gate. No FreeCAD process is started."""

from __future__ import annotations

import importlib.util
import json
import os
from pathlib import Path
import stat
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

SCRIPT = Path(__file__).with_name("check-perf-responsiveness.py")
BUDGETS = Path(__file__).with_name("perf-budgets.json")


def load():
    spec = importlib.util.spec_from_file_location("check_perf_responsiveness_edges", SCRIPT)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def write_exe(path: Path, body: str) -> None:
    path.write_text("#!" + sys.executable + "\n" + body, encoding="utf-8")
    path.chmod(path.stat().st_mode | stat.S_IEXEC)


class PerfResponsivenessTests(unittest.TestCase):
    def setUp(self):
        self.mod = load()

    def test_budget_schema_and_multiplier_edges(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            version = root / "version.json"
            version.write_text(json.dumps({"schema_version": 2, "budgets_sec": {}}), encoding="utf-8")
            with self.assertRaises(ValueError):
                self.mod.load_budgets(version)
            shape = root / "shape.json"
            shape.write_text(json.dumps({"schema_version": 1, "budgets_sec": []}), encoding="utf-8")
            with self.assertRaises(ValueError):
                self.mod.load_budgets(shape)
            kinds = root / "kinds.json"
            kinds.write_text(
                json.dumps({"schema_version": 1, "budgets_sec": {"startup_sec": "slow"}}),
                encoding="utf-8",
            )
            with self.assertRaises(ValueError):
                self.mod.load_budgets(kinds)
            boolean = root / "bool.json"
            boolean.write_text(
                json.dumps({"schema_version": 1, "budgets_sec": {"startup_sec": True}}),
                encoding="utf-8",
            )
            with self.assertRaises(ValueError):
                self.mod.load_budgets(boolean)
            negative = root / "negative.json"
            negative.write_text(
                json.dumps({"schema_version": 1, "budgets_sec": {"startup_sec": 0}}),
                encoding="utf-8",
            )
            with self.assertRaises(ValueError):
                self.mod.load_budgets(negative)
        budgets = {"startup_sec": 1.0}
        with self.assertRaises(ValueError):
            self.mod.evaluate_metrics({"startup_sec": 0.1}, budgets, multiplier=0)
        self.assertEqual(self.mod.evaluate_metrics({"startup_sec": 0.1}, budgets, multiplier=2), [])

    def test_main_startup_benchmark_and_budget_outcomes(self):
        self.assertEqual(self.mod.main(["/no/such/FreeCADCmd"]), 2)
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            plain = root / "plain"
            plain.write_text("nope", encoding="utf-8")
            self.assertEqual(self.mod.main([str(plain)]), 2)
            bad = root / "bad.json"
            bad.write_text("{", encoding="utf-8")
            exe = root / "FreeCADCmd"
            write_exe(
                exe,
                "import json, os, sys\n"
                "from pathlib import Path\n"
                "mode = os.environ.get('FC_PERF_MODE', 'pass')\n"
                "if mode == 'coin':\n"
                "    print('Coin error: clean report must not allow this')\n"
                "joined = ' '.join(sys.argv)\n"
                "if 'PERF_STARTUP_OK' in joined:\n"
                "    if mode == 'startup-rc':\n"
                "        sys.exit(9)\n"
                "    if mode == 'startup-text':\n"
                "        print('nope')\n"
                "        sys.exit(0)\n"
                "    print('PERF_STARTUP_OK')\n"
                "    sys.exit(0)\n"
                "if mode == 'bench-rc':\n"
                "    sys.exit(8)\n"
                "if mode == 'noreport':\n"
                "    sys.exit(0)\n"
                "report = Path(os.environ['FC_PERF_REPORT'])\n"
                "if mode == 'bench-error':\n"
                "    report.write_text(json.dumps({'ok': False, 'error': 'bad fuse'}))\n"
                "    sys.exit(0)\n"
                "metrics = {\n"
                "    'chain_recompute_sec': 0.1,\n"
                "    'part_primitives_recompute_sec': 0.1,\n"
                "    'save_reopen_roundtrip_sec': 0.1,\n"
                "}\n"
                "if mode == 'slow':\n"
                "    metrics = {key: 1000.0 for key in metrics}\n"
                "if mode == 'missing-metric':\n"
                "    metrics.pop('chain_recompute_sec')\n"
                "report.write_text(json.dumps({'ok': True, 'metrics': metrics}))\n",
            )
            common = [str(exe), "--budgets", str(BUDGETS)]
            out = root / "metrics.json"
            with mock.patch.dict(os.environ, {"FC_PERF_MODE": "pass"}):
                self.assertEqual(self.mod.main([*common, "--metrics-out", str(out)]), 0)
            self.assertIn("startup_sec", json.loads(out.read_text(encoding="utf-8")))
            with mock.patch.dict(os.environ, {"FC_PERF_MODE": "coin"}):
                with self.assertRaisesRegex(ValueError, "Coin error is never allowed"):
                    self.mod.main(common)
            for mode in ("startup-rc", "startup-text", "bench-rc", "noreport", "bench-error", "slow", "missing-metric"):
                with self.subTest(mode=mode), mock.patch.dict(os.environ, {"FC_PERF_MODE": mode}):
                    self.assertEqual(self.mod.main(common), 1)
            self.assertEqual(self.mod.main([str(exe), "--budgets", str(bad)]), 2)
            with mock.patch.dict(os.environ, {"FREECAD_PERF_BUDGET_MULTIPLIER": "3", "FC_PERF_MODE": "pass"}):
                self.assertEqual(self.mod.main(common), 0)

    def test_first_part_recompute_is_reported_outside_timed_work(self):
        clock = [0.0]
        part_recomputes = []
        documents = {}
        saved = {}
        events = []
        save_count = [0]
        open_count = [0]

        class Feature:
            def __init__(self, kind, name):
                self.Name = name
                self.kind = kind
                self.Val = 60.5
                self.Placement = mock.Mock()
                self.Shape = mock.Mock(Volume=1.0)
                self.Shape.isNull.return_value = False

            def addProperty(self, *args):
                pass

            def setExpression(self, *args):
                self.Val = 60.5

        class Document:
            def __init__(self, name):
                self.Name = name
                self.objects = {}

            def addObject(self, kind, name):
                obj = Feature(kind, name)
                self.objects[name] = obj
                return obj

            def recompute(self):
                if any(name.startswith("Part::") for name in self.kinds):
                    part_recomputes.append(self.Name)
                    clock[0] += 100.0 if len(part_recomputes) == 1 else 1.0

            @property
            def kinds(self):
                return [obj.kind for obj in self.objects.values()]

            def saveAs(self, path):
                save_count[0] += 1
                clock[0] += 50.0 if save_count[0] == 1 else 2.0
                saved[path] = dict(self.objects)

            def getObject(self, name):
                return self.objects.get(name)

        def new_document(name):
            events.append(("new", name))
            doc = Document(name)
            documents[name] = doc
            return doc

        def close_document(name):
            events.append(("close", name))
            documents.pop(name)

        def open_document(path):
            open_count[0] += 1
            clock[0] += 30.0 if open_count[0] == 1 else 3.0
            doc = new_document("ReopenedWarmup" if open_count[0] == 1 else "Reopened")
            doc.objects = dict(saved[path])
            return doc

        app = mock.MagicMock()
        app.newDocument.side_effect = new_document
        app.closeDocument.side_effect = close_document
        app.openDocument.side_effect = open_document
        app.listDocuments.side_effect = lambda: dict(documents)
        with tempfile.TemporaryDirectory() as tmp, \
             mock.patch.dict(sys.modules, {"FreeCAD": app, "Part": mock.MagicMock()}), \
             mock.patch.dict(os.environ, {"FC_PERF_REPORT": str(Path(tmp) / "report.json")}), \
             mock.patch("time.perf_counter", side_effect=lambda: clock[0]):
            exec(self.mod._BENCH_DRIVER, {})
            report = json.loads((Path(tmp) / "report.json").read_text())
        self.assertTrue(report["ok"], report["error"])
        self.assertEqual(report["metrics"]["part_primitives_recompute_sec"], 1.0)
        self.assertEqual(report["metrics"]["part_warmup_sec"], 100.0)
        self.assertEqual(report["metrics"]["save_reopen_roundtrip_sec"], 6.0)
        self.assertEqual(report["metrics"]["save_reopen_warmup_sec"], 81.0)
        self.assertEqual(part_recomputes, ["PerfPartWarmup", "ReopenedWarmup", "PerfPart", "Reopened"])
        self.assertLess(events.index(("close", "ReopenedWarmup")), events.index(("new", "PerfPart")))

    def test_program_entry_point(self):
        result = subprocess.run(
            [sys.executable, str(SCRIPT), "/no/such/FreeCADCmd"],
            capture_output=True,
            text=True,
            check=False,
            env=dict(os.environ, PYTHONDONTWRITEBYTECODE="1"),
        )
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertIn("FATAL", result.stderr)

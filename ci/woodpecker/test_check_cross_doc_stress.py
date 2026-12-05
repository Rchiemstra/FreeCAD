# SPDX-License-Identifier: LGPL-2.1-or-later
"""Offline tests for the cross-document stress gate and its FreeCAD driver."""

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

SCRIPT = Path(__file__).with_name("check-cross-doc-stress.py")


def load():
    spec = importlib.util.spec_from_file_location("check_cross_doc_stress_edges", SCRIPT)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def write_exe(path: Path, body: str) -> None:
    path.write_text("#!" + sys.executable + "\n" + body, encoding="utf-8")
    path.chmod(path.stat().st_mode | stat.S_IEXEC)


FAKE_FREECAD = r'''
import json
from pathlib import Path

class Prop:
    def __init__(self, value):
        self.Value = float(value)

class Shape:
    def isNull(self):
        return False

class Box:
    def __init__(self, name):
        self.Name = name
        self.TypeId = "Part::Box"
        self.Shape = Shape()
        self.State = []
        self._expr = {}
        self.Length = Prop(0)
    def __setattr__(self, key, value):
        if key == "Length" and not isinstance(value, Prop):
            value = Prop(value)
        object.__setattr__(self, key, value)
    def setExpression(self, prop, expr):
        self._expr[prop] = expr
    def isValid(self):
        return True

class Doc:
    def __init__(self, name):
        self.Name = name
        self.Objects = []
        self._by = {}
    def addObject(self, _typ, name):
        obj = Box(name)
        self.Objects.append(obj)
        self._by[name] = obj
        return obj
    def getObject(self, name):
        return self._by[name]
    def recompute(self):
        box = self.getObject("Block")
        expr = box._expr.get("Length")
        if expr:
            doc_name = expr.split("#", 1)[0]
            other = App.docs[doc_name].getObject("Block")
            box.Length = other.Length.Value + 2.0
        return 1
    def saveAs(self, path):
        box = self.getObject("Block")
        Path(path).write_text(json.dumps({
            "name": self.Name,
            "length": box.Length.Value,
            "expr": box._expr.get("Length"),
        }))

class App:
    docs = {}
    @staticmethod
    def newDocument(name):
        doc = Doc(name)
        App.docs[name] = doc
        return doc
    @staticmethod
    def openDocument(path):
        data = json.loads(Path(path).read_text())
        doc = App.newDocument(data["name"] + "_re")
        box = doc.addObject("Part::Box", "Block")
        box.Length = data["length"]
        return doc
    @staticmethod
    def closeDocument(name):
        App.docs.pop(name, None)
    @staticmethod
    def listDocuments():
        return list(App.docs)

def newDocument(name):
    return App.newDocument(name)

def openDocument(path):
    return App.openDocument(path)

def closeDocument(name):
    return App.closeDocument(name)

def listDocuments():
    return App.listDocuments()
'''


class CrossDocStressTests(unittest.TestCase):
    def setUp(self):
        self.mod = load()

    def test_driver_string_completes_one_chain_with_a_fake_freecad(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "FreeCAD.py").write_text(FAKE_FREECAD, encoding="utf-8")
            driver = root / "driver.py"
            driver.write_text(self.mod._CROSS_DOC_DRIVER, encoding="utf-8")
            report = root / "report.json"
            env = dict(
                os.environ,
                PYTHONPATH=str(root),
                FC_STRESS_REPORT=str(report),
                FC_STRESS_ITERATIONS="1",
                FC_STRESS_WORKER="main",
                PYTHONDONTWRITEBYTECODE="1",
            )
            result = subprocess.run(
                [sys.executable, str(driver)],
                env=env,
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            payload = json.loads(report.read_text(encoding="utf-8"))
            self.assertTrue(payload["ok"], payload)
            self.assertEqual(payload["iterations"], 1)

    def test_worker_reports_timeout_missing_and_invalid_json(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            sleepy = root / "sleepy"
            write_exe(sleepy, "import time\ntime.sleep(5)\n")
            worker, rc, report, err, _elapsed = self.mod._run_worker(str(sleepy), "w0", 1, 0.2)
            self.assertEqual((worker, rc, report), ("w0", 124, None))
            self.assertIn("timed out", err)
            quiet = root / "quiet"
            write_exe(quiet, "import sys\nsys.exit(0)\n")
            _worker, rc, report, _err, _elapsed = self.mod._run_worker(str(quiet), "w1", 1, 5)
            self.assertEqual(rc, 0)
            self.assertIsNone(report)
            broken = root / "broken"
            write_exe(
                broken,
                "import os\n"
                "from pathlib import Path\n"
                "Path(os.environ['FC_STRESS_REPORT']).write_text('{')\n",
            )
            _worker, rc, report, _err, _elapsed = self.mod._run_worker(str(broken), "w2", 1, 5)
            self.assertEqual(rc, 0)
            self.assertIsNone(report)

    def test_main_argument_executable_and_worker_outcomes(self):
        self.assertEqual(self.mod.main(["/no/such/FreeCADCmd", "--workers", "0"]), 2)
        self.assertEqual(self.mod.main(["/no/such/FreeCADCmd", "--iterations", "0"]), 2)
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            plain = root / "plain"
            plain.write_text("nope", encoding="utf-8")
            self.assertEqual(self.mod.main([str(plain)]), 2)
            exe = root / "FreeCADCmd"
            write_exe(
                exe,
                "import json, os, sys\n"
                "from pathlib import Path\n"
                "mode = os.environ.get('FC_STRESS_MODE', 'pass')\n"
                "if mode == 'coin':\n"
                "    print('Coin error: clean report must not allow this')\n"
                "worker = os.environ.get('FC_STRESS_WORKER', '')\n"
                "report = Path(os.environ['FC_STRESS_REPORT'])\n"
                "if mode == 'mixed' and worker == 'w1':\n"
                "    report.write_text(json.dumps({'ok': False, 'error': 'bad chain', 'iterations': 0}))\n"
                "    sys.exit(0)\n"
                "if mode == 'rc':\n"
                "    sys.exit(4)\n"
                "if mode == 'iterations':\n"
                "    report.write_text(json.dumps({'ok': True, 'iterations': 0}))\n"
                "    sys.exit(0)\n"
                "if mode == 'noerror':\n"
                "    report.write_text(json.dumps({'ok': False, 'iterations': 1}))\n"
                "    sys.exit(0)\n"
                "report.write_text(json.dumps({'ok': True, 'iterations': 1, 'error': None}))\n",
            )
            with mock.patch.dict(os.environ, {"FC_STRESS_MODE": "pass"}):
                self.assertEqual(self.mod.main([str(exe), "--workers", "1", "--iterations", "1"]), 0)
            with mock.patch.dict(os.environ, {"FC_STRESS_MODE": "coin"}):
                with self.assertRaisesRegex(ValueError, "Coin error is never allowed"):
                    self.mod.main([str(exe), "--workers", "1", "--iterations", "1"])
            with mock.patch.dict(os.environ, {"FC_STRESS_MODE": "mixed"}):
                self.assertEqual(self.mod.main([str(exe), "--workers", "2", "--iterations", "1"]), 1)
            with mock.patch.dict(os.environ, {"FC_STRESS_MODE": "rc"}):
                self.assertEqual(self.mod.main([str(exe), "--workers", "1", "--iterations", "1"]), 1)
            with mock.patch.dict(os.environ, {"FC_STRESS_MODE": "iterations"}):
                self.assertEqual(self.mod.main([str(exe), "--workers", "1", "--iterations", "1"]), 1)
            with mock.patch.dict(os.environ, {"FC_STRESS_MODE": "noerror"}):
                self.assertEqual(self.mod.main([str(exe), "--workers", "1", "--iterations", "1"]), 1)

    def test_program_entry_point(self):
        result = subprocess.run(
            [sys.executable, str(SCRIPT), "/no/such/FreeCADCmd", "--workers", "0"],
            capture_output=True,
            text=True,
            check=False,
            env=dict(os.environ, PYTHONDONTWRITEBYTECODE="1"),
        )
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertIn("FATAL", result.stderr)

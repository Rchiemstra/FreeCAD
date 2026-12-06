# SPDX-License-Identifier: LGPL-2.1-or-later
"""Offline tests for the backward-compat gate. No FreeCAD process is started."""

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

SCRIPT = Path(__file__).with_name("check-backward-compat.py")


def load():
    spec = importlib.util.spec_from_file_location("check_backward_compat_edges", SCRIPT)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def write_exe(path: Path, body: str) -> None:
    path.write_text("#!" + sys.executable + "\n" + body, encoding="utf-8")
    path.chmod(path.stat().st_mode | stat.S_IEXEC)


class BackwardCompatTests(unittest.TestCase):
    def setUp(self):
        self.mod = load()

    def test_manifest_schema_empty_and_malformed_entries_fail(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            bad_version = root / "version.json"
            bad_version.write_text(json.dumps({"schema_version": 2, "fixtures": []}), encoding="utf-8")
            with self.assertRaises(ValueError):
                self.mod.load_manifest(bad_version)
            bad_shape = root / "shape.json"
            bad_shape.write_text(json.dumps({"schema_version": 1, "fixtures": {}}), encoding="utf-8")
            with self.assertRaises(ValueError):
                self.mod.load_manifest(bad_shape)
            empty = root / "empty.json"
            empty.write_text(json.dumps({"schema_version": 1, "fixtures": []}), encoding="utf-8")
            with self.assertRaises(ValueError):
                self.mod.load_manifest(empty)
            malformed = root / "malformed.json"
            malformed.write_text(
                json.dumps({"schema_version": 1, "fixtures": ["nope", {"path": 1}]}),
                encoding="utf-8",
            )
            with self.assertRaises(ValueError):
                self.mod.load_manifest(malformed)
            missing = root / "missing.json"
            with self.assertRaises(OSError):
                self.mod.load_manifest(missing)
            broken = root / "broken.json"
            broken.write_text("{", encoding="utf-8")
            with self.assertRaises(json.JSONDecodeError):
                self.mod.load_manifest(broken)

    def _manifest(self, root: Path, names: list[str]) -> Path:
        fixtures = []
        for name in names:
            path = root / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(b"FCStd")
            fixtures.append({"path": name, "min_objects": 1})
        manifest = root / "manifest.json"
        manifest.write_text(json.dumps({"schema_version": 1, "fixtures": fixtures}), encoding="utf-8")
        return manifest

    def test_main_rejects_bad_executable_manifest_and_missing_fixtures(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            manifest = self._manifest(root, ["models/a.FCStd"])
            self.assertEqual(self.mod.main(["/no/such/FreeCADCmd", "--manifest", str(manifest)]), 2)
            plain = root / "not-exe"
            plain.write_text("nope", encoding="utf-8")
            self.assertEqual(self.mod.main([str(plain), "--manifest", str(manifest)]), 2)
            self.assertEqual(
                self.mod.main([sys.executable, "--manifest", str(root / "missing.json")]),
                2,
            )
            absent = root / "absent.json"
            absent.write_text(
                json.dumps({"schema_version": 1, "fixtures": [{"path": "gone.FCStd"}]}),
                encoding="utf-8",
            )
            exe = root / "FreeCADCmd"
            write_exe(exe, "import sys\nsys.exit(0)\n")
            self.assertEqual(
                self.mod.main([str(exe), "--manifest", str(absent), "--repo-root", str(root)]),
                1,
            )

    def test_main_reports_process_report_and_fixture_outcomes(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            manifest = self._manifest(root, ["models/a.FCStd", "models/b.FCStd"])
            exe = root / "FreeCADCmd"
            write_exe(
                exe,
                "import json, os, sys\n"
                "from pathlib import Path\n"
                "mode = os.environ.get('FC_COMPAT_MODE', 'pass')\n"
                "if mode == 'coin':\n"
                "    print('Coin error: clean report must not allow this')\n"
                "report = Path(os.environ['FC_COMPAT_REPORT'])\n"
                "manifest = json.loads(Path(os.environ['FC_COMPAT_MANIFEST']).read_text())\n"
                "rows = [{'path': item['path'], 'ok': True, 'objects': 2} for item in manifest['fixtures']]\n"
                "if mode == 'crash':\n"
                "    sys.exit(7)\n"
                "if mode == 'noreport':\n"
                "    sys.exit(0)\n"
                "if mode == 'fail-one':\n"
                "    rows[0]['ok'] = False\n"
                "    rows[0]['error'] = 'boom'\n"
                "if mode == 'short':\n"
                "    rows = rows[:1]\n"
                "ok = mode not in {'fail-one', 'not-ok'}\n"
                "report.write_text(json.dumps({'ok': ok, 'results': rows}))\n",
            )
            common = [str(exe), "--manifest", str(manifest), "--repo-root", str(root)]
            with mock.patch.dict(os.environ, {"FC_COMPAT_MODE": "coin"}):
                with self.assertRaisesRegex(ValueError, "Coin error is never allowed"):
                    self.mod.main(common)
            outcomes = (
                ("pass", 0),
                ("crash", 1),
                ("noreport", 1),
                ("fail-one", 1),
                ("short", 1),
                ("not-ok", 1),
            )
            for mode, expected in outcomes:
                with self.subTest(mode=mode), mock.patch.dict(os.environ, {"FC_COMPAT_MODE": mode}):
                    self.assertEqual(self.mod.main(common), expected)

    def test_program_entry_point_rejects_a_missing_executable(self):
        result = subprocess.run(
            [sys.executable, str(SCRIPT), "/no/such/FreeCADCmd"],
            capture_output=True,
            text=True,
            check=False,
            env=dict(os.environ, PYTHONDONTWRITEBYTECODE="1"),
        )
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertIn("FATAL", result.stderr)

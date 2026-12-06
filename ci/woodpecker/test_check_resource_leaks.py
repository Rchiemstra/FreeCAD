# SPDX-License-Identifier: LGPL-2.1-or-later
"""Offline tests for the resource-leak gate. No FreeCAD process is started."""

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

SCRIPT = Path(__file__).with_name("check-resource-leaks.py")


def load():
    spec = importlib.util.spec_from_file_location("check_resource_leaks_edges", SCRIPT)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def write_exe(path: Path, body: str) -> None:
    path.write_text("#!" + sys.executable + "\n" + body, encoding="utf-8")
    path.chmod(path.stat().st_mode | stat.S_IEXEC)


CLEAN = {
    "ok": True,
    "measured": 4,
    "before": {"fd_count": 4, "threads": 5, "rss_kib": 1000, "open_docs": 0, "scratch_entries": 0},
    "after": {"fd_count": 4, "threads": 5, "rss_kib": 1100, "open_docs": 0, "scratch_entries": 0},
}


class ResourceLeakTests(unittest.TestCase):
    def setUp(self):
        self.mod = load()

    def test_evaluator_rejects_a_failed_driver_and_a_non_positive_sample(self):
        self.assertEqual(self.mod.evaluate_leak_report({"ok": False, "error": "boom"}), ["leak driver failed: boom"])
        self.assertEqual(
            self.mod.evaluate_leak_report({"ok": True, "measured": 0, "before": {}, "after": {}}),
            ["measured cycle count must be positive"],
        )
        self.assertEqual(self.mod.evaluate_leak_report(CLEAN), [])

    def test_main_process_and_report_outcomes(self):
        self.assertEqual(self.mod.main(["/no/such/FreeCADCmd"]), 2)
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
                "mode = os.environ.get('FC_LEAK_MODE', 'pass')\n"
                "if mode == 'coin':\n"
                "    print('Coin error: clean report must not allow this')\n"
                "if mode == 'rc':\n"
                "    sys.exit(6)\n"
                "if mode == 'noreport':\n"
                "    sys.exit(0)\n"
                "report = dict(ok=True, measured=2,\n"
                "    before={'fd_count': 1, 'threads': 1, 'rss_kib': 10, 'open_docs': 0, 'scratch_entries': 0},\n"
                "    after={'fd_count': 1, 'threads': 1, 'rss_kib': 10, 'open_docs': 0, 'scratch_entries': 0})\n"
                "if mode == 'leak':\n"
                "    report['after'] = dict(report['after'], fd_count=9, threads=9, rss_kib=100000, open_docs=2, scratch_entries=3)\n"
                "Path(os.environ['FC_LEAK_REPORT']).write_text(json.dumps(report))\n",
            )
            with mock.patch.dict(os.environ, {"FC_LEAK_MODE": "pass"}):
                self.assertEqual(self.mod.main([str(exe), "--warmup", "1", "--measured", "2"]), 0)
            with mock.patch.dict(os.environ, {"FC_LEAK_MODE": "coin"}):
                with self.assertRaisesRegex(ValueError, "Coin error is never allowed"):
                    self.mod.main([str(exe), "--warmup", "1", "--measured", "2"])
            for mode in ("rc", "noreport", "leak"):
                with self.subTest(mode=mode), mock.patch.dict(os.environ, {"FC_LEAK_MODE": mode}):
                    self.assertEqual(self.mod.main([str(exe), "--warmup", "1", "--measured", "2"]), 1)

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

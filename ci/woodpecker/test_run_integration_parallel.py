# SPDX-License-Identifier: LGPL-2.1-or-later
"""Offline tests for the parallel integration runner. No FreeCAD process is started."""

from __future__ import annotations

import importlib.util
import os
from pathlib import Path
import stat
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

SCRIPT = Path(__file__).with_name("run-integration-parallel.py")

BODY = r"""
import os, sys, time
mode = os.environ.get("FC_INT_MODE", "ok")
args = sys.argv[1:]
if args == ["-t"]:
    if mode == "disc-timeout":
        time.sleep(5)
    if mode == "disc-rc":
        sys.exit(3)
    if mode == "disc-signal":
        os.kill(os.getpid(), 9)
    if mode == "disc-bad":
        print("Banner only")
        sys.exit(0)
    print("Registered test units:\n\nModA\nModB\nPlease choose one or use 0 for all")
    sys.exit(0)
unit = args[-1]
if mode == "fail" and unit == "ModB":
    print("Ran 1 tests in 0.1s\n\nFAILED (failures=1)")
    sys.exit(1)
if mode == "summary" and unit == "ModB":
    print("no summary")
    sys.exit(0)
if mode == "zero":
    print("Ran 0 tests in 0.1s\n\nOK")
    sys.exit(0)
text = "Ran 1 tests in 0.1s\n\nOK\n"
if mode == "nonewline" and unit == "ModA":
    text = "Ran 1 tests in 0.1s\n\nOK"
if mode == "xfail":
    text = "Ran 2 tests in 0.1s\n\nOK (skipped=1, expected failures=1)\n"
if mode == "empty-out" and unit == "ModA":
    text = ""
sys.stdout.write(text)
"""


def load():
    spec = importlib.util.spec_from_file_location("run_integration_parallel_edges", SCRIPT)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def write_exe(path: Path) -> None:
    path.write_text("#!" + sys.executable + "\n" + BODY, encoding="utf-8")
    path.chmod(path.stat().st_mode | stat.S_IEXEC)


class IntegrationParallelTests(unittest.TestCase):
    def setUp(self):
        self.mod = load()

    def test_parser_edges(self):
        trailer = "Registered test units:\n\nModA\n" + ("-" * 12) + "\nRan 1 tests in 0.1s\n"
        with self.assertRaises(ValueError):
            self.mod.parse_console_units(trailer)
        with self.assertRaises(ValueError):
            self.mod.parse_console_units("Registered test units:\n\nModA\nSystem exit\n")
        self.assertEqual(
            self.mod.parse_console_units(
                "Registered test units:\n\nModA\nModA\n\nPlease choose one or use 0 for all\n"
            ),
            ["ModA"],
        )
        with self.assertRaises(ValueError):
            self.mod.parse_module_summary("no summary here")
        with self.assertRaises(ValueError):
            self.mod.parse_module_summary("Ran 1 tests in 0.1s\n\nFAILED (failures=1)\n")
        with self.assertRaises(ValueError):
            self.mod.parse_module_summary("Ran 1 tests in 0.1s")
        with self.assertRaises(ValueError):
            self.mod.parse_module_summary("Ran 1 tests in 0.1s\n\nOK (skipped=3)\n")
        self.assertEqual(self.mod.parse_module_summary("Ran 1 tests in 0.1s\n\nOK (skipped=1)\n"), (1, 1, 0))
        self.assertEqual(
            self.mod.parse_module_summary("Ran 2 tests in 0.1s\n\nOK (expected failures=1)\n"),
            (2, 0, 1),
        )
        self.assertEqual(
            self.mod.parse_module_summary("Ran 3 tests in 0.1s\n\nOK (skipped=1, expected failures=1)\n"),
            (3, 1, 1),
        )

    def test_single_unit_timeout_shapes(self):
        outputs = (None, "partial", b"partial")
        for output in outputs:
            exc = subprocess.TimeoutExpired(["fc"], 1, output=output)
            with mock.patch.object(self.mod.subprocess, "run", side_effect=exc):
                unit, rc, out, _elapsed, msg = self.mod.run_single_unit("/bin/true", "ModA", 1)
            self.assertEqual((unit, rc), ("ModA", 124))
            self.assertIn("hang guard", msg)
            self.assertIn("FATAL", out)

    def test_runner_discovery_and_result_branches(self):
        self.assertEqual(
            self.mod.run_parallel_integration("/bin/true", jobs=0, timeout=5, log_path=Path("unused")),
            2,
        )
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            exe = root / "FreeCADCmd"
            write_exe(exe)
            log = root / "int.log"

            def run(mode, jobs, timeout=30):
                with mock.patch.dict(os.environ, {"FC_INT_MODE": mode}):
                    return self.mod.run_parallel_integration(str(exe), jobs=jobs, timeout=timeout, log_path=log)

            self.assertEqual(run("disc-timeout", 1, timeout=0.2), 124)
            self.assertEqual(run("disc-rc", 1), 3)
            self.assertEqual(run("disc-signal", 1), 1)
            self.assertEqual(run("disc-bad", 1), 2)
            self.assertEqual(run("ok", 1), 0)
            self.assertIn("Ran 2 tests in", log.read_text(encoding="utf-8"))
            self.assertEqual(run("nonewline", 1), 0)
            self.assertIn("OK\n", log.read_text(encoding="utf-8"))
            self.assertEqual(run("xfail", 2), 0)
            self.assertIn("expected failures=2", log.read_text(encoding="utf-8"))
            self.assertEqual(run("empty-out", 2), 1)
            self.assertIn("missing", log.read_text(encoding="utf-8"))
            self.assertEqual(run("fail", 2), 1)
            self.assertIn("process exit 1", log.read_text(encoding="utf-8"))
            self.assertEqual(run("summary", 1), 1)
            self.assertEqual(run("zero", 1), 1)

            real = self.mod.run_single_unit

            def timeout_one(cmd, unit, per_module_timeout):
                if unit == "ModB":
                    return unit, 124, "partial", 0.1, "hang guard reached"
                return real(cmd, unit, per_module_timeout)

            with mock.patch.dict(os.environ, {"FC_INT_MODE": "ok"}), mock.patch.object(
                self.mod, "run_single_unit", side_effect=timeout_one
            ):
                self.assertEqual(
                    self.mod.run_parallel_integration(str(exe), jobs=1, timeout=30, log_path=log),
                    124,
                )
            self.assertIn("hang guard reached", log.read_text(encoding="utf-8"))

            def timeout_quiet(cmd, unit, per_module_timeout):
                if unit == "ModB":
                    return unit, 124, "", 0.1, ""
                return real(cmd, unit, per_module_timeout)

            with mock.patch.dict(os.environ, {"FC_INT_MODE": "ok"}), mock.patch.object(
                self.mod, "run_single_unit", side_effect=timeout_quiet
            ):
                self.assertEqual(
                    self.mod.run_parallel_integration(str(exe), jobs=1, timeout=30, log_path=log),
                    124,
                )
            self.assertIn("exit 124", log.read_text(encoding="utf-8"))

    def test_main_and_program_entry_point(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            exe = root / "FreeCADCmd"
            write_exe(exe)
            log = root / "int.log"
            with mock.patch.dict(os.environ, {"FC_INT_MODE": "ok"}):
                self.assertEqual(self.mod.main([str(exe), "--jobs", "1", "--timeout", "30", "--log", str(log)]), 0)
        result = subprocess.run(
            [sys.executable, str(SCRIPT), "/bin/true"],
            capture_output=True,
            text=True,
            check=False,
            env=dict(os.environ, PYTHONDONTWRITEBYTECODE="1"),
        )
        self.assertNotEqual(result.returncode, 0)

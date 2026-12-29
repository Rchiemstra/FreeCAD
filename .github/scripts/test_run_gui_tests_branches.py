# SPDX-License-Identifier: LGPL-2.1-or-later
"""Branch tests for the GUI runner that do not need a display or FreeCAD."""

from __future__ import annotations

import os
from pathlib import Path
import stat
import sys
import tempfile
import unittest
from unittest import mock

import run_gui_tests as runner
from run_gui_tests import NEWLY_REQUIRED_GUI_SUITES, run_and_capture, run_gui_modules
from test_run_gui_tests import CONSOLE_SUITES, _listing


def _write_exe(path: Path, body: str) -> None:
    path.write_text("#!" + sys.executable + "\n" + body, encoding="utf-8")
    path.chmod(path.stat().st_mode | stat.S_IEXEC)


def _pair(root: Path, behavior: dict[str, str]) -> str:
    gui_listing = _listing(*CONSOLE_SUITES, "TestGuiDocument", *NEWLY_REQUIRED_GUI_SUITES)
    console_listing = _listing(*CONSOLE_SUITES)
    body = (
        "import os, signal, sys\n"
        f"behavior = {behavior!r}\n"
        f"gui_listing = {gui_listing!r}\n"
        f"console_listing = {console_listing!r}\n"
        "name = os.path.basename(sys.argv[0])\n"
        "unit = sys.argv[-1]\n"
        "if unit == '-t':\n"
        "    sys.stdout.write(console_listing if name.startswith('FreeCADCmd') else gui_listing)\n"
        "    sys.exit(0)\n"
        "kind = behavior.get(unit, 'ok')\n"
        "if kind == 'crash':\n"
        "    os.kill(os.getpid(), signal.SIGSEGV)\n"
        "if kind == 'empty':\n"
        "    sys.exit(0)\n"
        "text = 'test_a (Mod.TestA) ... ok\\n' + ('-' * 70) + '\\nRan 1 tests in 0.01s\\n\\nOK\\n'\n"
        "if kind == 'nonewline':\n"
        "    text = text[:-1]\n"
        "sys.stdout.write(text)\n"
    )
    _write_exe(root / "FreeCAD", body)
    _write_exe(root / "FreeCADCmd", body)
    return str(root / "FreeCAD")


class RunnerBranchTests(unittest.TestCase):
    def test_module_timeout_and_job_defaults(self):
        cases = (("nan", True), ("0", True), ("1.5", False))
        for raw, raises in cases:
            with self.subTest(raw=raw), mock.patch.dict(os.environ, {"FREECAD_GUI_TEST_MODULE_TIMEOUT": raw}):
                if raises:
                    with self.assertRaises(ValueError):
                        runner._module_timeout()
                else:
                    self.assertEqual(runner._module_timeout(), 1.5)
        with mock.patch.dict(os.environ, {"FREECAD_GUI_TEST_MODULE_TIMEOUT": "40"}):
            os.environ.pop("FREECAD_GUI_TEST_STALL_TIMEOUT", None)
            self.assertEqual(runner._stall_timeout(), 40)
            os.environ["FREECAD_GUI_TEST_STALL_TIMEOUT"] = "7"
            self.assertEqual(runner._stall_timeout(), 7)
            for raw in ("", "nan", "-1"):
                os.environ["FREECAD_GUI_TEST_STALL_TIMEOUT"] = raw
                with self.subTest(stall=raw), self.assertRaisesRegex(ValueError, "STALL_TIMEOUT"):
                    runner._stall_timeout()
        jobs = (("", 1), ("nope", None), ("0", None), ("3", 3))
        for raw, expected in jobs:
            with self.subTest(raw=raw), mock.patch.dict(os.environ, {"FREECAD_GUI_TEST_JOBS": raw}):
                if expected is None:
                    with self.assertRaises(ValueError):
                        runner._gui_jobs_default()
                else:
                    self.assertEqual(runner._gui_jobs_default(), expected)
        with mock.patch.dict(os.environ, {}, clear=False):
            os.environ.pop("FREECAD_GUI_TEST_JOBS", None)
            self.assertEqual(runner._gui_jobs_default(), 1)

    def test_capture_reports_invalid_timeout_and_launch_errors(self):
        with mock.patch.dict(os.environ, {"FREECAD_GUI_TEST_MODULE_TIMEOUT": "nope"}):
            streamed = run_and_capture([sys.executable, "-c", "print('nope')"], stream=True)
            quiet = run_and_capture([sys.executable, "-c", "print('nope')"], stream=False)
        self.assertEqual(streamed[0], 2)
        self.assertEqual(quiet[0], 2)
        self.assertIn("Invalid FREECAD_GUI_TEST_MODULE_TIMEOUT", streamed[1])
        with mock.patch.dict(os.environ, {"FREECAD_GUI_TEST_STALL_TIMEOUT": "nope"}):
            stalled = run_and_capture([sys.executable, "-c", "print('nope')"], stream=False)
        self.assertEqual(stalled[0], 2)
        self.assertIn("Invalid FREECAD_GUI_TEST_STALL_TIMEOUT", stalled[1])
        with mock.patch("run_gui_tests.subprocess.Popen", side_effect=OSError("boom")):
            launched = run_and_capture(["/bin/missing-freecad"], stream=True)
            silent = run_and_capture(["/bin/missing-freecad"], stream=False)
        self.assertEqual(launched[0], 127)
        self.assertEqual(silent[0], 127)
        self.assertIn("Could not launch", launched[1])

    def test_capture_stream_false_reads_output_and_times_out(self):
        rc, output = run_and_capture([sys.executable, "-c", "print('hello')"], stream=False)
        self.assertEqual(rc, 0)
        self.assertIn("hello", output)
        with mock.patch.dict(os.environ, {"FREECAD_GUI_TEST_MODULE_TIMEOUT": "0.2"}):
            rc, output = run_and_capture(
                [sys.executable, "-c", "import time; time.sleep(5)"],
                stream=False,
            )
        self.assertEqual(rc, 124)
        self.assertIn("TIMEOUT", output)

    def test_real_runner_jobs_and_parallel_paths(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            gui = _pair(root, {})
            rc = run_gui_modules(gui, expected_suites=("TestGuiDocument",), jobs=1, crash_helper=True)
            self.assertEqual(rc, 0)
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            xvfb = root / "xvfb-run"
            xvfb.write_text(
                "#!/bin/sh\nshift 3\n"
                f"printf '%s\\n' \"$1 $2 $3\" >>{root}/commands\n"
                "exec \"$@\"\n",
                encoding="utf-8",
            )
            xvfb.chmod(xvfb.stat().st_mode | stat.S_IEXEC)
            gui = _pair(root, {})
            which = {"xvfb-run": str(xvfb)}
            with mock.patch("run_gui_tests.shutil.which", side_effect=which.get):
                rc = run_gui_modules(gui, expected_suites=("TestGuiDocument",), jobs=2, crash_helper=False)
            self.assertEqual(rc, 0)
            # The real xvfb-run forks, so the launcher that lets gdb attach has
            # to run below it.
            commands = (root / "commands").read_text(encoding="utf-8")
            self.assertIn(f"{sys.executable} -c {runner._PTRACE_LAUNCHER}", commands)
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            gui = _pair(root, {"TestGuiDocument": "crash", "TestWorkbench": "nonewline", "TestMenu": "empty"})
            which = {"gdb": "/usr/bin/gdb"}
            with mock.patch("run_gui_tests.shutil.which", side_effect=which.get), mock.patch(
                "run_gui_tests._gdb_capture", return_value=(0, "bt frame\n")
            ):
                rc = run_gui_modules(gui, expected_suites=("TestGuiDocument",), jobs=2, crash_reports_dir=root)
            self.assertNotEqual(rc, 0)
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            gui = _pair(root, {"TestGuiDocument": "crash"})
            with mock.patch("run_gui_tests.shutil.which", side_effect={}.get):
                rc = run_gui_modules(gui, expected_suites=("TestGuiDocument",), jobs=2, crash_reports_dir=root)
            self.assertEqual(rc, 1)

    def test_main_parses_jobs_and_rejects_a_bad_executable(self):
        with mock.patch("run_gui_tests.run_gui_modules", return_value=0) as run:
            with mock.patch.dict(os.environ, {"FREECAD_GUI_TEST_JOBS": "nope"}):
                self.assertEqual(runner.main(["run_gui_tests.py"]), 2)
            self.assertEqual(runner.main(["run_gui_tests.py", "--jobs"]), 2)
            self.assertEqual(runner.main(["run_gui_tests.py", "--jobs", "abc"]), 2)
            self.assertEqual(runner.main(["run_gui_tests.py", "--jobs", "0"]), 2)
            self.assertEqual(runner.main(["run_gui_tests.py", "--jobs=abc"]), 2)
            self.assertEqual(runner.main(["run_gui_tests.py", "--jobs=0"]), 2)
            self.assertEqual(runner.main(["run_gui_tests.py", "-j", "2", "FreeCAD", "extra"]), 0)
            self.assertEqual(runner.main(["run_gui_tests.py", "--jobs=4"]), 0)
            run.assert_called()
        with tempfile.TemporaryDirectory() as tmp:
            plain = Path(tmp) / "FreeCAD"
            plain.write_text("nope", encoding="utf-8")
            self.assertEqual(runner.main(["run_gui_tests.py", str(plain)]), 3)
            cmd = Path(tmp) / "FreeCADCmd"
            cmd.write_text("nope", encoding="utf-8")
            cmd.chmod(0o755)
            with mock.patch("run_gui_tests.run_gui_modules", return_value=0):
                self.assertEqual(runner.main(["run_gui_tests.py", str(cmd)]), 0)

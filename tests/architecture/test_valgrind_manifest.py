# SPDX-License-Identifier: LGPL-2.1-or-later
"""The committed Memcheck manifest, ci/woodpecker/valgrind/scenarios.txt.

A pull request runs only the rows that match its changed files. A missing program
or a pattern that matches nothing would leave work out without any failure.
"""

from __future__ import annotations

import fnmatch
import importlib.util
from pathlib import Path
import subprocess
import sys
import unittest

ROOT = Path(__file__).resolve().parents[2]
CI_SCRIPTS = ROOT / "ci/woodpecker"


def _load():
    spec = importlib.util.spec_from_file_location("valgrind_scenarios", CI_SCRIPTS / "valgrind_scenarios.py")
    module = importlib.util.module_from_spec(spec)
    # NamedTuple resolves its annotations through sys.modules.
    sys.modules[spec.name] = module
    spec.loader.exec_module(module)
    return module


class ValgrindManifestTests(unittest.TestCase):
    def setUp(self):
        self.mod = _load()
        self.rows = self.mod.load_scenarios(CI_SCRIPTS / "valgrind/scenarios.txt")
        self.always = {row.name for row in self.rows if row.paths == ("*",)}

    def chosen(self, *changed: str) -> set[str]:
        """What these changed files add to the rows that always run."""
        names = {row.name for row, _ in self.mod.choose(self.rows, list(changed))}
        self.assertLessEqual(self.always, names)
        return names - self.always

    def test_every_native_test_program_has_a_row(self):
        lines = (CI_SCRIPTS / "debug-test-binaries.txt").read_text(encoding="utf-8").splitlines()
        programs = [line for line in lines if line and not line.startswith("#")]
        self.assertCountEqual([row.name for row in self.rows if row.kind == "native"], programs)

    def test_both_programs_are_smoke_tested_on_every_change(self):
        kinds = {row.kind for row in self.rows if row.name in self.always}
        self.assertEqual(kinds, {"cmd", "gui"})
        self.assertEqual(self.chosen("README.md"), set())

    def test_a_change_runs_the_programs_of_its_module(self):
        self.assertEqual(self.chosen("src/Mod/Sketcher/App/Sketch.cpp"), {"Sketcher_tests_run", "sketcher"})
        self.assertEqual(self.chosen("src/Mod/Sketcher/Gui/ViewProviderSketch.cpp"), {"sketcher"})
        self.assertEqual(self.chosen("src/Mod/Part/App/TopoShape.cpp"), {"Part_tests_run", "part"})
        self.assertLessEqual(
            {"App_tests_run", "Base_tests_run", "Gui_tests_run", "document"}, self.chosen("src/Base/Unit.cpp")
        )
        self.assertLessEqual(
            {"Gui_tests_run", "GuiShutdown_tests_run", "gui-tree"}, self.chosen("src/Gui/Application.cpp")
        )
        self.assertIn("mcp", self.chosen("tools/mcp/freecad-mcp"))

    def test_a_changed_gate_or_shared_file_runs_everything(self):
        everything = {row.name for row in self.rows} - self.always
        for path in ("ci/woodpecker/freecad-valgrind.sh", "src/3rdParty/json/json.hpp", "tests/CMakeLists.txt"):
            self.assertEqual(self.chosen(path), everything, path)

    def test_every_pattern_still_matches_a_file(self):
        # The CI container runs as another user than the one that owns the checkout.
        listed = subprocess.run(
            ["git", "-c", "safe.directory=*", "-C", str(ROOT), "ls-files"], capture_output=True, text=True, check=False
        )
        if listed.returncode != 0:
            self.skipTest("not a git checkout")
        files = listed.stdout.splitlines()
        patterns = {pattern for row in self.rows for pattern in row.paths}
        for pattern in sorted(patterns | set(self.mod.GATE_PATHS) | set(self.mod.SHARED_PATHS)):
            with self.subTest(pattern):
                self.assertTrue(any(fnmatch.fnmatchcase(path, pattern) for path in files), "matches nothing")


if __name__ == "__main__":
    unittest.main()

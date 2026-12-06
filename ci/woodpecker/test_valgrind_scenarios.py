# SPDX-License-Identifier: LGPL-2.1-or-later
"""The choice of Memcheck work for a change.

tests/architecture/test_valgrind_manifest.py checks the committed manifest.
"""

from __future__ import annotations

import contextlib
import importlib.util
from io import StringIO
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "ci/woodpecker/valgrind_scenarios.py"


def load():
    spec = importlib.util.spec_from_file_location("valgrind_scenarios", SCRIPT)
    module = importlib.util.module_from_spec(spec)
    # NamedTuple resolves its annotations through sys.modules.
    sys.modules[spec.name] = module
    spec.loader.exec_module(module)
    return module


def row(*columns: str) -> str:
    return "\t".join(columns) + "\n"


class ManifestTests(unittest.TestCase):
    def setUp(self):
        self.mod = load()

    def parse(self, text: str):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "scenarios.txt"
            path.write_text(text, encoding="utf-8")
            return self.mod.load_scenarios(path)

    def test_rows_are_split_and_comments_ignored(self):
        scenarios = self.parse(
            "# name kind tests paths reason\n\n"
            + row("core", "cmd", "Document Units", "src/App/* src/Base/*", "document core")
            + row("mcp", "mcp", "tests/a.py", "tools/mcp/*", "commands  # with a comment")
            + row("App_tests_run", "native", "-Crash.*", "src/App/*", "a program")
        )
        self.assertEqual([s.name for s in scenarios], ["core", "mcp", "App_tests_run"])
        self.assertEqual(scenarios[0].tests, "Document Units")
        self.assertEqual(scenarios[0].paths, ("src/App/*", "src/Base/*"))
        self.assertEqual(scenarios[1].reason, "commands")
        self.assertEqual((scenarios[2].kind, scenarios[2].tests), ("native", "-Crash.*"))

    def test_invalid_manifests_are_refused(self):
        good = row("core", "cmd", "Document", "*", "why")
        cases = {
            "must be name, kind": row("core", "cmd", "Document", "*"),
            "must be letters": row("core.gui", "cmd", "Document", "*", "why"),
            "must be one of": row("core", "shell", "Document", "*", "why"),
            "used twice": good + good,
            "only one mcp": row("a", "mcp", "t", "*", "why") + row("b", "mcp", "t", "*", "why"),
            "lists no scenario": "# nothing\n",
        }
        for message, text in cases.items():
            with self.subTest(message), self.assertRaisesRegex(self.mod.ManifestError, message):
                self.parse(text)


class ChoiceTests(unittest.TestCase):
    def setUp(self):
        self.mod = load()
        self.scenarios = [
            self.mod.Scenario("smoke", "cmd", "Smoke", ("*",), "always"),
            self.mod.Scenario("gui", "gui", "Tree", ("src/Gui/*",), "gui"),
            self.mod.Scenario("part", "cmd", "Part", ("src/Mod/Part/*", "src/App/*"), "part"),
        ]

    def names(self, changed):
        return [scenario.name for scenario, _ in self.mod.choose(self.scenarios, changed)]

    def test_only_matching_scenarios_run(self):
        self.assertEqual(self.names([]), ["smoke"])
        self.assertEqual(self.names(["README.md"]), ["smoke"])
        self.assertEqual(self.names(["src/Gui/Dialogs/A.cpp"]), ["smoke", "gui"])
        self.assertEqual(self.names(["src/Gui/A.cpp", "src/App/B.cpp"]), ["smoke", "gui", "part"])
        # PartDesign is not Part.
        self.assertEqual(self.names(["src/Mod/PartDesign/A.cpp"]), ["smoke"])

    def test_unknown_changes_and_changes_to_everything_run_everything(self):
        everything = ["smoke", "gui", "part"]
        self.assertEqual(self.names(None), everything)
        for path in (
            "ci/woodpecker/freecad-valgrind.sh",
            "ci/woodpecker/valgrind-scenario.sh",
            "ci/woodpecker/valgrind/memcheck.supp",
            ".woodpecker/ci-valgrind-memcheck.yml",
            "CMakeLists.txt",
            "cMake/FreeCAD_Helpers/SetupQt.cmake",
            "src/3rdParty/json/json.hpp",
            "tests/src/TimeScale.h",
        ):
            self.assertEqual(self.names([path]), everything, path)
        # The build files of one module are not shared.
        self.assertEqual(self.names(["src/Mod/Part/CMakeLists.txt"]), ["smoke", "part"])


class ChangedFilesTests(unittest.TestCase):
    def setUp(self):
        self.mod = load()
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.origin = Path(tmp.name) / "origin"
        self.clone = Path(tmp.name) / "clone"
        self.manifest = Path(tmp.name) / "scenarios.txt"
        self.manifest.write_text(
            row("smoke", "cmd", "Smoke", "*", "always")
            + row("gui", "gui", "Tree", "src/Gui/*", "gui")
            + row("part", "cmd", "Part", "src/Mod/Part/*", "part"),
            encoding="utf-8",
        )
        self.origin.mkdir()
        self.git(self.origin, "init", "-q", "-b", "target")
        self.commit(self.origin, "src/Gui/Old.cpp", "a file that is long enough to be found as renamed\n" * 5)
        self.git(self.origin.parent, "clone", "-q", str(self.origin), str(self.clone))

    def git(self, repo: Path, *args: str) -> None:
        identity = ["-c", "user.name=test", "-c", "user.email=test@example.invalid"]
        subprocess.run(["git", "-C", str(repo), *identity, *args], check=True, capture_output=True)

    def commit(self, repo: Path, name: str, text: str) -> None:
        path = repo / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")
        self.git(repo, "add", "-A")
        self.git(repo, "commit", "-q", "-m", name)

    def run_main(self, target: str, manifest: Path | None = None):
        out, err = StringIO(), StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            rc = self.mod.main(
                ["--manifest", str(manifest or self.manifest), "--repo", str(self.clone), "--target", target]
            )
        return rc, [line.split("\t") for line in out.getvalue().splitlines()], err.getvalue()

    def test_commits_of_the_target_branch_do_not_count(self):
        # The target moves on after the clone; only the branch's own change counts.
        self.commit(self.origin, "src/Mod/Part/New.cpp", "target\n")
        self.git(self.clone, "checkout", "-q", "-b", "change")
        (self.clone / "src/Other").mkdir(parents=True)
        self.git(self.clone, "mv", "src/Gui/Old.cpp", "src/Other/Old.cpp")
        self.git(self.clone, "commit", "-q", "-m", "move")
        self.assertEqual(
            self.mod.changed_files(self.clone, "target"), ["src/Gui/Old.cpp", "src/Other/Old.cpp"]
        )
        rc, plan, err = self.run_main("target")
        self.assertEqual(rc, 0)
        self.assertEqual(plan, [["smoke", "cmd", "Smoke"], ["gui", "gui", "Tree"]])
        self.assertIn("gui: changed: src/Gui/Old.cpp", err)
        self.assertIn("memcheck: 2 of 3; not needed: part", err)

    def test_everything_runs_without_a_usable_target(self):
        for target in ("", "no-such-branch"):
            rc, plan, err = self.run_main(target)
            self.assertEqual(rc, 0)
            self.assertEqual([line[0] for line in plan], ["smoke", "gui", "part"], target)
            self.assertIn("changed files unknown", err)

    def test_a_broken_manifest_fails_the_gate(self):
        broken = self.manifest.with_name("broken.txt")
        broken.write_text("smoke cmd Smoke * why\n", encoding="utf-8")
        rc, plan, err = self.run_main("target", broken)
        self.assertEqual((rc, plan), (1, []))
        self.assertIn("FATAL", err)


if __name__ == "__main__":
    unittest.main()

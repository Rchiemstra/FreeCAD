# SPDX-License-Identifier: LGPL-2.1-or-later
"""The choice of Memcheck scenarios for a change."""

from __future__ import annotations

import contextlib
import fnmatch
import importlib.util
from io import StringIO
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "ci/woodpecker/valgrind_scenarios.py"
MANIFEST = ROOT / "ci/woodpecker/valgrind/scenarios.txt"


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
        )
        self.assertEqual([s.name for s in scenarios], ["core", "mcp"])
        self.assertEqual(scenarios[0].tests, "Document Units")
        self.assertEqual(scenarios[0].paths, ("src/App/*", "src/Base/*"))
        self.assertEqual(scenarios[1].reason, "commands")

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

    def test_the_committed_manifest_covers_what_a_pull_request_must_run(self):
        scenarios = self.mod.load_scenarios(MANIFEST)
        always = {s.kind for s in scenarios if s.paths == ("*",)}
        self.assertLessEqual({"cmd", "gui"}, always, "both programs need a smoke test on every change")
        self.assertIn("mcp", {s.kind for s in scenarios})

        def chosen(path):
            return {s.name for s, _ in self.mod.choose(scenarios, [path])}

        smoke = chosen("README.md")
        self.assertEqual(smoke, {s.name for s in scenarios if s.paths == ("*",)})
        for path in ("src/Gui/Application.cpp", "src/App/Document.cpp", "tools/mcp/freecad-mcp"):
            self.assertGreater(chosen(path), smoke, path)

    def test_every_pattern_still_matches_a_file(self):
        # A renamed directory would otherwise switch its scenario off silently.
        listed = subprocess.run(
            ["git", "-C", str(ROOT), "ls-files"], capture_output=True, text=True, check=False
        )
        if listed.returncode != 0:
            self.skipTest("not a git checkout")
        files = listed.stdout.splitlines()
        patterns = {p for s in self.mod.load_scenarios(MANIFEST) for p in s.paths}
        for pattern in sorted(patterns | set(self.mod.GATE_PATHS)):
            self.assertTrue(
                any(fnmatch.fnmatchcase(path, pattern) for path in files), f"{pattern} matches nothing"
            )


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

    def test_unknown_changes_and_a_changed_gate_run_everything(self):
        everything = ["smoke", "gui", "part"]
        self.assertEqual(self.names(None), everything)
        for path in (
            "ci/woodpecker/freecad-valgrind.sh",
            "ci/woodpecker/valgrind-scenario.sh",
            "ci/woodpecker/valgrind/memcheck.supp",
            ".woodpecker/ci-valgrind-memcheck.yml",
        ):
            self.assertEqual(self.names([path]), everything, path)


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
        self.assertIn("scenario gui: changed: src/Gui/Old.cpp", err)
        self.assertIn("scenarios: 2 of 3; not needed: part", err)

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

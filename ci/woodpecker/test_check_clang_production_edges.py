# SPDX-License-Identifier: LGPL-2.1-or-later
"""Extra offline branches for the Clang production checker."""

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

SCRIPT = Path(__file__).with_name("check-clang-production.py")


def load():
    spec = importlib.util.spec_from_file_location("check_clang_production_edges", SCRIPT)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def git(root: Path, *args: str) -> None:
    subprocess.run(["git", "-C", str(root), *args], check=True, capture_output=True, text=True)


def init_repo(root: Path) -> None:
    git(root, "init", "-q")
    git(root, "config", "user.email", "test@example.com")
    git(root, "config", "user.name", "Test")


def write_exe(path: Path, body: str) -> None:
    path.write_text("#!" + sys.executable + "\n" + body, encoding="utf-8")
    path.chmod(path.stat().st_mode | stat.S_IEXEC)


class ClangProductionEdgeTests(unittest.TestCase):
    def setUp(self):
        self.mod = load()

    def test_index_skips_entries_that_cannot_be_resolved(self):
        original = self.mod.Path.resolve

        def flaky(path, *args, **kwargs):
            if path.name == "explode.cpp":
                raise OSError("nope")
            return original(path, *args, **kwargs)

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            source = root / "ok.cpp"
            source.write_text("int ok() { return 0; }\n", encoding="utf-8")
            entries = [
                {"directory": str(root), "file": "explode.cpp", "command": "g++ -c explode.cpp"},
                {"directory": str(root), "file": str(source), "arguments": ["g++", "-c", str(source)]},
            ]
            with mock.patch.object(self.mod.Path, "resolve", flaky):
                indexed = self.mod._index_entries(entries)
            self.assertIn(source.resolve(), indexed)
            self.assertEqual(len(indexed), 1)

    def test_git_base_and_changed_sources(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            init_repo(root)
            src = root / "src"
            src.mkdir()
            cpp = src / "Widget.cpp"
            header = src / "Widget.h"
            other = src / "Other.cpp"
            cpp.write_text("int before() { return 0; }\n", encoding="utf-8")
            header.write_text("int before();\n", encoding="utf-8")
            other.write_text("int other() { return 0; }\n", encoding="utf-8")
            (root / "README.md").write_text("base\n", encoding="utf-8")
            git(root, "add", ".")
            git(root, "commit", "-q", "-m", "base")
            cpp.write_text("int after() { return 1; }\n", encoding="utf-8")
            header.write_text("int after();\n", encoding="utf-8")
            unindexed = src / "Unindexed.cpp"
            doubled = src / "Doubled.cpp"
            unindexed.write_text("int unindexed() { return 0; }\n", encoding="utf-8")
            doubled.write_text("int doubled() { return 0; }\n", encoding="utf-8")
            (root / "notes.txt").write_text("ignore\n", encoding="utf-8")
            git(root, "add", ".")
            git(root, "commit", "-q", "-m", "change")
            git(root, "branch", "feature-base", "HEAD~1")
            indexed = {
                cpp.resolve(): [{"directory": str(root), "file": str(cpp)}],
                other.resolve(): [{"directory": str(root), "file": str(other)}],
                doubled.resolve(): [{}, {}],
            }
            changed = self.mod.discover_changed_sources(root, "HEAD~1", indexed, max_changed=40)
            self.assertIn(cpp.resolve(), changed)
            self.assertIn(other.resolve(), changed)
            self.assertEqual(self.mod.discover_changed_sources(root, "missing-ref", indexed), [])
            self.assertEqual(
                self.mod.discover_changed_sources(root, "HEAD~1", indexed, max_changed=1),
                changed[:1],
            )
            with mock.patch.dict(os.environ, {"CI_COMMIT_TARGET_BRANCH": "feature-base"}):
                self.assertEqual(self.mod._detect_git_base(root), "feature-base")
            git(root, "update-ref", "refs/remotes/origin/feature-base", "HEAD~1")
            with mock.patch.dict(os.environ, {"CI_COMMIT_TARGET_BRANCH": "feature-base"}):
                self.assertEqual(self.mod._detect_git_base(root), "origin/feature-base")
            with mock.patch.dict(os.environ, {"CI_COMMIT_TARGET_BRANCH": ""}):
                self.assertEqual(self.mod._detect_git_base(root), "HEAD~1")

            def fake_diff(command, **kwargs):
                self.assertIn("diff", command)
                return subprocess.CompletedProcess(command, 0, "\nsrc/Widget.cpp\n", "")

            with mock.patch.object(self.mod.subprocess, "run", side_effect=fake_diff):
                only = self.mod.discover_changed_sources(root, "HEAD~1", {cpp.resolve(): [{}]})
            self.assertEqual(only, [cpp.resolve()])

        empty = Path(tempfile.mkdtemp())
        init_repo(empty)
        with mock.patch.dict(os.environ, {"CI_COMMIT_TARGET_BRANCH": ""}):
            self.assertIsNone(self.mod._detect_git_base(empty))

    def test_main_failure_paths_and_serial_multi_tu(self):
        self.assertEqual(self.mod.main(["--jobs", "0"]), 1)
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            source = root / "Widget.cpp"
            second = root / "Other.cpp"
            source.write_text("int widget() { return 1; }\n", encoding="utf-8")
            second.write_text("int other() { return 2; }\n", encoding="utf-8")
            database = root / "compile_commands.json"
            database.write_text(json.dumps({"not": "a list"}), encoding="utf-8")
            compiler = root / "clang++"
            write_exe(compiler, "import sys\nsys.exit(0)\n")
            self.assertEqual(
                self.mod.main(["--database", str(database), "--source", str(source), "--compiler", str(compiler)]),
                1,
            )
            entries = [
                {
                    "directory": str(root),
                    "file": str(source),
                    "arguments": ["g++", "-std=c++17", "-o", "widget.o", "-c", str(source)],
                },
                {
                    "directory": str(root),
                    "file": str(second),
                    "arguments": ["g++", "-std=c++17", "-o", "other.o", "-c", str(second)],
                },
            ]
            database.write_text(json.dumps(entries), encoding="utf-8")
            failing = root / "failing-clang"
            write_exe(failing, "import sys\nsys.exit(5)\n")
            self.assertEqual(
                self.mod.main([
                    "--database", str(database),
                    "--source", str(source),
                    "--extra-source", str(second),
                    "--extra-source", str(second),
                    "--jobs", "1",
                    "--compiler", str(compiler),
                ]),
                0,
            )
            self.assertEqual(
                self.mod.main([
                    "--database", str(database),
                    "--source", str(source),
                    "--extra-source", str(second),
                    "--jobs", "1",
                    "--compiler", str(failing),
                ]),
                5,
            )
            init_repo(root)
            git(root, "add", ".")
            git(root, "commit", "-q", "--allow-empty", "-m", "empty")
            touched = root / "src"
            touched.mkdir()
            changed = touched / "Changed.cpp"
            changed.write_text("int changed() { return 3; }\n", encoding="utf-8")
            entries.append({
                "directory": str(root),
                "file": str(changed),
                "arguments": ["g++", "-std=c++17", "-o", "changed.o", "-c", str(changed)],
            })
            database.write_text(json.dumps(entries), encoding="utf-8")
            git(root, "add", "src/Changed.cpp")
            git(root, "commit", "-q", "-m", "add tu")
            self.assertEqual(
                self.mod.main([
                    "--database", str(database),
                    "--source", str(source),
                    "--changed-since", "HEAD~1",
                    "--repo-root", str(root),
                    "--jobs", "2",
                    "--compiler", str(compiler),
                ]),
                0,
            )
            with mock.patch.dict(os.environ, {"CI_COMMIT_TARGET_BRANCH": ""}):
                self.assertEqual(
                    self.mod.main([
                        "--database", str(database),
                        "--source", str(source),
                        "--auto-changed",
                        "--repo-root", str(root),
                        "--compiler", str(compiler),
                    ]),
                    0,
                )

    def test_program_entry_point(self):
        result = subprocess.run(
            [sys.executable, str(SCRIPT), "--jobs", "0"],
            capture_output=True,
            text=True,
            check=False,
            env=dict(os.environ, PYTHONDONTWRITEBYTECODE="1"),
        )
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("failed", result.stderr)

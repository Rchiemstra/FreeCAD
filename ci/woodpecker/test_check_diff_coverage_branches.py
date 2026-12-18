# SPDX-License-Identifier: LGPL-2.1-or-later
"""Cover diff-coverage branches the happy-path tests leave closed."""

from __future__ import annotations

import importlib.util
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

SCRIPT = Path(__file__).with_name("check-diff-coverage.py")


def load():
    spec = importlib.util.spec_from_file_location("check_diff_coverage_edges", SCRIPT)
    module = importlib.util.module_from_spec(spec)
    sys.modules["check_diff_coverage_edges"] = module
    spec.loader.exec_module(module)
    return module


def git(root: Path, *args: str) -> None:
    subprocess.run(["git", "-C", str(root), *args], check=True, capture_output=True, text=True)


class DiffCoverageBranchTests(unittest.TestCase):
    def setUp(self):
        self.gate = load()

    def test_merge_repo_key_segments_and_llvm_edges(self):
        gate = self.gate
        existing = gate.LineCov(count=1, branches=[1, 0])
        gate._merge_line(existing, 3, [])
        self.assertEqual(existing.branches, [1, 0])
        self.assertEqual(existing.count, 3)
        original = gate.Path.resolve

        def flaky(path, *args, **kwargs):
            if path.name == "file.cpp":
                raise OSError("nope")
            return original(path, *args, **kwargs)

        with mock.patch.object(gate.Path, "resolve", flaky):
            self.assertEqual(gate._repo_key("file.cpp", Path("/tmp/repo"), set()), "file.cpp")
        self.assertEqual(gate._segment_lines(["bad", [1, 0, 4], [0, 0, 1, True], [3, 0, 2, False]]), {})
        self.assertEqual(
            gate._llvm_branches([
                {"line": 0, "count": 1},
                {"line_start": 4, "execution_count": 2},
                "skip",
                [0, 0, 0, 0, 1],
                [8, 0, 0, 0, 1],
                [9, 0, 0, 0, 1, 0],
            ]),
            {4: [2], 8: [1], 9: [1, 0]},
        )
        for text in ("{", "}", "};", "public:", "private:", "protected:", "// c", "# c", "/*", " *", "*/", "   "):
            self.assertFalse(gate._looks_like_code(text))
        self.assertTrue(gate._looks_like_code("int x;"))

    def test_git_base_ninja_and_compile_edges(self):
        gate = self.gate
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            git(root, "init", "-q")
            git(root, "config", "user.email", "test@example.com")
            git(root, "config", "user.name", "Test")
            with mock.patch.dict(os.environ, {"CI_COMMIT_TARGET_BRANCH": "missing-base"}):
                with self.assertRaises(RuntimeError):
                    gate.detect_git_base(root)
            (root / "README.md").write_text("base\n", encoding="utf-8")
            git(root, "add", "README.md")
            git(root, "commit", "-q", "-m", "base")
            git(root, "branch", "local-base")
            with mock.patch.dict(os.environ, {"CI_COMMIT_TARGET_BRANCH": "local-base"}):
                self.assertEqual(gate.detect_git_base(root), "local-base")
            git(root, "update-ref", "refs/remotes/origin/local-base", "HEAD")
            with mock.patch.dict(os.environ, {"CI_COMMIT_TARGET_BRANCH": "local-base"}):
                self.assertEqual(gate.detect_git_base(root), "origin/local-base")
        rules, edges = gate.parse_ninja(
            "rule CXX\n"
            "  command=g++ -c -o $out $in\n"
            "  description=compile\n"
            "build out.o: CXX in.cpp | implicit || order\n"
            "build bare.o: CXX bare.cpp | onlyimplicit\n"
            "build both.o: CXX both.cpp in2 || order\n"
            "\n"
            "include missing.ninja\n"
        )
        self.assertIn("out.o", edges)
        self.assertEqual(edges["out.o"].explicit, ["in.cpp"])
        self.assertEqual(edges["out.o"].implicit, ["implicit"])
        self.assertEqual(edges["bare.o"].implicit, ["onlyimplicit"])
        self.assertEqual(edges["both.o"].explicit, ["both.cpp", "in2"])
        self.assertEqual(edges["both.o"].implicit, [])
        self.assertEqual(rules["CXX"], "g++ -c -o $out $in")
        argv = gate.compile_with_coverage(
            "g++ --coverage -fprofile-update=atomic -c file.cpp -o out.o",
            Path("/tmp/out.o"),
        )
        self.assertEqual(argv.count("--coverage"), 1)
        self.assertEqual(argv.count("-fprofile-update=atomic"), 1)
        self.assertEqual(argv.count("-DFC_DIFFCOV_GCOV_DUMP"), 1)
        self.assertEqual(gate.with_coverage_link("ld -o a a.o"), "ld -o a a.o --coverage")
        self.assertEqual(gate.instrumentation_targets({"notes.md", "src/App/Widget.hpp"}), {"src/App/Widget.cpp"})
        completed = gate._run("true")
        self.assertEqual(completed.returncode, 0)
        with self.assertRaises(RuntimeError):
            gate._run(["false"])
        self.assertIsNone(gate._which(("missing-tool-xyz",)))
        self.assertIsNotNone(gate._which(("missing-tool-xyz", "python3")))
        with tempfile.TemporaryDirectory() as tmp:
            build = Path(tmp)
            (build / "extra.ninja").write_text(
                "rule EXTRA\n  command = echo extra\nbuild extra.o: EXTRA extra.cpp\n",
                encoding="utf-8",
            )
            (build / "build.ninja").write_text(
                "rule CXX\n  command = g++ -c $in\ninclude extra.ninja\ninclude missing.ninja\n",
                encoding="utf-8",
            )
            included_rules, included_edges = gate.load_ninja_build(build)
        self.assertEqual(included_rules["EXTRA"], "echo extra")
        self.assertIn("extra.o", included_edges)

    def test_suites_that_need_freecad_are_left_to_its_own_runner(self) -> None:
        gate = self.gate
        case = "def test_ok():\n    assert True\n"
        package = "src/Mod/Fem/femtest"
        files = {
            f"{package}/__init__.py": "",
            f"{package}/support.py": "import FreeCAD\n",
            f"{package}/plain.py": "import os\n",
            f"{package}/ring_a.py": "from . import ring_b\n",
            f"{package}/ring_b.py": "from . import ring_a\n",
            f"{package}/test_direct.py": "import os, FreeCAD\n",
            f"{package}/test_from.py": "from FreeCAD import Units\n",
            f"{package}/test_gui.py": "import FreeCADGui\n",
            f"{package}/test_relative.py": "from .support import thing\n",
            f"{package}/test_sibling.py": "from . import support\n",
            f"{package}/app/test_parent.py": "from ..support import thing\n",
            f"{package}/test_plain.py": "import os\nfrom .plain import thing\n",
            f"{package}/test_ring.py": "from . import ring_a\n",
            f"{package}/test_missing.py": "from .missing import thing\n",
            f"{package}/test_optional.py": (
                "try:\n    import FreeCAD\nexcept ImportError:\n    FreeCAD = None\n"
            ),
            f"{package}/test_inside.py": "def load():\n    import FreeCAD\n",
            "tests/test_tool.py": "import FreeCAD\n",
        }
        left_out = {"direct", "from", "gui", "relative", "sibling", "parent"}
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for name, text in files.items():
                path = root / name
                path.parent.mkdir(parents=True, exist_ok=True)
                is_test = path.name.startswith("test_")
                path.write_text(text + (case if is_test else ""), encoding="utf-8")
            tests = {name for name in files if Path(name).name.startswith("test_")}
            needs = {name for name in tests if gate._needs_freecad(root, name)}
            self.assertEqual({Path(name).stem.removeprefix("test_") for name in needs}, left_out)
            self.assertFalse(gate._needs_freecad(root, f"{package}/test_absent.py"))
            found = gate._python_test_files(root, tests)
            self.assertEqual(found, sorted(tests - needs))

    def test_imports_are_followed_from_the_module_root_as_freecad_does(self) -> None:
        # Draft's tests import their helpers as a top-level package
        # (src/Mod/Draft is on sys.path), not with a relative import.
        gate = self.gate
        case = "def test_ok():\n    assert True\n"
        draft = "src/Mod/Draft"
        files = {
            f"{draft}/drafttests/__init__.py": "",
            f"{draft}/drafttests/auxiliary.py": "import FreeCAD as App\n",
            f"{draft}/drafttests/plain_help.py": "import os\n",
            f"{draft}/draftutils/__init__.py": "",
            f"{draft}/draftutils/utils.py": "import FreeCAD\n",
            f"{draft}/draftutils/text.py": "import re\n",
            f"{draft}/drafttests/test_from_package.py": "from drafttests import auxiliary\n",
            f"{draft}/drafttests/test_dotted.py": "import draftutils.utils\n",
            f"{draft}/drafttests/test_next_to_it.py": "import auxiliary\n",
            f"{draft}/drafttests/test_plain.py": "from drafttests import plain_help\nimport draftutils.text\n",
            f"{draft}/drafttests/test_stdlib.py": "import json\nfrom os import path\n",
        }
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for name, text in files.items():
                path = root / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(text + (case if path.name.startswith("test_") else ""), encoding="utf-8")
            needs = {
                Path(name).stem.removeprefix("test_")
                for name in files
                if Path(name).name.startswith("test_") and gate._needs_freecad(root, name)
            }
            self.assertEqual(needs, {"from_package", "dotted", "next_to_it"})
            self.assertEqual(
                gate._python_test_files(root, {f"{draft}/drafttests/test_plain.py", f"{draft}/drafttests/test_dotted.py"}),
                [f"{draft}/drafttests/test_plain.py"],
            )

    def test_python_discovery_link_filter_and_binaries(self):
        gate = self.gate
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            package = root / "pkg"
            package.mkdir()
            (package / "test_self.py").write_text("def test_ok():\n    assert True\n", encoding="utf-8")
            (package / "widget.py").write_text("x = 1\n", encoding="utf-8")
            (root / "other").mkdir()
            (root / "other" / "solo.py").write_text("x = 1\n", encoding="utf-8")
            nested = root / "src" / "Mod" / "Part" / "Gui"
            nested.mkdir(parents=True)
            (nested / "test_gui.py").write_text("def test_ok():\n    assert True\n", encoding="utf-8")
            (nested / "test_post.py").write_text("import FreeCAD\n", encoding="utf-8")
            (nested / "test_broken.py").write_text("def broken(:\n", encoding="utf-8")
            (root / "src" / "Mod" / "Part" / "App").mkdir()
            (root / "src" / "Mod" / "Part" / "App" / "Foo.py").write_text("x = 1\n", encoding="utf-8")
            found = gate._python_test_files(root, {
                "pkg/test_self.py",
                "pkg/widget.py",
                "other/solo.py",
                "missing/dir/file.py",
                "src/Mod/Part/App/Foo.py",
            })
            self.assertIn("pkg/test_self.py", found)
            self.assertIn("src/Mod/Part/Gui/test_gui.py", found)
            self.assertNotIn("src/Mod/Part/Gui/test_post.py", found)
            self.assertIn("src/Mod/Part/Gui/test_broken.py", found)
            self.assertEqual(gate.run_python_coverage(root, {"missing/dir/file.py"}, root / "out.json"), {})
        edges = {
            "empty": gate.NinjaEdge("empty", "CXX", [], {}),
            "notes": gate.NinjaEdge("notes.o", "CXX", ["notes.md"], {}),
            "obj": gate.NinjaEdge("src/a.o", "CXX", ["src/a.cpp"], {}),
            "miss": gate.NinjaEdge("libmiss.so", "LINK", ["other.o"], {}),
            "late": gate.NinjaEdge("liblate.so", "LINK", ["nope.o", "src/a.o"], {}),
            "plain": gate.NinjaEdge("tool", "PLAIN", ["src/a.o"], {}),
        }
        rules = {"CXX": "g++ -c", "LINK": "g++ -o $TARGET_FILE $in", "PLAIN": "echo tool"}
        selected = gate._edges_for_sources(edges, Path("/src"), {"src/a.cpp"})
        self.assertIn("src/a.o", selected)
        found = gate._link_edges_for_objects(edges, rules, {"src/a.o"})
        self.assertEqual([edge.output for edge in found], ["liblate.so"])
        with tempfile.TemporaryDirectory() as tmp:
            build = Path(tmp)
            (build / "tests").mkdir()
            (build / "tests" / "App_tests_run").write_text("x", encoding="utf-8")
            (build / "tests" / "libOther_tests_run").write_text("x", encoding="utf-8")
            (build / "out" / "tests").mkdir(parents=True)
            names = gate._test_binaries(build, [
                "lib/libFreeCADApp.so",
                "lib/libOther.so",
                "tests/App_tests_run",
                "out/tests/Foo_tests_run",
                "bin/tool",
            ])
            self.assertEqual(len(names), 2)
            (build / "tests" / "Gui_tests_run").write_text("x", encoding="utf-8")
            (build / "tests" / "AppSecond_tests_run").write_text("x", encoding="utf-8")
            edges = {
                "app": gate.NinjaEdge("tests/App_tests_run", "LINK", ["src/App/Widget.cpp.o"], {}),
                "gui": gate.NinjaEdge(
                    "tests/Gui_tests_run", "LINK", ["src/Gui/Main.cpp.o", "lib/libFreeCADApp.so"], {},
                ),
                # CMake lists the linked libraries as implicit inputs.
                "second": gate.NinjaEdge(
                    "tests/AppSecond_tests_run", "LINK", ["tests/Second.cpp.o"], {},
                    ["lib/libFreeCADApp.so", "/usr/lib/libz.so"],
                ),
                "other": gate.NinjaEdge("tests/Other_tests_run", "LINK", ["src/Other/Main.cpp.o"], {}),
            }
            relevant = gate.relevant_test_binaries(
                build,
                edges,
                ["lib/libFreeCADApp.so"],
                {"src/App/Widget.cpp.o"},
            )
            self.assertEqual(
                {path.name for path in relevant},
                {"App_tests_run", "Gui_tests_run", "AppSecond_tests_run"},
            )
        with self.assertRaises(RuntimeError):
            gate.require_cpp_execution([], 0)
        with self.assertRaises(RuntimeError):
            gate.require_cpp_execution([], 1)

    def test_cpp_retry_header_only_and_enforce(self):
        gate = self.gate
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            source = root / "src" / "App" / "Widget.cpp"
            source.parent.mkdir(parents=True)
            source.write_text(
                "int branch(int value) {\n"
                "  if (value > 0)\n"
                "    return 1;\n"
                "  return 0;\n"
                "}\n"
                "extern \"C\" int printf(const char*, ...);\n"
                "int main() {\n"
                "  int left = branch(1);\n"
                "  int right = branch(-1);\n"
                "  printf(\"[==========] 2 tests from 1 test suite ran.\\n\");\n"
                "  return left + right - 1;\n"
                "}\n",
                encoding="utf-8",
            )
            build = root / "build"
            build.mkdir()
            (build / "build.ninja").write_text(
                "rule CXX\n"
                "  command = g++ $FLAGS -o $out -c $in\n"
                "rule LINKEXE\n"
                "  command = g++ -o $TARGET_FILE $in\n"
                f"build src/App/Widget.cpp.o: CXX {source}\n"
                "  FLAGS = -std=c++17\n"
                "build tests/App_tests_run: LINKEXE src/App/Widget.cpp.o\n"
                "build extra.o: CXX extra.cpp\n",
                encoding="utf-8",
            )
            real = gate._run

            def flaky(command, cwd=None, env=None):
                if isinstance(command, list) and "-fprofile-update=atomic" in command:
                    raise RuntimeError("atomic unsupported")
                return real(command, cwd=cwd, env=env)

            with mock.patch.object(gate, "_run", side_effect=flaky):
                covered = gate.run_cpp_coverage(root, build, {"src/App/Widget.cpp"}, jobs=1)
            self.assertGreater(covered["src/App/Widget.cpp"][2].count, 0)
            self.assertEqual(gate.run_cpp_coverage(root, build, {"src/App/Missing.hpp"}, jobs=1), {})
            with self.assertRaises(RuntimeError):
                gate.run_cpp_coverage(root, build, {"src/App/Missing.cpp"}, jobs=1)

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            git(root, "init", "-q")
            git(root, "config", "user.email", "test@example.com")
            git(root, "config", "user.name", "Test")
            (root / "README.md").write_text("base\n", encoding="utf-8")
            git(root, "add", "README.md")
            git(root, "commit", "-q", "-m", "base")
            source = root / "src" / "App" / "Widget.cpp"
            source.parent.mkdir(parents=True)
            source.write_text(
                "int branch(int value) {\n"
                "  if (value > 0)\n"
                "    return 1;\n"
                "  return 0;\n"
                "}\n"
                "extern \"C\" int printf(const char*, ...);\n"
                "int main() {\n"
                "  int left = branch(1);\n"
                "  int right = branch(-1);\n"
                "  printf(\"[==========] 2 tests from 1 test suite ran.\\n\");\n"
                "  return left + right - 1;\n"
                "}\n",
                encoding="utf-8",
            )
            git(root, "add", "src")
            git(root, "commit", "-q", "-m", "cpp")
            build = root / "build" / "debug"
            build.mkdir(parents=True)
            (build / "build.ninja").write_text(
                "rule CXX\n"
                "  command = g++ -std=c++17 -o $out -c $in\n"
                "rule LINKEXE\n"
                "  command = g++ -o $TARGET_FILE $in\n"
                f"build src/App/Widget.cpp.o: CXX {source}\n"
                "build tests/App_tests_run: LINKEXE src/App/Widget.cpp.o\n",
                encoding="utf-8",
            )
            with mock.patch.dict(os.environ, {"CI_COMMIT_TARGET_BRANCH": ""}):
                self.assertIn(gate.enforce(root, build, 85, 1), (0, 1))

    def test_cli_loaders_and_program_entry_point(self):
        gate = self.gate
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            diff = root / "change.diff"
            diff.write_text(
                "diff --git a/src/App/Widget.cpp b/src/App/Widget.cpp\n"
                "--- a/src/App/Widget.cpp\n"
                "+++ b/src/App/Widget.cpp\n"
                "@@ -1,0 +1,2 @@\n"
                "+int branch(int value) {\n"
                "+  if (value > 0) return value;\n",
                encoding="utf-8",
            )
            gcov = root / "gcov.json"
            gcov.write_text(json.dumps({
                "files": [{
                    "file": "src/App/Widget.cpp",
                    "lines": [
                        {"line_number": 1, "count": 1, "branches": []},
                        {"line_number": 2, "count": 1, "branches": [{"count": 1}, {"count": 1}]},
                    ],
                }]
            }), encoding="utf-8")
            llvm = root / "llvm.json"
            llvm.write_text(json.dumps({
                "data": [{
                    "files": [{
                        "filename": "src/App/Widget.cpp",
                        "segments": [[1, 0, 1, True, 0], [2, 0, 1, True, 0]],
                        "branches": [[2, 0, 0, 0, 1, 1]],
                    }]
                }]
            }), encoding="utf-8")
            self.assertEqual(gate.main(["--diff-file", str(diff), "--gcov-json", str(gcov)]), 0)
            self.assertEqual(gate.main(["--diff-file", str(diff), "--llvm-json", str(llvm)]), 0)
            with mock.patch.object(gate, "smoke_tools", return_value=None):
                self.assertEqual(gate.main(["--smoke-tools"]), 0)
            with mock.patch.object(gate, "enforce", return_value=0):
                self.assertEqual(gate.main(["--enforce", "--build-dir", "build/debug"]), 0)
        bad = Path(tempfile.mkdtemp()) / "bad.json"
        bad.write_text("[1]", encoding="utf-8")
        diff = bad.parent / "change.diff"
        diff.write_text("diff --git a/a.cpp b/a.cpp\n--- a/a.cpp\n+++ b/a.cpp\n@@ -1,0 +1 @@\n+int x;\n", encoding="utf-8")
        result = subprocess.run(
            [sys.executable, str(SCRIPT), "--diff-file", str(diff), "--gcov-json", str(bad)],
            capture_output=True,
            text=True,
            check=False,
            env=dict(os.environ, PYTHONDONTWRITEBYTECODE="1"),
        )
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("diff-line coverage:", result.stderr)

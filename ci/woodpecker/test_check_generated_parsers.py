# SPDX-License-Identifier: LGPL-2.1-or-later
"""Tests for check-generated-parsers.sh.

Most of them run the real flex and bison. freecad-generated-parsers.sh installs
both and checks their version before it starts these tests, so none of them is
skipped there.
"""

import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

SCRIPT = Path(__file__).resolve().with_name("check-generated-parsers.sh")
REPO = SCRIPT.parents[2]
GENERATED = (
    "src/App/Expression.lex.c",
    "src/App/Expression.tab.c",
    "src/App/Expression.tab.h",
    "src/Base/Quantity.lex.c",
    "src/Base/Quantity.tab.c",
)
SOURCES = (
    "src/App/Expression.l",
    "src/App/Expression.y",
    "src/App/ExpressionParser.sh",
    "src/Base/Parser.sh",
    "src/Base/Quantity.l",
    "src/Base/Quantity.y",
)

VERSIONS = {"flex": "flex 2.6.4", "bison": "bison (GNU Bison) 3.8.2"}

needs_tools = unittest.skipUnless(
    all(shutil.which(tool) for tool in VERSIONS), "flex and bison are not installed"
)


class GeneratedParsers(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        for name in GENERATED + SOURCES:
            (self.root / name).parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(REPO / name, self.root / name)

    def check(self, **environment):
        return subprocess.run(
            ["sh", str(SCRIPT), str(self.root)],
            capture_output=True,
            text=True,
            env={**os.environ, **environment},
            check=False,
        )

    def replace(self, name, old, new):
        path = self.root / name
        text = path.read_text(encoding="utf-8")
        self.assertIn(old, text)
        path.write_text(text.replace(old, new, 1), encoding="utf-8")

    def assert_refused(self, result, *names):
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        for name in GENERATED:
            message = f"FAIL: {name} is not what "
            if name in names:
                self.assertIn(message, result.stderr)
            else:
                self.assertNotIn(message, result.stderr)

    @needs_tools
    def test_committed_files_are_accepted_and_not_written(self):
        before = {name: (self.root / name).read_bytes() for name in GENERATED + SOURCES}
        result = self.check()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        for name in GENERATED:
            self.assertIn(f"ok: {name}\n", result.stdout)
        files = {
            path.relative_to(self.root).as_posix(): path.read_bytes()
            for path in self.root.rglob("*")
            if path.is_file()
        }
        self.assertEqual(files, before)

    @needs_tools
    def test_one_changed_byte_in_a_generated_file_is_refused(self):
        for name in GENERATED:
            with self.subTest(name=name):
                original = (self.root / name).read_bytes()
                (self.root / name).write_bytes(original + b"\n")
                self.assert_refused(self.check(), name)
                (self.root / name).write_bytes(original)

    @needs_tools
    def test_a_missing_generated_file_is_refused(self):
        (self.root / "src/App/Expression.tab.h").unlink()
        self.assert_refused(self.check(), "src/App/Expression.tab.h")

    @needs_tools
    def test_changed_grammar_without_new_output_is_refused(self):
        self.replace("src/Base/Quantity.y", "%%", "/* changed */\n%%")
        self.assert_refused(self.check(), "src/Base/Quantity.tab.c")

    @needs_tools
    def test_changed_scanner_rules_without_new_output_are_refused(self):
        self.replace("src/App/Expression.l", "%%", "%%\n\"@@@\" { return 0; }")
        self.assert_refused(self.check(), "src/App/Expression.lex.c")

    @needs_tools
    def test_a_grammar_with_an_error_is_refused(self):
        self.replace("src/App/Expression.y", "%%", "%unknown\n%%")
        result = self.check()
        self.assertEqual(result.returncode, 1)
        self.assertIn("FAIL: src/App/ExpressionParser.sh stopped with an error", result.stderr)

    def test_another_or_missing_tool_version_is_refused(self):
        tools = self.root / "tools"
        tools.mkdir()
        for tool, wanted in VERSIONS.items():
            for answer, found in ((f"echo '{tool} 9.9'", f"{tool} 9.9"), ("exit 127", f"no {tool}")):
                with self.subTest(tool=tool, found=found):
                    for name, version in VERSIONS.items():
                        command = answer if name == tool else f"echo '{version}'"
                        (tools / name).write_text(f"#!/bin/sh\n{command}\n", encoding="utf-8")
                        (tools / name).chmod(0o755)
                    result = self.check(PATH=f"{tools}{os.pathsep}{os.environ['PATH']}")
                    self.assertEqual(result.returncode, 1)
                    self.assertIn(f"needs '{wanted}', found '{found}'", result.stderr)
                    self.assertNotIn("ok:", result.stdout)


if __name__ == "__main__":
    unittest.main()
